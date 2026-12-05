/**
 * @file rebuildsnapshot.cpp
 * @brief 离线重建快照：从 MetaState 重新导出，并用 Raft 库的边界发布描述符。
 *
 * 约束：
 *   - 现场缺数据目录、元数据库或 Raft 库时一律判未完成，重建不创建任何目录。
 *   - 取实例锁先于任何写入，服务运行期间拒绝执行。
 *   - 新快照必须复验通过才发布：长度、头部边界、键族计数与坏键逐项核对。
 *   - 失败不改动现场：仅当导出文件与旧快照路径不同才回收它。
 */

#include "engine/rebuildsnapshot.h"

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/crypto.h"
#include "common/fsutil.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/raftlog.h"
#include "engine/snapshotfile.h"

namespace sp {
namespace engine {
namespace {

namespace fs = std::filesystem;

// 四个受影响的数值键族，都在 meta CF。
// 名字与 MetaState::inspectStateReport 的 meta_keys 字段一一对应，
// 是 MetaState 内容与新快照内容之间的对照维度。
constexpr size_t kKeyFamilies = 4;
const char *const kArrKeyFamilyNames[kKeyFamilies] = {
    "object_chunk_ref", "package_version", "annotation_episode", "annotation_review"};
constexpr size_t kNoFamily = kKeyFamilies;

// 归族只用 keycodec::checkKeyLayout 一个判据，与只读检测、快照体检共用。
// 不在这里另写按字节猜形状的规则：同一份键空间在两处判定里必须得出同一结论。
size_t keyFamilyIndex(KeyLayoutVerdict eVerdict) {
    switch (eVerdict) {
        case KeyLayoutVerdict::kObjectChunkOk:
        case KeyLayoutVerdict::kObjectChunkBad:
            return 0;
        case KeyLayoutVerdict::kPackageVersionOk:
        case KeyLayoutVerdict::kPackageVersionBad:
            return 1;
        case KeyLayoutVerdict::kAnnotationEpisodeOk:
        case KeyLayoutVerdict::kAnnotationEpisodeBad:
            return 2;
        case KeyLayoutVerdict::kAnnotationReviewOk:
        case KeyLayoutVerdict::kAnnotationReviewBad:
            return 3;
        default:
            return kNoFamily;
    }
}

bool isBadKeyVerdict(KeyLayoutVerdict eVerdict) {
    return eVerdict == KeyLayoutVerdict::kObjectChunkBad ||
           eVerdict == KeyLayoutVerdict::kPackageVersionBad ||
           eVerdict == KeyLayoutVerdict::kAnnotationEpisodeBad ||
           eVerdict == KeyLayoutVerdict::kAnnotationReviewBad;
}

// 流式统计一份 format:3 快照文件。
//
// - 统计内容：记录数、四个键族的键数、meta CF 的坏键数与其他键数、total_sha256。
// - 逐条 readRecord，内存占用与单条记录大小成正比，不把整份快照读进内存。
struct SnapshotFileCount {
    bool m_bOk = false;
    std::string m_strError;
    uint64_t m_u64Bytes = 0;
    uint64_t m_u64Records = 0;
    std::array<uint64_t, kKeyFamilies> m_arrFamilyKeys{};
    uint64_t m_u64MetaBadKeys = 0;    // 布局不合协议的 meta 键
    uint64_t m_u64MetaOtherKeys = 0;  // meta CF 中不属于四个数值键族的键
    uint64_t m_u64HeaderIndex = 0;
    uint64_t m_u64HeaderTerm = 0;
    uint64_t m_u64HeaderCommitIndex = 0;
    std::string m_strSha256;
    bool m_bShaMatched = false;
};

SnapshotFileCount countSnapshotFile(const std::string &strPath, const std::string &strExpectedSha) {
    SnapshotFileCount count;
    std::error_code resTypeEc;
    if (!fs::is_regular_file(strPath, resTypeEc)) {
        count.m_strError = "不是普通文件或不存在";
        return count;
    }
    std::error_code resSizeEc;
    count.m_u64Bytes = static_cast<uint64_t>(fs::file_size(strPath, resSizeEc));
    if (resSizeEc) {
        count.m_strError = "文件大小读取失败";
        return count;
    }
    const int hFd = ::open(strPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (hFd < 0) {
        count.m_strError = "快照文件打开失败";
        return count;
    }
    SnapshotFileReader reader(hFd, count.m_u64Bytes);
    std::string strError;
    SnapshotFileHeader header;
    if (!reader.readHeader(&header, &strError)) {
        ::close(hFd);
        count.m_strError = strError;
        return count;
    }
    count.m_u64HeaderIndex = header.m_u64SnapshotIndex;
    count.m_u64HeaderTerm = header.m_u64SnapshotTerm;
    count.m_u64HeaderCommitIndex = header.m_u64CommitIndex;
    while (count.m_u64Records < reader.recordCount()) {
        uint8_t u8CfId = 0;
        std::string strKey;
        std::string strValue;
        bool bHasMore = false;
        if (!reader.readRecord(&u8CfId, &strKey, &strValue, &bHasMore, &strError)) {
            ::close(hFd);
            count.m_strError = strError;
            return count;
        }
        ++count.m_u64Records;
        if (u8CfId == kU8SnapshotCfIdMeta) {
            const KeyLayoutVerdict eVerdict = checkKeyLayout(strKey);
            const size_t nFamily = keyFamilyIndex(eVerdict);
            if (isBadKeyVerdict(eVerdict)) {
                ++count.m_u64MetaBadKeys;
            } else if (nFamily < kKeyFamilies) {
                ++count.m_arrFamilyKeys[nFamily];
            } else {
                ++count.m_u64MetaOtherKeys;
            }
        }
        if (!bHasMore) {
            break;
        }
    }
    if (!reader.finishVerify(strExpectedSha, &strError, &count.m_strSha256)) {
        ::close(hFd);
        count.m_strError = strError;
        return count;
    }
    ::close(hFd);
    count.m_bShaMatched = strExpectedSha.empty() || count.m_strSha256 == strExpectedSha;
    count.m_bOk = true;
    return count;
}

// 从 MetaState 的只读检测报告里取出四个键族的键数。
//
// - 逐族统计只在 MetaState 侧做，是唯一来源；本函数只做字段提取。
// - 字段缺失即报重建未完成，不把缺字段当成 0。
bool extractFamilyCounts(const Json &jsMeta, std::array<uint64_t, kKeyFamilies> *parrCounts,
                         std::string *pstrError) {
    if (!jsMeta.contains("meta_keys") || !jsMeta["meta_keys"].is_object()) {
        *pstrError = "MetaState 检测报告缺少 meta_keys 对象";
        return false;
    }
    const Json &jsFamilies = jsMeta["meta_keys"];
    for (size_t nFamily = 0; nFamily < kKeyFamilies; ++nFamily) {
        const char *szName = kArrKeyFamilyNames[nFamily];
        if (!jsFamilies.contains(szName) || !jsFamilies[szName].is_object() ||
            !jsFamilies[szName].contains("keys") || !jsFamilies[szName]["keys"].is_number()) {
            *pstrError = std::string("MetaState 检测报告缺少键族计数: ") + szName;
            return false;
        }
        (*parrCounts)[nFamily] = jsFamilies[szName]["keys"].get<uint64_t>();
    }
    return true;
}

Json buildFamilyJson(const std::array<uint64_t, kKeyFamilies> &arrCounts) {
    Json jsFamilies = Json::object();
    for (size_t nFamily = 0; nFamily < kKeyFamilies; ++nFamily) {
        jsFamilies[kArrKeyFamilyNames[nFamily]] = arrCounts[nFamily];
    }
    return jsFamilies;
}

// ---- 重建流程的状态与报告汇总 ----
// 失败分两类，与退出码一一对应：
// - m_strIncomplete 非空：未完成，退出码 1。
// - m_vProblems 非空：跑完但异常，退出码 2。
// - 两者都为空：完成且健康，退出码 0。
struct RebuildRun {
    Json m_jsMeta = Json::object();
    Json m_jsRaft = Json::object();
    Json m_jsBefore = Json::object();
    Json m_jsAfter = Json::object();
    std::vector<std::string> m_vProblems;
    std::string m_strIncomplete;
    std::string m_strAction = "none";
    uint64_t m_u64RemovedOrphans = 0;

    OfflineSnapshotRebuild finish() const {
        OfflineSnapshotRebuild result;
        Json jsOverall = Json::object();
        if (!m_strIncomplete.empty()) {
            result.m_bComplete = false;
            result.m_nExitCode = 1;
            result.m_strError = m_strIncomplete;
            jsOverall = {{"status", "incomplete"},
                         {"exit_code", 1},
                         {"reason", m_strIncomplete},
                         {"problems", m_vProblems}};
        } else if (!m_vProblems.empty()) {
            result.m_bComplete = true;
            result.m_nExitCode = 2;
            jsOverall = {{"status", "abnormal"},
                         {"exit_code", 2},
                         {"action", m_strAction},
                         {"problems", m_vProblems}};
        } else {
            result.m_bComplete = true;
            result.m_bHealthy = true;
            result.m_nExitCode = 0;
            jsOverall = {{"status", "healthy"},
                         {"exit_code", 0},
                         {"action", m_strAction},
                         {"problems", Json::array()}};
        }
        jsOverall["removed_orphan_files"] = m_u64RemovedOrphans;
        result.m_jsReport = {{"meta_state", m_jsMeta},
                             {"raft_log", m_jsRaft},
                             {"snapshot_before", m_jsBefore},
                             {"snapshot_after", m_jsAfter},
                             {"overall", jsOverall}};
        return result;
    }
};

// 删除本次导出的文件，仅当它不等于旧快照路径。
//
// - 文件名由边界与内容摘要派生，同路径即同内容，那就是旧快照本体；
// 删掉会把重建失败不改动现场变成重建失败丢掉旧快照。
// - 路径不同说明是本次新建、旧快照另有其文件，此时回收以恢复现场。
void discardExportedFile(const std::string &strPath, const std::vector<std::string> &vKeepPaths) {
    if (strPath.empty()) {
        return;
    }
    for (const std::string &strKeep : vKeepPaths) {
        if (!strKeep.empty() && strKeep == strPath) {
            return;
        }
    }
    std::error_code resRemoveEc;
    fs::remove(strPath, resRemoveEc);
}

}  // namespace

OfflineSnapshotRebuild rebuildOfflineSnapshot(const Config &config) {
    RebuildRun run;
    const fs::path pathRoot = config.m_pathRoot;

    // ---- 现场存在性，先于任何写入判定 ----
    // 数据目录、元数据库或 Raft 库缺失时无从确定边界与内容：一律判未完成，
    // 不先建库再给一份健康报告，与只读检测同一约定。
    std::error_code resEc;
    if (!fs::is_directory(pathRoot, resEc)) {
        run.m_strIncomplete = "数据目录不存在（重建不创建）: " + pathRoot.string();
        return run.finish();
    }
    const fs::path pathMeta = pathRoot / "meta";
    if (!fs::is_directory(pathMeta, resEc)) {
        run.m_strIncomplete = "元数据库目录不存在（重建不创建）: " + pathMeta.string();
        return run.finish();
    }
    const fs::path pathRaft = pathRoot / "raft";
    if (!fs::is_directory(pathRaft, resEc)) {
        run.m_strIncomplete = "Raft 库目录不存在（无法确定快照边界）: " + pathRaft.string();
        return run.finish();
    }

    // ---- 实例锁：服务运行期间持有同一把 flock ----
    // 拿不到即拒绝。本判定在存在性检查之后、MetaState 与 Raft 库打开以及任何文件写入之前，
    // 因此服务在跑与现场不完整两条失败路径都不改动现场。
    std::unique_ptr<sp::InstanceLock> upLock;
    try {
        upLock = std::make_unique<sp::InstanceLock>(pathRoot / "instance.lock");
    } catch (const std::exception &errorException) {
        run.m_strIncomplete = std::string("取实例锁失败（须先停止服务）: ") + errorException.what();
        return run.finish();
    }

    // 只读阶段：一致性判定、边界、旧快照摘要、导出与复验。
    std::vector<std::string> vOldPaths;   // 发布前**不得**删除的旧快照路径
    std::string strExportedPath;          // 本次导出的文件（复验通过后才发布）
    SnapshotFileDescriptor descExport;    // 复验通过的新快照描述符
    // 离线重建必须携带 conf_state，且 conf_index 不得越过新快照边界。
    RaftConfState confAtRead;
    bool bConfSeeded = false;
    std::string strConfJson;
    uint64_t u64OldSnapIndex = 0;
    uint64_t u64OldSnapTerm = 0;
    uint64_t u64BoundIndex = 0;
    uint64_t u64BoundTerm = 0;
    uint64_t u64CommitIndex = 0;
    std::unique_ptr<MetaState> upState;
    try {
        upState = std::make_unique<MetaState>(config, config.m_strNodeId);
        upState->openReadOnly();

        // ---- MetaState 一致性，是后续导出前提 ----
        // 判据取自 MetaState::inspectStateReport：四个数值键族的坏键、坏值与无法判定计数
        // 任一非零即拒绝。
        // 键含原始 U+FFFD 字节只作信号、不作拒绝依据：合法的大端整数本身可以含 EF BF BD
        // 三字节，而损坏必然让定长后缀不再是 4 或 8 字节，会落进坏键统计。
        run.m_jsMeta = parseJsonStrict(upState->inspectStateReport(), "inspect_report");
        std::array<uint64_t, kKeyFamilies> arrFamilyKeys{};
        std::string strCountError;
        if (!extractFamilyCounts(run.m_jsMeta, &arrFamilyKeys, &strCountError)) {
            run.m_strIncomplete = strCountError;
            return run.finish();
        }
        if (run.m_jsMeta.value("status", std::string()) != "healthy") {
            run.m_vProblems.push_back(
                "MetaState 键空间异常（bad_keys/bad_values/undecidable 非零）：情况 A/B "
                "的前提不成立，拒绝从已损坏的键空间导出快照");
            return run.finish();
        }

        // ---- Raft 边界（只读）----
        uint64_t u64LastIndex = 0;
        std::optional<RaftLog::SnapshotFileRecord> optDesc;
        std::optional<std::string> optBody;
        {
            RaftLog log(config, config.m_strNodeId);
            log.openReadOnly();
            u64OldSnapIndex = log.snapshotIndex();
            u64OldSnapTerm = log.snapshotTerm();
            u64CommitIndex = log.commitIndex();
            u64LastIndex = log.lastIndex();
            confAtRead = log.confState();
            bConfSeeded = confAtRead.m_bSeeded;
            optDesc = log.loadSnapshotFile();
            optBody = log.loadSnapshot();
            const RaftLog::LogContinuityReport continuity = log.inspectLogContinuity();
            // 挂起的安装标记：MetaState 可能是安装中途的内容，重建会把它固化成已提交。
            // 这里拒绝，交由启动路径重入完成或后续修复工具处置。
            const auto optMarker = log.pendingSnapshotInstall();
            const uint64_t u64LastApplied = log.lastApplied();
            // 任期必须在 close() 之前取：termAt 走 DB 句柄，close 之后句柄已空。
            const auto optTermAtApplied = log.termAt(u64LastApplied);
            log.close();
            run.m_jsRaft = {{"snapshot_index", u64OldSnapIndex},
                            {"snapshot_term", u64OldSnapTerm},
                            {"last_applied", u64LastApplied},
                            {"commit_index", u64CommitIndex},
                            {"last_index", u64LastIndex},
                            {"entries", continuity.m_u64Entries},
                            {"contiguous", continuity.m_bContiguous},
                            {"bounds_sane", continuity.m_bBoundsSane},
                            {"install_pending", optMarker.has_value()}};
            if (!continuity.m_bComplete) {
                run.m_strIncomplete = "Raft 日志检测未完成: " + continuity.m_strError;
                return run.finish();
            }
            if (!continuity.m_bContiguous) {
                run.m_vProblems.push_back("Raft 日志不连续（首个缺失索引 " +
                                          std::to_string(continuity.m_u64MissingIndex) +
                                          "）：拒绝重建");
                return run.finish();
            }
            if (!continuity.m_bBoundsSane) {
                run.m_vProblems.push_back(
                    "Raft 边界不自洽（快照 <= 已应用 <= 已提交 <= 末条不成立）：拒绝重建");
                return run.finish();
            }
            if (optMarker.has_value()) {
                run.m_vProblems.push_back(
                    "存在未完成的快照安装标记（安装中途的 MetaState 不可作为导出源）：拒绝重建");
                return run.finish();
            }
            // 边界裁决：snapshot_index 取 lastApplied，term 取 termAt(lastApplied)。
            u64BoundIndex = u64LastApplied;
            if (!optTermAtApplied.has_value()) {
                run.m_strIncomplete = "无法确定 lastApplied 处的任期（日志已压缩且不等于快照边界）";
                return run.finish();
            }
            u64BoundTerm = *optTermAtApplied;
            // 配置条目已越过新快照边界时，重建后的快照无法如实携带成员表。
            // 这里拒绝，现场逐字节不变，由启动后的正常快照流程处理。
            if (bConfSeeded && confAtRead.m_u64ConfIndex > u64BoundIndex) {
                run.m_strIncomplete =
                    "成员配置索引越过重建快照边界（conf_index=" +
                    std::to_string(confAtRead.m_u64ConfIndex) + " > " +
                    std::to_string(u64BoundIndex) + "），拒绝重建";
                return run.finish();
            }
            if (bConfSeeded) {
                strConfJson = encodeConfStateJson(confAtRead);
            }
        }

        // ---- 旧快照摘要。损坏不是拒绝理由，重建的前提正是旧内容不可用 ----
        if (optDesc.has_value()) {
            vOldPaths.push_back(optDesc->m_desc.m_strPath);
        }
        if (optDesc.has_value()) {
            const SnapshotFileDescriptor &descOld = optDesc->m_desc;
            const SnapshotFileCount countOld =
                countSnapshotFile(descOld.m_strPath, descOld.m_strSha256);
            Json jsOldProblems = Json::array();
            if (!countOld.m_bOk) {
                jsOldProblems.push_back("快照文件不可读或校验失败: " + countOld.m_strError);
            } else {
                if (countOld.m_u64Bytes != descOld.m_u64Bytes) {
                    jsOldProblems.push_back("描述符长度与文件不一致");
                }
                if (!countOld.m_bShaMatched) {
                    jsOldProblems.push_back("描述符 total_sha256 与文件不一致");
                }
                if (countOld.m_u64HeaderIndex != descOld.m_u64Index ||
                    countOld.m_u64HeaderTerm != descOld.m_u64Term) {
                    jsOldProblems.push_back("描述符边界与文件头部不一致");
                }
                if (countOld.m_u64MetaBadKeys > 0) {
                    jsOldProblems.push_back("快照文件内含布局不合协议的 meta 键");
                }
            }
            run.m_jsBefore = {
                {"source", "descriptor"},
                {"path", descOld.m_strPath},
                {"index", descOld.m_u64Index},
                {"term", descOld.m_u64Term},
                {"commit_index", descOld.m_u64CommitIndex},
                {"bytes", descOld.m_u64Bytes},
                {"sha256", descOld.m_strSha256},
                {"records", countOld.m_bOk ? Json(countOld.m_u64Records) : Json("unknown")},
                {"file_verified", countOld.m_bOk},
                {"key_families", countOld.m_bOk ? buildFamilyJson(countOld.m_arrFamilyKeys)
                                                : Json("unknown")},
                {"problems", jsOldProblems}};
        } else if (optBody.has_value() && !optBody->empty()) {
            // 旧正文快照（v2 或无 format 字段）：整体在 Raft 库的单个值里，无法流式体检。
            // 只报边界、字节数与是否含被替换破坏的 U+FFFD 字节，不解析业务字段。
            run.m_jsBefore = {{"source", "raft_body"},
                              {"path", ""},
                              {"index", u64OldSnapIndex},
                              {"term", u64OldSnapTerm},
                              {"commit_index", u64CommitIndex},
                              {"bytes", optBody->size()},
                              {"sha256", sha256Hex(*optBody)},
                              {"records", "unknown"},
                              {"file_verified", false},
                              {"key_families", "unknown"},
                              {"has_ufffd", optBody->find("\xEF\xBF\xBD") != std::string::npos},
                              {"problems", Json::array()}};
        } else {
            run.m_jsBefore = {{"source", "none"},
                              {"path", ""},
                              {"index", u64OldSnapIndex},
                              {"term", u64OldSnapTerm},
                              {"bytes", 0},
                              {"records", 0},
                              {"file_verified", false},
                              {"key_families", "unknown"},
                              {"problems", Json::array()}};
        }

        // ---- 全新节点：没有日志也没有快照，没有可重建的内容 ----
        // 在 index 0 处导出一份空快照只会凭空造出一个边界，因此不改动现场。
        if (u64BoundIndex == 0 && u64OldSnapIndex == 0 && u64LastIndex == 0) {
            run.m_jsAfter = {{"path", ""}, {"index", 0}, {"term", 0}, {"bytes", 0}, {"records", 0}};
            return run.finish();
        }

        // ---- 从 MetaState 重新导出，临时文件、fsync 与原子改名都在导出路径内完成 ----
        // 提交边界取自 Raft 库：MetaState 离线时无从得知，导出头部必须与 Raft 边界一致。
        upState->setCommitIndex(u64CommitIndex);
        if (!upState->exportSnapshotFile(u64BoundIndex, u64BoundTerm, &descExport)) {
            run.m_strIncomplete = "快照导出失败（既有快照未改动）";
            return run.finish();
        }
        descExport.m_strConfJson = strConfJson;
        strExportedPath = descExport.m_strPath;

        // ---- 复验：新快照必须与 MetaState 的四族计数逐项一致，且不含坏键 ----
        // 导出返回 true 不是证据：键在编码或写入环节被破坏时，计数会先对不上。
        // 这是本用例的判别性锚点，见 tests/engine_repair_unit.cpp。
        const SnapshotFileCount countNew =
            countSnapshotFile(descExport.m_strPath, descExport.m_strSha256);
        std::vector<std::string> vNewProblems;
        if (!countNew.m_bOk) {
            vNewProblems.push_back("新快照文件复验失败: " + countNew.m_strError);
        } else {
            if (countNew.m_u64Bytes != descExport.m_u64Bytes) {
                vNewProblems.push_back("新快照长度与描述符不一致");
            }
            if (countNew.m_u64HeaderIndex != u64BoundIndex ||
                countNew.m_u64HeaderTerm != u64BoundTerm) {
                vNewProblems.push_back("新快照头部边界与重建边界不一致");
            }
            if (countNew.m_u64HeaderCommitIndex != u64CommitIndex) {
                vNewProblems.push_back("新快照头部提交边界与 Raft 边界不一致");
            }
            if (countNew.m_u64MetaBadKeys != 0) {
                vNewProblems.push_back("新快照含布局不合协议的 meta 键");
            }
            for (size_t nFamily = 0; nFamily < kKeyFamilies; ++nFamily) {
                if (countNew.m_arrFamilyKeys[nFamily] != arrFamilyKeys[nFamily]) {
                    vNewProblems.push_back(std::string("新快照键族计数与 MetaState 不一致: ") +
                                           kArrKeyFamilyNames[nFamily]);
                }
            }
        }
        if (!vNewProblems.empty()) {
            // 不发布未通过复验的文件；同路径即同内容，旧快照本体不删。
            discardExportedFile(strExportedPath, vOldPaths);
            strExportedPath.clear();
            for (const std::string &strProblem : vNewProblems) {
                run.m_vProblems.push_back(strProblem + "：已拒绝发布");
            }
            return run.finish();
        }
        run.m_jsAfter = {
            {"path", descExport.m_strPath},
            {"index", descExport.m_u64Index},
            {"term", descExport.m_u64Term},
            {"commit_index", u64CommitIndex},
            {"bytes", descExport.m_u64Bytes},
            {"sha256", descExport.m_strSha256},
            {"records", countNew.m_u64Records},
            {"key_families", buildFamilyJson(countNew.m_arrFamilyKeys)},
            {"membership_conf", strConfJson.empty()
                                     ? Json(nullptr)
                                     : parseJsonStrict(strConfJson, "membership_conf")},
            {"key_families_match_meta_state", true},
            {"bad_keys", 0},
            {"verified", true}};
    } catch (const std::exception &errorException) {
        run.m_strIncomplete =
            std::string("快照重建未完成（节点应处于停机状态）: ") + errorException.what();
        return run.finish();
    }

    // ---- 发布：描述符与边界在一个 sync 批次内落盘，旧正文键与陈旧描述符一并替换 ----
    try {
        RaftLog log(config, config.m_strNodeId);
        log.open();
        // 发布前复核：只读检查与实际写入之间不得有第三方改动现场。
        // 实例锁已排除服务实例，这里是自证。边界不一致时不发布，避免把不匹配的边界写进 Raft 库。
        const auto optTermAgain = log.termAt(log.lastApplied());
        if (log.lastApplied() != u64BoundIndex || log.snapshotIndex() != u64OldSnapIndex ||
            log.snapshotTerm() != u64OldSnapTerm || log.commitIndex() != u64CommitIndex ||
            !optTermAgain.has_value() || *optTermAgain != u64BoundTerm) {
            discardExportedFile(strExportedPath, vOldPaths);
            strExportedPath.clear();
            run.m_strIncomplete = "发布前复核失败：现场边界在重建期间发生变化（未发布描述符）";
            return run.finish();
        }
        if (!log.saveSnapshotFile(descExport, false)) {
            discardExportedFile(strExportedPath, vOldPaths);
            strExportedPath.clear();
            run.m_strIncomplete = "快照描述符发布失败（旧快照未被替换）";
            return run.finish();
        }
        log.close();
    } catch (const std::exception &errorException) {
        discardExportedFile(strExportedPath, vOldPaths);
        strExportedPath.clear();
        run.m_strIncomplete =
            std::string("快照描述符发布失败（节点应处于停机状态）: ") + errorException.what();
        return run.finish();
    }

    // ---- 发布后收尾：回收不再被引用的快照文件 ----
    // 描述符已 durable，删除不会造成库指向不存在的文件。被替换掉的损坏旧快照由此消失，
    // 与启动路径的孤儿清理是同一个函数；此后 inspect-state 才可能全零。
    run.m_strAction = "rebuilt";
    if (upState != nullptr) {
        try {
            run.m_u64RemovedOrphans = upState->cleanupOrphanSnapshotFiles(strExportedPath);
        } catch (const std::exception &errorException) {
            // 描述符已发布、快照已可恢复：回收失败只留下可清理的孤儿文件，按完成但异常报。
            run.m_vProblems.push_back(std::string("孤儿快照文件回收失败: ") +
                                      errorException.what());
        }
        upState->close();
    }
    return run.finish();
}

}  // namespace engine
}  // namespace sp
