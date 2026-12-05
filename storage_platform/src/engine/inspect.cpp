/**
 * @file inspect.cpp
 * @brief 离线状态体检：快照文件、MetaState、Raft 日志、成员配置与两类历史遗留盘点。
 *
 * 约束：
 *   - 全部路径只读：不建目录、不建 CF、不迁移、不写键；缺目录或缺库即标 absent 或失败。
 *   - 任何"读不全"都报 not_completed 并计入 incomplete，不得降级成 healthy。
 *   - 发现问题只报告：不自动修复、不删元数据或文件，处置由运维按报告执行。
 *   - 输出脱敏：只给原因、计数与摘要或十六进制键，不含 Blob 正文、清单内容与凭据。
 *   - 快照、Raft 日志与成员配置各自独立判定，不由 snapshot_index 推断。
 */

#include "engine/inspect.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <vector>

#include "common/crypto.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/raftlog.h"
#include "engine/snapshotfile.h"

namespace sp {
namespace engine {
namespace {

constexpr size_t kMaxFindings = 16;

// format:3 快照文件的流式体检。
// 逐条读（SnapshotFileReader），内存占用与单条记录大小成正比，不把整份快照读进内存。
struct SnapshotFileAudit {
    bool m_bOk = false;
    std::string m_strError;
    uint64_t m_u64Bytes = 0;
    uint64_t m_u64Records = 0;
    uint64_t m_u64BadKeys = 0;
    bool m_bSamplesTruncated = false;
    Json m_jsSamples = Json::array();
    SnapshotFileHeader m_header;
    std::string m_strTotalSha256;
};

bool isBadKeyLayout(KeyLayoutVerdict eVerdict) {
    switch (eVerdict) {
        case KeyLayoutVerdict::kObjectChunkBad:
        case KeyLayoutVerdict::kPackageVersionBad:
        case KeyLayoutVerdict::kAnnotationEpisodeBad:
        case KeyLayoutVerdict::kAnnotationReviewBad:
            return true;
        default:
            return false;
    }
}

std::string hexEncodeBytes(std::string_view vRaw) {
    const char arrHex[] = "0123456789abcdef";
    std::string strOut;
    strOut.reserve(vRaw.size() * 2);
    for (const char chByte : vRaw) {
        const auto byByte = static_cast<unsigned char>(chByte);
        strOut.push_back(arrHex[byByte >> 4U]);
        strOut.push_back(arrHex[byByte & 0x0FU]);
    }
    return strOut;
}

void appendFinding(Json &jsSamples, bool &bTruncated, const std::string &strReason,
                   std::string_view vKey) {
    if (jsSamples.size() >= kMaxFindings) {
        bTruncated = true;
        return;
    }
    jsSamples.push_back({{"reason", strReason}, {"key_hex", hexEncodeBytes(vKey)}});
}

SnapshotFileAudit auditSnapshotFile(const std::string &strPath) {
    SnapshotFileAudit audit;
    std::error_code resTypeEc;
    if (!fs::is_regular_file(strPath, resTypeEc)) {
        audit.m_strError = "不是普通文件或不存在";
        return audit;
    }
    std::error_code resSizeEc;
    audit.m_u64Bytes = fs::file_size(strPath, resSizeEc);
    if (resSizeEc) {
        audit.m_strError = "文件大小读取失败";
        return audit;
    }
    const int hFd = ::open(strPath.c_str(), O_RDONLY);
    if (hFd < 0) {
        audit.m_strError = "快照文件打开失败";
        return audit;
    }
    SnapshotFileReader reader(hFd, audit.m_u64Bytes);
    std::string strError;
    if (!reader.readHeader(&audit.m_header, &strError)) {
        ::close(hFd);
        audit.m_strError = strError;
        return audit;
    }
    // 按头部声明的条数逐条读；0 条快照不调 readRecord，否则会判为超出声明。
    while (audit.m_u64Records < reader.recordCount()) {
        uint8_t u8CfId = 0;
        std::string strKey;
        std::string strValue;
        bool bHasMore = false;
        if (!reader.readRecord(&u8CfId, &strKey, &strValue, &bHasMore, &strError)) {
            ::close(hFd);
            audit.m_strError = strError;
            return audit;
        }
        ++audit.m_u64Records;
        // meta CF 的键必须仍符合协议编码：快照内容与现场键空间共用同一判定。
        if (u8CfId == kU8SnapshotCfIdMeta &&
            isBadKeyLayout(checkKeyLayout(strKey))) {
            ++audit.m_u64BadKeys;
            appendFinding(audit.m_jsSamples, audit.m_bSamplesTruncated, "layout", strKey);
        }
        if (!bHasMore) {
            break;
        }
    }
    // 末尾内部校验与 total_sha256 判定文件完整性，需与导出端描述符逐字节对应。
    if (!reader.finishVerify("", &strError, &audit.m_strTotalSha256)) {
        ::close(hFd);
        audit.m_strError = strError;
        return audit;
    }
    ::close(hFd);
    audit.m_bOk = true;
    return audit;
}

// 旧正文快照（v2 或无 format 字段的旧格式）。
//
// - 旧格式把整份正文放在 Raft 库的单个值里，无法流式读取。
// - 这里只做格式、严格解析、重复键与编码（U+FFFD）判定。
struct SnapshotBodyAudit {
    bool m_bOk = false;
    std::string m_strError;
    bool m_bHasFormat = false;
    uint64_t m_u64Format = 0;  // 2 = v2（base64）；无 format 字段时为 0
    uint64_t m_u64Records = 0;
    bool m_bDuplicateCheckKnown = true;
    bool m_bHasUfffd = false;
    std::string m_strSha256;
};

SnapshotBodyAudit auditSnapshotBody(const std::string &strBody) {
    SnapshotBodyAudit audit;
    audit.m_strSha256 = sp::sha256Hex(strBody);
    audit.m_bHasUfffd = strBody.find("\xEF\xBF\xBD") != std::string::npos;
    Json js;
    try {
        js = parseJsonStrict(strBody, "snapshot_body");
    } catch (const std::exception &errorException) {
        audit.m_strError = std::string("快照正文不是合法 JSON: ") + errorException.what();
        return audit;
    }
    if (!js.contains("data") || !js["data"].is_object()) {
        audit.m_strError = "快照正文缺少 data 对象";
        return audit;
    }
    if (js.contains("format")) {
        if (!js["format"].is_number()) {
            audit.m_strError = "format 字段类型非法";
            return audit;
        }
        audit.m_bHasFormat = true;
        audit.m_u64Format = js["format"].get<uint64_t>();
        if (audit.m_u64Format != 2) {
            audit.m_strError = "未知快照格式（既非 2 也无 format 字段）";
            return audit;
        }
    }
    for (const auto &[strCf, jsCf] : js["data"].items()) {
        if (snapshotCfIdForName(strCf) == 0) {
            audit.m_strError = "快照正文含未知 CF 名: " + strCf;
            return audit;
        }
        if (!audit.m_bHasFormat) {
            // - 旧格式为 {"<原始键>": "<原始值>"}。JSON 对象会折叠重复键，
            // 因此该格式下重复键判定无法进行：标 unknown，不当作已检查。
            if (!jsCf.is_object()) {
                audit.m_strError = "旧格式快照的 CF 值不是对象";
                return audit;
            }
            audit.m_u64Records += jsCf.size();
            audit.m_bDuplicateCheckKnown = false;
            continue;
        }
        if (!jsCf.is_array()) {
            audit.m_strError = "v2 快照的 CF 值不是数组";
            return audit;
        }
        std::string strPrevKey;
        bool bHasPrev = false;
        for (const auto &jsEntry : jsCf) {
            if (!jsEntry.is_object() || !jsEntry.contains("k") || !jsEntry.contains("v") ||
                !jsEntry["k"].is_string() || !jsEntry["v"].is_string()) {
                audit.m_strError = "v2 快照条目形状非法";
                return audit;
            }
            std::string strKey;
            std::string strValue;
            if (!sp::base64UrlDecode(jsEntry["k"].get<std::string>(), strKey) ||
                !sp::base64UrlDecode(jsEntry["v"].get<std::string>(), strValue)) {
                audit.m_strError = "v2 快照条目 base64 解码失败";
                return audit;
            }
            ++audit.m_u64Records;
            // - 导出按 CF 内键升序写出：任何非严格递增即重复键或乱序（内存 O(1)）。
            if (bHasPrev && !(strPrevKey < strKey)) {
                audit.m_strError = "快照同 CF 键非严格递增（重复键或乱序）: " + strCf;
                return audit;
            }
            strPrevKey = strKey;
            bHasPrev = true;
        }
    }
    audit.m_bOk = true;
    return audit;
}

std::vector<fs::path> listSnapshotFiles(const fs::path &pathDir) {
    std::vector<fs::path> vFiles;
    std::error_code resIterEc;
    if (!fs::is_directory(pathDir, resIterEc)) {
        return vFiles;
    }
    for (fs::directory_iterator iter(pathDir, resIterEc), end;
         !resIterEc && iter != end; iter.increment(resIterEc)) {
        std::error_code resTypeEc;
        if (iter->is_regular_file(resTypeEc)) {
            vFiles.push_back(iter->path());
        }
    }
    std::sort(vFiles.begin(), vFiles.end());
    return vFiles;
}

bool endsWith(const std::string &strValue, const std::string &strSuffix) {
    return strValue.size() >= strSuffix.size() &&
           strValue.compare(strValue.size() - strSuffix.size(), strSuffix.size(), strSuffix) == 0;
}

// safe_blob_gc 启用前的只读检查（§4.3）。
//
// - 扫描存活 Manifest（DRAFT / PUBLISHED 等非墓碑版本）引用的每个 Blob：是否存在、是否属本项目、
// 状态是否 COMMITTED。
// - 发现既有损坏只报告：不把墓碑改回 COMMITTED、不找回已删字节、不删元数据或文件，
// 处置由运维按报告单独决定。
// - 脱敏：只输出原因、计数与摘要或十六进制键，不输出 Blob 正文、清单内容、凭据。
// - blob_digest 是 Blob ID的 sha256 前缀，version_key_hex 是版本键的十六进制，与 bad_keys_sample
// 的 key_hex 同一惯例：足以定位记录，不泄露明文。
Json auditBlobGcPrecheck(MetaState &state) {
    struct Finding {
        std::string m_strReason;
        std::string m_strBlobDigest;
        std::string m_strVersionKeyHex;
    };
    std::vector<Finding> vFindings;
    uint64_t u64LiveVersions = 0;
    uint64_t u64ReferencedBlobs = 0;
    uint64_t u64UnresolvedVersions = 0;
    bool bScanFailed = false;
    try {
        // - 包枚举必须用带错误信号的入口：listPackageMetaOnly 读失败返回的是残缺集合，
        // 按残缺集合算出的"全部健康"是假结论。失败统一走下面的 catch（not_completed）。
        std::vector<std::string> vPackageMetas;
        if (!state.listPackageMetaOnlyChecked(vPackageMetas)) {
            throw std::runtime_error("包元数据枚举失败");
        }
        for (const std::string &strPackageJson : vPackageMetas) {
            Json jsPackage;
            try {
                jsPackage = parseJsonStrict(strPackageJson, "PackageStore");
            } catch (const std::exception &) {
                ++u64UnresolvedVersions;
                continue;
            }
            const std::string strPackageId = jsPackage.value("package_id", "");
            const std::string strProjectId = jsPackage.value("project_id", "");
            if (strPackageId.empty()) {
                continue;
            }
            // - 版本枚举同理：scanGenericWithKeys 没有错误信号，读不全会被当成
            // "这些版本里没有坏 Blob"，把读失败报成 status=healthy。
            std::vector<MetaState::RawEntry> vVersionEntries;
            if (!state.scanGenericWithKeysChecked(
                    MetaState::cfMeta(),
                    keyPackageVersionPrefix(strPackageId) + kSepVersion,
                    vVersionEntries)) {
                throw std::runtime_error("版本记录扫描失败");
            }
            for (const MetaState::RawEntry &entry : vVersionEntries) {
                Json jsVersion;
                try {
                    jsVersion = parseJsonStrict(entry.m_strValue, "VersionStore");
                } catch (const std::exception &) {
                    Finding finding;
                    finding.m_strReason = "version_record_unparsable";
                    finding.m_strVersionKeyHex = hexEncodeBytes(entry.m_strKey);
                    vFindings.push_back(std::move(finding));
                    continue;
                }
                const std::string strState = jsVersion.value("state", "");
                if (strState == "DELETED" || strState == "PURGED") {
                    continue;  // 墓碑版本不算存活 Manifest
                }
                ++u64LiveVersions;
                if (!jsVersion.contains("manifest") || jsVersion["manifest"].is_null() ||
                    !jsVersion["manifest"].is_object()) {
                    continue;
                }
                const Json &jsManifest = jsVersion["manifest"];
                if (!jsManifest.contains("entries") || !jsManifest["entries"].is_array()) {
                    continue;
                }
                for (const auto &jsEntry : jsManifest["entries"]) {
                    const std::string strBlobId = jsEntry.value("blob_id", "");
                    if (strBlobId.empty()) {
                        continue;
                    }
                    ++u64ReferencedBlobs;
                    std::string strReason;
                    const auto optObject = state.getObject(strBlobId);
                    if (!optObject.has_value()) {
                        strReason = "blob_missing";
                    } else if (!strProjectId.empty() &&
                               optObject->m_strTenant != strProjectId) {
                        strReason = "blob_foreign_project";
                    } else if (optObject->m_eState != ObjectState::kCommitted) {
                        strReason = "blob_not_committed";
                    }
                    if (strReason.empty()) {
                        continue;
                    }
                    Finding finding;
                    finding.m_strReason = strReason;
                    finding.m_strBlobDigest = sha256Hex(strBlobId).substr(0, 16);
                    finding.m_strVersionKeyHex = hexEncodeBytes(entry.m_strKey);
                    vFindings.push_back(std::move(finding));
                }
            }
        }
    } catch (const std::exception &) {
        // - 扫描中抛出的读取错误：检测未完成，不得报成健康。
        bScanFailed = true;
    }
    Json jsProblems = Json::array();
    bool bTruncated = false;
    for (const Finding &finding : vFindings) {
        if (jsProblems.size() >= kMaxFindings) {
            bTruncated = true;
            break;
        }
        Json jsProblem = {{"reason", finding.m_strReason}};
        if (!finding.m_strBlobDigest.empty()) {
            jsProblem["blob_digest"] = finding.m_strBlobDigest;
        }
        if (!finding.m_strVersionKeyHex.empty()) {
            jsProblem["version_key_hex"] = finding.m_strVersionKeyHex;
        }
        jsProblems.push_back(std::move(jsProblem));
    }
    const bool bEnabled = state.safeBlobGcEnabled();
    std::string strStatus = "healthy";
    if (bScanFailed) {
        strStatus = "not_completed";
    } else if (!vFindings.empty()) {
        strStatus = "abnormal";
    }
    Json jsOut = {{"status", strStatus},
                  {"safe_blob_gc_enabled", bEnabled},
                  {"live_versions", u64LiveVersions},
                  {"referenced_blobs", u64ReferencedBlobs},
                  {"unresolved_packages", u64UnresolvedVersions},
                  {"problems_count", vFindings.size()},
                  {"problems", jsProblems},
                  {"problems_truncated", bTruncated}};
    if (!vFindings.empty()) {
        // - 发现既有损坏时的处置指引：保留元数据与文件，由人决定，不自动修复。
        jsOut["action"] = "preserve_metadata_and_files";
        jsOut["note"] = "本检查不自动回收、不把墓碑改回 COMMITTED、不找回已删除字节";
    }
    if (bScanFailed) {
        jsOut["error"] = "Blob 回收前置检查扫描失败";
    }
    return jsOut;
}

// conversion_cancel_resolution 的历史记录只读诊断（§9）。
//
// - 启用边界之前的日志按旧语义重放，历史上可能留下 FAILED 且 cancel_requested=true的记录。
// - 本项只诊断：统计并给出脱敏的任务摘要（sha256 前缀）。
// - 不批量改写历史结果：改写会伪造成"当时就按新判据执行"，同一份日志在升级前后重放结果不一致。
// - 这些记录是旧语义下的期望形态，不计为损坏，overall 不因此异常。
Json auditConversionCancelHistory(MetaState &state) {
    std::vector<MetaState::RawEntry> vEntries;
    // - 带错误信号的枚举：读不到必须报检测未完成，不能报成全零健康。
    if (!state.scanGenericWithKeysChecked(MetaState::cfMeta(), keyConversionPrefix(),
                                          vEntries)) {
        return {{"status", "not_completed"}, {"error", "转换任务主记录扫描失败"}};
    }
    uint64_t u64Scanned = 0;
    uint64_t u64Legacy = 0;
    bool bTruncated = false;
    Json jsTasks = Json::array();
    for (const MetaState::RawEntry &entry : vEntries) {
        Json jsTask;
        try {
            jsTask = parseJsonStrict(entry.m_strValue, "task");
        } catch (const std::exception &) {
            continue;  // 坏值由 meta_state 分项诊断，这里不重复判损坏
        }
        ++u64Scanned;
        if (jsTask.value("state", std::string()) != "FAILED" ||
            !jsTask.value("cancel_requested", false)) {
            continue;
        }
        ++u64Legacy;
        if (jsTasks.size() >= kMaxFindings) {
            bTruncated = true;
            continue;
        }
        // - 脱敏：只给任务 ID 的 sha256 前缀（与 blob_digest 同一惯例），不含业务值。
        jsTasks.push_back(
            {{"task_digest", sha256Hex(jsTask.value("task_id", std::string())).substr(0, 16)}});
    }
    Json jsOut = {{"status", "healthy"},
                  {"conversion_cancel_resolution_enabled",
                   state.conversionCancelResolutionEnabled()},
                  {"scanned_tasks", u64Scanned},
                  {"legacy_failed_cancel_requested", u64Legacy},
                  {"legacy_tasks", jsTasks},
                  {"legacy_truncated", bTruncated},
                  {"action", "diagnose_only"},
                  {"note", "历史 FAILED+cancel_requested 记录仅诊断，不批量改写（保持重放确定性）"}};
    return jsOut;
}

// 不可规范化墓碑的离线只读盘点（退出路径的盘点半边）。
//
// - 启用 chunk_gc_v2 后 GC 只消费 pending 任务；generation 为 0、
// 缺字段或副本集合损坏的旧墓碑无法规范化成任务，推断删除范围会删错副本。
// - 这类墓碑既不迁移，也不会被任何路径消费。
// - 本项只盘点：数量与脱敏样本（chunk_id 前 8 位、原因、墓碑值摘要）。
// - 不推断删除范围、不删墓碑或块文件；处置需人工确认后显式下发dispose_chunk_gc_tombstone（delete
// 或 quarantine，完整值 CAS，写只读处置记录）。
// - 与 cancel_resolution 同口径：历史遗留形态，不计为损坏，overall 不因此异常。
Json auditChunkGcMigrationPrecheck(MetaState &state) {
    const MetaState::ChunkGcMigrationCounts counts = state.countChunkGcMigration();
    if (!counts.m_bOk) {
        // - 读不到就报检测未完成，不能把读失败当成"没有这类墓碑"。
        return {{"status", "not_completed"}, {"error", "跨代 GC 墓碑/任务扫描失败"}};
    }
    bool bTruncated = false;
    bool bAuditOk = false;
    const std::vector<MetaState::ChunkGcTombstoneAuditEntry> vUnrepresentable =
        state.auditUnrepresentableChunkGcTombstones(kMaxFindings, &bTruncated, &bAuditOk);
    if (!bAuditOk) {
        return {{"status", "not_completed"}, {"error", "不可规范化墓碑盘点扫描失败"}};
    }
    Json jsSamples = Json::array();
    for (const MetaState::ChunkGcTombstoneAuditEntry &entry : vUnrepresentable) {
        jsSamples.push_back({{"chunk_id", entry.m_strChunkIdMasked},
                             {"reason", entry.m_strReason},
                             {"generation", entry.m_u64Generation},
                             {"deleted_at_known", entry.m_bHasDeletedAt},
                             {"replica_count", entry.m_u64ReplicaCount},
                             {"tombstone_sha256", entry.m_strValueSha256}});
    }
    return {{"status", "complete"},
            {"chunk_gc_v2_enabled", state.chunkGcV2Enabled()},
            {"tombstones", counts.m_u64Tombstones},
            {"pending_tasks", counts.m_u64PendingTasks},
            {"migrated", counts.m_u64Migrated},
            // - unmigrated 是可规范化但还没有任务的数量：回填完成后必须为 0。
            {"unmigrated", counts.m_u64Remaining},
            {"unrepresentable", counts.m_u64Unrepresentable},
            {"unrepresentable_samples", jsSamples},
            {"unrepresentable_truncated", bTruncated},
            {"action", "diagnose_only"},
            {"disposal", "dispose_chunk_gc_tombstone"},
            {"note",
             "不可规范化墓碑不会被推断成可删除任务；处置须人工确认后下发"
             " dispose_chunk_gc_tombstone（delete|quarantine），它写只读处置记录并删墓碑，"
             "不动任何块文件"}};
}

}  // namespace

OfflineInspection inspectOfflineState(const Config &config) {
    OfflineInspection result;
    const fs::path pathRoot = config.m_pathRoot;
    std::error_code resRootEc;
    if (!fs::is_directory(pathRoot, resRootEc)) {
        // - 数据目录不存在即明确失败，不先建库再报全零健康。
        const std::string strReason = "数据目录不存在（只读检测不创建）: " + pathRoot.string();
        result.m_jsSections = {
            {"meta_state", {{"status", "not_completed"}, {"error", strReason}}},
            {"snapshot", {{"status", "not_checked"}, {"error", strReason}}},
            {"raft_log", {{"status", "not_checked"}, {"error", strReason}}},
            {"blob_gc", {{"status", "not_checked"}, {"error", strReason}}},
            {"cancel_resolution", {{"status", "not_checked"}, {"error", strReason}}},
            {"chunk_gc_v2", {{"status", "not_checked"}, {"error", strReason}}},
            {"overall", {{"status", "incomplete"}, {"exit_code", 1}, {"reason", strReason}}},
        };
        result.m_strError = strReason;
        return result;
    }

    // - MetaState 分项：只读打开，不建目录或 CF、不迁移、不写键。
    Json jsMeta = Json::object();
    bool bMetaComplete = false;
    std::string strMetaError;
    // - Blob 回收前置只读检查（§4.3）：与 MetaState 体检在同一次只读打开内完成，
    // 独立成项，meta_state 健康不代表存活 Manifest 引用的 Blob 都存在。
    Json jsBlobGc = {{"status", "not_completed"}};
    bool bBlobGcComplete = false;
    std::string strBlobGcError;
    // - 取消裁决历史诊断（§9）：与 MetaState 体检在同一次只读打开内完成，独立成项。
    Json jsCancelResolution = {{"status", "not_completed"}};
    bool bCancelResolutionComplete = false;
    // - 不可规范化墓碑的只读盘点，与体检在同一次只读打开内完成。
    Json jsChunkGcV2 = {{"status", "not_completed"}};
    bool bChunkGcV2Complete = false;
    {
        try {
            MetaState state(config, config.m_strNodeId);
            state.openReadOnly();
            jsMeta = parseJsonStrict(state.inspectStateReport(), "inspect_report");
            // - 键空间扫描可能读不全（迭代器中途 I/O 失败），此时 inspectStateReport 报
            // status=not_completed。必须据此判未完成（overall=incomplete、退出码 1）。
            // - 没抛异常不等于检测跑完，否则读失败会被报成 healthy 或 complete。
            bMetaComplete = jsMeta.value("status", std::string()) != "not_completed";
            if (!bMetaComplete) {
                strMetaError = jsMeta.value("error", std::string("键空间扫描未完成"));
            }
            jsBlobGc = auditBlobGcPrecheck(state);
            jsCancelResolution = auditConversionCancelHistory(state);
            jsChunkGcV2 = auditChunkGcMigrationPrecheck(state);
            bBlobGcComplete =
                jsBlobGc.value("status", std::string()) != "not_completed";
            bCancelResolutionComplete =
                jsCancelResolution.value("status", std::string()) != "not_completed";
            bChunkGcV2Complete =
                jsChunkGcV2.value("status", std::string()) != "not_completed";
            state.close();
        } catch (const std::exception &errorException) {
            strMetaError = errorException.what();
            jsMeta = {{"status", "not_completed"}, {"error", strMetaError}};
            jsBlobGc = {{"status", "not_completed"}, {"error", strMetaError}};
            jsCancelResolution = {{"status", "not_completed"}, {"error", strMetaError}};
            jsChunkGcV2 = {{"status", "not_completed"}, {"error", strMetaError}};
        }
    }

    // - Raft 日志分项：只读打开；目录不存在标 absent，不创建。
    Json jsRaft = Json::object();
    bool bRaftComplete = false;
    bool bRaftPresent = false;
    std::unique_ptr<RaftLog> upLog;
    std::optional<RaftLog::SnapshotInstallMarker> optMarker;
    std::optional<RaftLog::SnapshotFileRecord> optFileDesc;
    std::optional<std::string> optSnapshotBody;
    std::string strRaftError;
    std::vector<std::string> vRaftProblems;
    // - 日志区间 (snapshot_index, last_index] 内的最高配置条目索引，0 表示没有。
    // - 由 RaftLog 写路径在同一批内维护；读取失败在 Raft 分项的 try 里报检测未完成。
    uint64_t u64MaxConfEntryIndex = 0;
    if (!fs::is_directory(pathRoot / "raft", resRootEc)) {
        // - 从未有过 Raft 库（如仅做过离线引导）：分项标 absent，各字段 unknown。
        jsRaft = {
            {"status", "absent"},
            {"snapshot_index", "unknown"},
            {"snapshot_term", "unknown"},
            {"commit_index", "unknown"},
            {"last_applied", "unknown"},
            {"last_index", "unknown"},
            {"install_pending", "unknown"},
            {"entries", "unknown"},
            {"contiguous", "unknown"},
            {"bounds_sane", "unknown"},
            {"missing_index", "unknown"},
            {"unchecked_fields", Json::array({"*（无 Raft 库）"})},
        };
    } else {
        bRaftPresent = true;
        try {
            upLog = std::make_unique<RaftLog>(config, config.m_strNodeId);
            upLog->openReadOnly();
            optMarker = upLog->pendingSnapshotInstall();
            optFileDesc = upLog->loadSnapshotFile();
            optSnapshotBody = upLog->loadSnapshot();
            const RaftLog::LogContinuityReport continuity = upLog->inspectLogContinuity();
            if (!continuity.m_bComplete) {
                strRaftError = continuity.m_strError;
                bRaftComplete = false;
            } else {
                bRaftComplete = true;
                if (!continuity.m_bContiguous) {
                    vRaftProblems.push_back("日志不连续（首个缺失索引 " +
                                            std::to_string(continuity.m_u64MissingIndex) + "）");
                }
                if (!continuity.m_bBoundsSane) {
                    vRaftProblems.push_back("边界不自洽（快照 ≤ 已应用 ≤ 已提交 ≤ 末条不成立）");
                }
                // - 配置条目索引的读取（旧数据目录会在这里做一次补齐扫描）也在本 try 内。
                // - 读不出来只能报检测未完成，不能当成"没有配置条目"而漏判降级。
                u64MaxConfEntryIndex = upLog->maxConfEntryIndex();
            }
            Json jsMarker = Json(nullptr);
            bool bInstallBoundaryOk = true;
            if (optMarker.has_value()) {
                // - 安装 pending：标记必须与现场一致（文件存在且大小一致），正文还要校验摘要。
                // - 不一致说明安装无法重入完成，属异常而非已知状态。
                bInstallBoundaryOk = upLog->snapshotMatchesMarker(*optMarker);
                if (!bInstallBoundaryOk) {
                    vRaftProblems.push_back("安装标记与现场不一致（快照正文/文件缺失或摘要不符）");
                }
                jsMarker = {{"index", optMarker->m_u64Index},
                            {"term", optMarker->m_u64Term},
                            {"is_file", optMarker->isFile()},
                            {"desc_path", optMarker->m_desc.m_strPath},
                            {"matches", bInstallBoundaryOk}};
            }
            jsRaft = {{"status", vRaftProblems.empty() ? "healthy" : "abnormal"},
                      {"snapshot_index", upLog->snapshotIndex()},
                      {"snapshot_term", upLog->snapshotTerm()},
                      {"commit_index", upLog->commitIndex()},
                      {"last_applied", upLog->lastApplied()},
                      {"last_index", upLog->lastIndex()},
                      {"install_pending", optMarker.has_value()},
                      {"install_boundary_ok", optMarker.has_value() ? Json(bInstallBoundaryOk)
                                                                    : Json("unknown")},
                      {"install_marker", jsMarker},
                      {"entries", continuity.m_u64Entries},
                      {"contiguous", continuity.m_bContiguous},
                      {"bounds_sane", continuity.m_bBoundsSane},
                      {"missing_index", continuity.m_u64MissingIndex},
                      {"problems", vRaftProblems}};
        } catch (const std::exception &errorException) {
            strRaftError = errorException.what();
            jsRaft = {{"status", "not_completed"}, {"error", strRaftError}};
        }
    }

    // - 快照分项独立判定：不由 snapshot_index 推断，也不依赖 MetaState 的结论。
    std::vector<std::string> vSnapshotProblems;
    std::vector<std::string> vUnchecked;
    const fs::path pathSnapshotDir = snapshotDirForRoot(pathRoot);
    std::vector<std::string> vReferencedPaths;
    if (optFileDesc.has_value()) {
        vReferencedPaths.push_back(optFileDesc->m_desc.m_strPath);
    }
    if (optMarker.has_value() && optMarker->isFile()) {
        vReferencedPaths.push_back(optMarker->m_desc.m_strPath);
    }
    std::map<std::string, SnapshotFileAudit> mapFileAudits;
    Json jsFiles = Json::array();
    Json jsSnapshotSamples = Json::array();
    bool bSnapshotSamplesTruncated = false;
    uint64_t u64StaleTemp = 0;
    uint64_t u64Orphans = 0;
    uint64_t u64FileBadKeys = 0;
    for (const fs::path &pathFile : listSnapshotFiles(pathSnapshotDir)) {
        const std::string strName = pathFile.filename().string();
        if (endsWith(strName, ".sp3.tmp")) {
            ++u64StaleTemp;  // 导出中途崩溃留下的临时文件：可清理，不算损坏。
            continue;
        }
        if (!endsWith(strName, ".sp3")) {
            continue;
        }
        const std::string strPath = pathFile.string();
        const bool bReferenced =
            std::find(vReferencedPaths.begin(), vReferencedPaths.end(), strPath) !=
            vReferencedPaths.end();
        SnapshotFileAudit audit = auditSnapshotFile(strPath);
        mapFileAudits[strPath] = audit;
        if (!bReferenced) {
            ++u64Orphans;
        }
        u64FileBadKeys += audit.m_u64BadKeys;
        for (const auto &jsSample : audit.m_jsSamples) {
            if (jsSnapshotSamples.size() >= kMaxFindings) {
                bSnapshotSamplesTruncated = true;
                break;
            }
            jsSnapshotSamples.push_back(jsSample);
        }
        Json jsEntry = {{"name", strName},
                        {"referenced", bReferenced},
                        {"bytes", audit.m_u64Bytes},
                        {"records", audit.m_u64Records},
                        {"bad_keys", audit.m_u64BadKeys}};
        if (audit.m_bOk && audit.m_u64BadKeys == 0) {
            jsEntry["status"] = "healthy";
        } else {
            jsEntry["status"] = "abnormal";
            jsEntry["reason"] = audit.m_bOk ? "bad_key_layout" : audit.m_strError;
            vSnapshotProblems.push_back(strName + ": " +
                                        (audit.m_bOk ? "键布局不合协议" : audit.m_strError));
        }
        jsFiles.push_back(jsEntry);
    }
    // - 被描述符或安装标记引用的文件必须实际存在（路径可能因数据目录搬迁而失效）。
    for (const std::string &strReferenced : vReferencedPaths) {
        if (mapFileAudits.find(strReferenced) == mapFileAudits.end()) {
            vSnapshotProblems.push_back("被引用的快照文件不存在: " + strReferenced);
        }
    }

    std::string strSource = "none";
    bool bHasFormat = false;
    uint64_t u64Format = 0;
    uint64_t u64Records = 0;
    uint64_t u64BadKeys = u64FileBadKeys;
    bool bDuplicateCheckKnown = true;
    std::string strDuplicateState = "none";
    if (optFileDesc.has_value()) {
        strSource = "descriptor";
        bHasFormat = true;
        u64Format = kSnapshotFormat;
        const SnapshotFileDescriptor &desc = optFileDesc->m_desc;
        const auto iterAudit = mapFileAudits.find(desc.m_strPath);
        if (iterAudit == mapFileAudits.end()) {
            // - 上面已报"被引用的文件不存在"。
        } else {
            const SnapshotFileAudit &audit = iterAudit->second;
            u64Records = audit.m_u64Records;
            if (audit.m_bOk) {
                if (audit.m_u64Bytes != desc.m_u64Bytes) {
                    vSnapshotProblems.push_back("描述符长度与文件不一致");
                }
                if (audit.m_strTotalSha256 != desc.m_strSha256) {
                    vSnapshotProblems.push_back("描述符 total_sha256 与文件不一致");
                }
                if (audit.m_header.m_u64SnapshotIndex != desc.m_u64Index ||
                    audit.m_header.m_u64SnapshotTerm != desc.m_u64Term) {
                    vSnapshotProblems.push_back("描述符边界与文件头部不一致");
                }
                if (desc.m_u64CommitIndex != 0 &&
                    audit.m_header.m_u64CommitIndex != desc.m_u64CommitIndex) {
                    vSnapshotProblems.push_back("描述符提交边界与文件头部不一致");
                }
            }
        }
    } else if (optSnapshotBody.has_value() && !optSnapshotBody->empty()) {
        strSource = "raft_body";
        const SnapshotBodyAudit bodyAudit = auditSnapshotBody(*optSnapshotBody);
        bHasFormat = bodyAudit.m_bHasFormat;
        u64Format = bodyAudit.m_u64Format;
        u64Records = bodyAudit.m_u64Records;
        bDuplicateCheckKnown = bodyAudit.m_bDuplicateCheckKnown;
        strDuplicateState = bodyAudit.m_bDuplicateCheckKnown ? "none" : "unknown";
        if (!bodyAudit.m_bOk) {
            vSnapshotProblems.push_back("快照正文: " + bodyAudit.m_strError);
        }
        if (!bodyAudit.m_bHasFormat && bodyAudit.m_bHasUfffd) {
            // - 旧格式含 U+FFFD：键曾被编码替换破坏；与恢复策略一致，拒绝恢复。
            vSnapshotProblems.push_back("旧格式快照正文含 U+FFFD（键已被替换破坏）");
        } else if (bodyAudit.m_bHasFormat && bodyAudit.m_bHasUfffd) {
            // - v2 的键值一律 base64（纯 ASCII）：正文出现原始 U+FFFD 字节即被替换破坏。
            vSnapshotProblems.push_back("v2 快照正文含原始 U+FFFD 字节（编码已被替换破坏）");
        }
        if (optMarker.has_value() && !optMarker->isFile() &&
            bodyAudit.m_strSha256 != optMarker->m_strSha256) {
            vSnapshotProblems.push_back("安装标记 sha256 与快照正文不一致");
        }
    } else if (u64Orphans > 0) {
        strSource = "files_only";
    }
    if (!bDuplicateCheckKnown) {
        vUnchecked.push_back("duplicate_keys（旧格式 JSON 对象已折叠重复键，无法判定）");
    }

    std::string strSnapshotStatus;
    if (optFileDesc.has_value() || (optSnapshotBody.has_value() && !optSnapshotBody->empty()) ||
        u64Orphans > 0) {
        strSnapshotStatus = vSnapshotProblems.empty() ? "healthy" : "abnormal";
    } else if (!vSnapshotProblems.empty()) {
        strSnapshotStatus = "abnormal";
    } else if (!bRaftPresent) {
        // - 无 Raft 库：快照状态无从谈起，标 absent，不当作健康推断。
        strSnapshotStatus = "absent";
    } else {
        strSnapshotStatus = "none";
    }
    const Json jsSnapshot = {
        {"status", strSnapshotStatus},
        {"source", strSource},
        {"format", bHasFormat ? Json(u64Format) : Json("unknown")},
        {"path", optFileDesc.has_value() ? Json(optFileDesc->m_desc.m_strPath) : Json("unknown")},
        {"records", u64Records},
        {"bad_keys", u64BadKeys},
        {"duplicate_keys", strDuplicateState},
        {"install_pending", optMarker.has_value()},
        {"orphan_files", u64Orphans},
        {"stale_temp_files", u64StaleTemp},
        {"files", jsFiles},
        {"bad_keys_sample", jsSnapshotSamples},
        {"bad_keys_sample_truncated", bSnapshotSamplesTruncated},
        {"problems", vSnapshotProblems},
        {"unchecked_fields", vUnchecked},
    };

    // - 成员配置分项（只读）。
    // - 投票集以持久化 conf 为权威；CLUSTER_NODES 只用于首次播种与漂移诊断。
    Json jsMembership = Json::object();
    bool bMembershipDrift = false;
    if (!bRaftPresent) {
        jsMembership = {{"status", "absent"},
                        {"source", "none"},
                        {"unchecked_fields", Json::array({"*（无 Raft 库）"})}};
    } else if (!bRaftComplete || upLog == nullptr) {
        jsMembership = {{"status", "unknown"},
                        {"error", strRaftError.empty() ? "Raft 日志检测未完成" : strRaftError}};
    } else {
        const RaftConfState conf = upLog->confState();
        const std::vector<std::string> vVoters =
            conf.m_bSeeded ? conf.m_vVoters : config.m_vClusterNodes;
        std::vector<std::string> vConfigured = config.m_vClusterNodes;
        std::vector<std::string> vSorted = vVoters;
        std::sort(vConfigured.begin(), vConfigured.end());
        std::sort(vSorted.begin(), vSorted.end());
        bMembershipDrift = vConfigured != vSorted;
        Json jsVoters = Json::array();
        for (const std::string &strNode : vVoters) {
            jsVoters.push_back(strNode);
        }
        Json jsLearners = Json::array();
        for (const std::string &strNode : conf.m_vLearners) {
            jsLearners.push_back(strNode);
        }
        std::vector<std::string> vProblems;
        if (bMembershipDrift) {
            vProblems.push_back("CLUSTER_NODES 与持久化 conf 不一致（投票集以 conf 为准）");
        }
        // 降级阻断判据（设计 §4.13）：以下三条同时成立才允许原地降级。
        //
        // - conf_index 为 0。
        // - 日志中没有配置条目。
        // - 投票集与 CLUSTER_NODES 一致。
        //
        // 未压缩的配置条目必须单独检查：追加后、提交前崩溃时 conf_state 仍指向上一条
        // 已提交配置（conf_index 可能为 0），旧二进制重放到该条目会因未知 op fail-stop，
        // 只看 conf_index 会误报可降级。
        // 成本 O(1)：RaftLog 在写日志的同一 sync 批次维护"仍存在的配置条目索引"
        // （含追加截断、truncateFrom、快照压缩与安装丢弃后缀的清理），这里只把最高索引
        // 与快照边界比较，不逐条扫描日志区间（旧实现是 O(日志长度)）。
        // 判据不弱化：区间 (snapshot_index, last_index] 里只要还有配置条目，其索引必然
        // 大于快照边界，必然判 blocked=true；索引打开时还会校验水位任期，被别的版本改写
        // 过的日志会退回全量补扫，不靠过期索引下结论。
        const bool bConfEntryInLog = u64MaxConfEntryIndex > upLog->snapshotIndex();
        const bool bDowngradeBlocked =
            conf.m_u64ConfIndex > 0 || bConfEntryInLog || bMembershipDrift;
        std::string strDowngradeReason;
        if (conf.m_u64ConfIndex > 0) {
            strDowngradeReason =
                "已发生成员变更（conf_index>0）：旧二进制重放配置条目会因未知 op fail-stop，"
                "且按 CLUSTER_NODES 投票会与已生效配置分叉";
        } else if (bConfEntryInLog) {
            strDowngradeReason =
                "日志中仍有未压缩的配置条目（尚未提交）：旧二进制重放它会因未知 op fail-stop";
        } else if (bMembershipDrift) {
            strDowngradeReason =
                "CLUSTER_NODES 与持久化 conf 不一致：旧二进制会按配置表投票，与已生效配置分叉";
        }
        jsMembership = {{"status", vProblems.empty() ? "healthy" : "abnormal"},
                        {"source", conf.m_bSeeded ? "conf" : "legacy_config"},
                        {"conf_index", conf.m_u64ConfIndex},
                        {"committed_conf_index", conf.m_u64CommittedIndex},
                        {"voters", jsVoters},
                        {"learners", jsLearners},
                        {"drift", bMembershipDrift},
                        {"downgrade_blocked", bDowngradeBlocked},
                        {"problems", vProblems}};
        if (bDowngradeBlocked) {
            jsMembership["reason"] = strDowngradeReason;
        }
    }

    // 总体判定与退出码约定。
    std::vector<std::string> vAbnormalSections;
    if (bMetaComplete && jsMeta.value("status", std::string()) != "healthy") {
        vAbnormalSections.push_back("meta_state");
    }
    if (bRaftComplete && !vRaftProblems.empty()) {
        vAbnormalSections.push_back("raft_log");
    }
    // 快照分项独立于 Raft 分项的完成度：有无 Raft 库都要如实计入异常。
    if (strSnapshotStatus == "abnormal") {
        vAbnormalSections.push_back("snapshot");
    }
    // Blob 回收前置检查（§4.3）：引用缺失或非 COMMITTED 的 Blob 属既有损坏，
    // 如实计入异常（退出码 2）；运维必须先处置再启用 safe_blob_gc。
    if (bBlobGcComplete && jsBlobGc.value("status", std::string()) == "abnormal") {
        vAbnormalSections.push_back("blob_gc");
    }
    // 成员漂移只告警并计入异常，不把节点判为不可服务；投票集仍以 conf 为准。
    if (bMembershipDrift) {
        vAbnormalSections.push_back("membership");
    }
    const bool bComplete = bMetaComplete && bBlobGcComplete && bCancelResolutionComplete &&
                           bChunkGcV2Complete && (!bRaftPresent || bRaftComplete);
    std::string strIncompleteReason;
    if (!bMetaComplete) {
        strIncompleteReason = "MetaState 检测未完成: " + strMetaError;
    } else if (!bBlobGcComplete) {
        strBlobGcError = jsBlobGc.value("error", std::string("扫描失败"));
        strIncompleteReason = "Blob 回收前置检查未完成: " + strBlobGcError;
    } else if (!bCancelResolutionComplete) {
        strIncompleteReason = "取消裁决历史诊断未完成: " +
                              jsCancelResolution.value("error", std::string("扫描失败"));
    } else if (!bChunkGcV2Complete) {
        strIncompleteReason = "跨代 GC 迁移盘点未完成: " +
                              jsChunkGcV2.value("error", std::string("扫描失败"));
    } else if (bRaftPresent && !bRaftComplete) {
        strIncompleteReason = "Raft 日志检测未完成: " + strRaftError;
    }
    Json jsOverall = Json::object();
    if (!bComplete) {
        jsOverall = {{"status", "incomplete"},
                     {"exit_code", 1},
                     {"reason", strIncompleteReason},
                     {"abnormal_sections", vAbnormalSections}};
        result.m_strError = strIncompleteReason;
    } else if (!vAbnormalSections.empty()) {
        jsOverall = {{"status", "abnormal"}, {"exit_code", 2}, {"abnormal_sections", vAbnormalSections}};
    } else {
        jsOverall = {{"status", "healthy"}, {"exit_code", 0}, {"abnormal_sections", Json::array()}};
    }
    result.m_bComplete = bComplete;
    result.m_bHealthy = bComplete && vAbnormalSections.empty();
    result.m_nExitCode = bComplete ? (vAbnormalSections.empty() ? 0 : 2) : 1;
    result.m_jsSections = {{"meta_state", jsMeta},
                           {"snapshot", jsSnapshot},
                           {"raft_log", jsRaft},
                           {"blob_gc", jsBlobGc},
                           {"cancel_resolution", jsCancelResolution},
                           {"chunk_gc_v2", jsChunkGcV2},
                           {"membership", jsMembership},
                           {"overall", jsOverall}};
    return result;
}

}  // namespace engine
}  // namespace sp
