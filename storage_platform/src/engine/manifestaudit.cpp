/**
 * @file manifestaudit.cpp
 * @brief 离线审计各版本 manifest 的路径：非法路径、重复、前缀冲突与形状错误。
 *
 * 约束：
 *   - 与服务共用同一把实例锁，只能在停机窗口执行；运行中审计会读到写了一半的键空间，
 *     并与服务争 RocksDB。
 *   - 只读打开：不建目录、不建 CF、不写键；打开失败按扫描未完成收尾。
 *   - 扫描或迭代失败报 incomplete 且退出码非 0，不把"读不全"当成完整盘点。
 *   - 脱敏样本只有条目数与各类计数，不含 project_id / package_id / 版本号 / 路径值。
 */

#include "engine/manifestaudit.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/error.h"
#include "common/fsutil.h"
#include "common/pathcheck.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"

namespace sp {
namespace engine {

ManifestPathAudit auditOfflineManifestPaths(const Config &config) {
    ManifestPathAudit audit;
    const auto fnFinish = [&audit]() {
        audit.m_jsSections["overall"] = {{"status", !audit.m_bComplete ? "incomplete" : "complete"},
                                         {"instance_lock_held", audit.m_bLockHeld},
                                         {"exit_code", audit.m_nExitCode}};
        return audit;
    };

    const std::filesystem::path pathRoot = config.m_pathRoot;
    if (!std::filesystem::exists(pathRoot) || !std::filesystem::is_directory(pathRoot)) {
        audit.m_strError = "数据目录不存在：" + pathRoot.string();
        audit.m_jsSections["meta_state"] = {{"status", "unavailable"}, {"reason", "root_missing"}};
        return fnFinish();
    }

    // 与服务同一把实例锁（与 rebuild-snapshot、repair-snapshot 同约定）：审计只在停机窗口
    // 执行。运行中审计会读到写了一半的键空间，也会与服务争 RocksDB。
    std::unique_ptr<InstanceLock> upLock;
    try {
        upLock = std::make_unique<InstanceLock>(pathRoot / "instance.lock");
    } catch (const std::exception &errorLock) {
        audit.m_strError =
            std::string("未取得实例锁（节点应处于停机状态）: ") + errorLock.what();
        audit.m_jsSections["meta_state"] = {{"status", "unavailable"},
                                            {"reason", "instance_lock_held"}};
        audit.m_nExitCode = 2;
        return fnFinish();
    }
    audit.m_bLockHeld = true;

    // 只读打开：不建目录、不建 CF、不写键；失败按扫描未完成收尾。
    std::unique_ptr<MetaState> upState;
    try {
        upState = std::make_unique<MetaState>(config, config.m_strNodeId);
        upState->openReadOnly();
    } catch (const std::exception &errorOpen) {
        audit.m_strError = std::string("MetaState 只读打开失败: ") + errorOpen.what();
        audit.m_jsSections["meta_state"] = {{"status", "unavailable"},
                                            {"reason", "open_readonly_failed"}};
        return fnFinish();
    }

    // 逐页扫描 package/ 前缀，避免把全部版本正文同时读入内存。
    uint64_t u64MetaRecords = 0;
    uint64_t u64Versions = 0;
    uint64_t u64MissingManifest = 0;
    uint64_t u64ManifestNotObject = 0;
    uint64_t u64EntriesMissingOrNotArray = 0;
    uint64_t u64EntriesTotal = 0;
    uint64_t u64NoEntries = 0;
    uint64_t u64InvalidSinglePath = 0;
    uint64_t u64InvalidPathVersions = 0;
    uint64_t u64DuplicatePath = 0;
    uint64_t u64DuplicateVersions = 0;
    uint64_t u64PrefixConflict = 0;
    uint64_t u64PrefixVersions = 0;
    uint64_t u64PathTypeError = 0;
    uint64_t u64PathTypeVersions = 0;
    uint64_t u64AffectedVersions = 0;
    Json jsSamples = Json::array();

    constexpr size_t kAuditPageEntries = 512;
    const std::string strPackagePrefix(kPrefixPackage);
    std::string strAfterKey;
    for (;;) {
        // 前缀必须传 package/，CF 名走 MetaState 的公开访问器。
        // 传空串会从 meta CF 首键起扫，一页就截断：既把非包记录算进来，
        // 也可能根本扫不到包键。
        const MetaState::ScanPage page = upState->scanGenericWithKeysFrom(
            MetaState::cfMeta(), strPackagePrefix, strAfterKey, kAuditPageEntries);
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            // 包元数据记录（package/<id>/meta）没有 manifest 字段，按记录类型分开统计，
            // 不算形状错误。
            if (entry.m_strKey.find("/version/") == std::string::npos) {
                ++u64MetaRecords;
                continue;
            }
            Json jsVersion;
            try {
                jsVersion = parseJsonStrict(entry.m_strValue, "version");
            } catch (const std::exception &) {
                continue;  // 坏版本记录不是本审计的对象（inspect-state 负责）
            }
            if (!jsVersion.is_object()) {
                continue;
            }
            if (!jsVersion.contains("manifest")) {
                ++u64MissingManifest;
                continue;
            }
            if (!jsVersion["manifest"].is_object()) {
                ++u64ManifestNotObject;
                ++u64AffectedVersions;
                continue;
            }
            ++u64Versions;
            const Json &jsManifest = jsVersion["manifest"];
            if (!jsManifest.contains("entries") || !jsManifest["entries"].is_array()) {
                ++u64EntriesMissingOrNotArray;
                continue;
            }
            const Json &jsEntries = jsManifest["entries"];
            u64EntriesTotal += static_cast<uint64_t>(jsEntries.size());
            if (jsEntries.empty()) {
                ++u64NoEntries;
                continue;
            }

            bool bPathType = false;
            bool bInvalid = false;
            std::vector<std::string> vPaths;
            vPaths.reserve(jsEntries.size());
            for (const auto &jsEntry : jsEntries) {
                if (!jsEntry.is_object() || !jsEntry.contains("path") ||
                    !jsEntry["path"].is_string()) {
                    bPathType = true;
                    continue;
                }
                const std::string strPath = jsEntry["path"].get<std::string>();
                try {
                    validateManifestPath(strPath);
                } catch (const Error &) {
                    bInvalid = true;
                    continue;
                }
                vPaths.push_back(strPath);
            }

            size_t nDuplicates = 0;
            {
                std::set<std::string> setSeen;
                for (const std::string &strPath : vPaths) {
                    if (!setSeen.insert(strPath).second) {
                        ++nDuplicates;
                    }
                }
            }
            size_t nPrefixConflicts = 0;
            {
                const std::set<std::string> setFiles(vPaths.begin(), vPaths.end());
                for (const std::string &strPath : setFiles) {
                    for (size_t nSlash = strPath.find('/'); nSlash != std::string::npos;
                         nSlash = strPath.find('/', nSlash + 1)) {
                        if (setFiles.contains(strPath.substr(0, nSlash))) {
                            ++nPrefixConflicts;
                            break;  // 每条路径最多记一次前缀冲突
                        }
                    }
                }
            }

            if (bPathType) {
                ++u64PathTypeError;
                ++u64PathTypeVersions;
            }
            if (bInvalid) {
                ++u64InvalidSinglePath;
                ++u64InvalidPathVersions;
            }
            if (nDuplicates > 0) {
                u64DuplicatePath += static_cast<uint64_t>(nDuplicates);
                ++u64DuplicateVersions;
            }
            if (nPrefixConflicts > 0) {
                u64PrefixConflict += static_cast<uint64_t>(nPrefixConflicts);
                ++u64PrefixVersions;
            }
            if (bPathType || bInvalid || nDuplicates > 0 || nPrefixConflicts > 0) {
                ++u64AffectedVersions;
                // 脱敏样本：只给条目数与各类计数，不含 project_id / package_id /
                // 版本号 / 路径值，供现场判断分布。
                if (jsSamples.size() < 5) {
                    jsSamples.push_back(
                        {{"entries", static_cast<uint64_t>(jsEntries.size())},
                         {"path_type_errors", bPathType ? 1 : 0},
                         {"invalid_paths", bInvalid ? 1 : 0},
                         {"duplicate_paths", static_cast<uint64_t>(nDuplicates)},
                         {"prefix_conflicts", static_cast<uint64_t>(nPrefixConflicts)}});
                }
            }
        }
        // 迭代器读取出错：已扫到的条目可能不完整，manifest_paths 的计数会偏小。
        //
        // - 不能把"读不全"报成 complete 或退出码 0，否则运维会认为存量已盘点完。
        // - 已累计的计数仍写进报告供现场判断，但整体按未完成收尾。
        if (page.m_bError) {
            audit.m_strError = "包版本记录扫描失败（RocksDB 迭代器读取出错）";
            audit.m_bComplete = false;
            audit.m_nExitCode = 1;
            audit.m_jsSections["meta_state"] = {{"status", "incomplete"},
                                                {"reason", "scan_failed"},
                                                {"records", u64MetaRecords},
                                                {"versions", u64Versions}};
            return fnFinish();
        }
        if (!page.m_bTruncated || page.m_vEntries.empty()) {
            break;
        }
        strAfterKey = page.m_vEntries.back().m_strKey;
        // - 页内可能没有任何 package/ 记录（前缀之前的键已超过一页）：游标停在前缀之前，
        // 续扫会反复返回同一批键，匹配数永远为零。
        // - 因此取前缀上界 0xFF 跳过该前缀之前的所有键：按字节序 0xFF 大于任何合法的
        // ASCII 键。
        if (page.m_vEntries.back().m_strKey.rfind(strPackagePrefix, 0) != 0) {
            strAfterKey = strPackagePrefix + std::string(1, static_cast<char>(0xFF));
        }
    }

    audit.m_bComplete = true;
    audit.m_nExitCode = 0;
    audit.m_jsSections["meta_state"] = {{"status", "ok"},
                                        {"records", u64MetaRecords},
                                        {"versions", u64Versions}};
    audit.m_jsSections["manifest_paths"] = {
        {"versions_with_manifest", u64Versions},
        {"entries_total", u64EntriesTotal},
        {"versions_without_entries", u64NoEntries},
        {"affected_versions", u64AffectedVersions},
        {"invalid_single_paths", u64InvalidSinglePath},
        {"duplicate_paths", u64DuplicatePath},
        {"prefix_conflicts", u64PrefixConflict},
        {"path_type_errors", u64PathTypeError},
        {"versions_with_invalid_path", u64InvalidPathVersions},
        {"versions_with_duplicate_path", u64DuplicateVersions},
        {"versions_with_prefix_conflict", u64PrefixVersions},
        {"versions_with_path_type_error", u64PathTypeVersions},
        {"manifest_missing", u64MissingManifest},
        {"manifest_not_object", u64ManifestNotObject},
        {"entries_missing_or_not_array", u64EntriesMissingOrNotArray},
        {"illegal_samples", jsSamples}};
    return fnFinish();
}

}  // namespace engine
}  // namespace sp
