/**
 * @file engine_gc_upload.cpp
 * @brief 上传与装配类命令的 apply 实现，以及跨节点 GC 的辅助函数。
 *
 * 约束：
 *   - apply 内不读时钟与随机数：到期判定用命令携带的 now_ms 与状态机记录。
 *   - 业务状态、二级索引与幂等记录写在同一批内，避免崩溃时响应缓存与状态分叉。
 *   - 派生索引键未启用时不写；启用后新增与修改的引用必须在同一批写索引。
 *   - 引用记录写不全时宁可漏删，不得让点查把仍被引用的块当成孤儿。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/annotation.h"
#include "common/error.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/timeutil.h"
#include "engine/chunkgctask.h"
#include "engine/annotationrec.h"
#include "engine/chunkretire.h"
#include "engine/chunkstore.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/lineage_report_ownership.h"
#include "engine/metastate.h"
#include "engine/placement.h"

namespace sp {
namespace engine {
// 创建类命令的幂等裁决。
//
// - 命令携带幂等键与响应；apply 先查幂等记录，命中直接返回缓存，不重复创建。
// - 未命中才把业务状态与幂等记录放进同一批落盘。
// - 查重与写入在状态机内串行化：同键并发请求不会各建一个对象，崩溃也不会出现响应已缓存
// 但状态未写的分叉。


std::string DistributedEngine::applyPutPackageMeta(const Json &jsCmd) {
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一幂等键的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const std::string strJson = jsCmd.value("json", "{}");
    // 同批维护 pkgidx 二级索引，项目取自包记录正文的 project_id：命令无独立
    // project_id 字段，包记录的 project_id 不可变。
    // 记录为空项目或缺 package_id 时不建索引。
    std::string strIndexProject;
    std::string strIndexPackage;
    try {
        const Json jsPackage = parseJsonStrict(strJson, "PackageStore");
        strIndexProject = jsPackage.value("project_id", "");
        strIndexPackage = jsPackage.value("package_id", "");
    } catch (const std::exception &) {
        // 形态异常：不建索引（列表路径会用回退扫到它）。
    }
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), keyPackageMeta(strPackageId), strJson));
    if (!strIndexProject.empty() && !strIndexPackage.empty()) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), keyPkgIndex(strIndexProject, strIndexPackage), std::string()));
    }
    appendIdempotencyWrite(vWrites, jsCmd, jsCmd.value("idempotency_response", ""));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("包创建落盘失败");
    }
    Json jsResponse;
    try {
        jsResponse = parseJsonStrict(jsCmd.value("idempotency_response", "{}"), "package");
    } catch (const std::exception &) {
        jsResponse = Json::object();
    }
    return applyResult(true, "ok", "", jsResponse);
}

std::string DistributedEngine::applyPutConversion(const Json &jsCmd) {
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一幂等键的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    const std::string strTaskId = stringOrEmpty(jsCmd, "task_id");
    const std::string strJson = jsCmd.value("json", "{}");
    // 同批维护 convidx 二级索引，项目取自任务记录正文的 project_id。
    // 缺 project_id 的异常记录不建索引，列表与 claim 侧用本项目的索引过滤即可。
    std::string strIndexProject;
    try {
        const Json jsTask = parseJsonStrict(strJson, "task");
        strIndexProject = jsTask.value("project_id", "");
    } catch (const std::exception &) {
        // 形态异常：不建索引。
    }
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyConversion(strTaskId), strJson));
    if (!strIndexProject.empty() && !strTaskId.empty()) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), keyConvIndex(strIndexProject, strTaskId), std::string()));
    }
    appendIdempotencyWrite(vWrites, jsCmd, jsCmd.value("idempotency_response", ""));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("转换任务落盘失败");
    }
    Json jsResponse;
    try {
        jsResponse = parseJsonStrict(jsCmd.value("idempotency_response", "{}"), "task");
    } catch (const std::exception &) {
        jsResponse = Json::object();
    }
    return applyResult(true, "ok", "", jsResponse);
}

std::string DistributedEngine::applyPutUpload(const Json &jsCmd) {
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    const std::string strUploadId = stringOrEmpty(jsCmd, "upload_id");
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strJson = jsCmd.value("json", "{}");
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        MetaState::keyUploadSession(strProjectId, strUploadId),
                                        strJson));
    // 会话若已带分片（建会话命令通常为空，重放或预置可能带），其分片也是引用来源，
    // 索引键必须同批写入，否则点查判定会误删这些仍被会话持有的块。
    // 索引未启用时写为空操作。
    appendSessionChunkRefIndexWrites(unpackUploadState(strJson), vWrites);
    appendIdempotencyWrite(vWrites, jsCmd, jsCmd.value("idempotency_response", ""));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("上传会话落盘失败");
    }
    Json jsResponse;
    try {
        jsResponse = parseJsonStrict(jsCmd.value("idempotency_response", "{}"), "upload");
    } catch (const std::exception &) {
        jsResponse = Json::object();
    }
    return applyResult(true, "ok", "", jsResponse);
}

// 条件追加分片：状态机内按分片号原子合并。
//
// - 并发分片请求各自提交本命令，状态机串行化后每个分片都基于已提交的分片列表追加，
// 不会互相覆盖。
// - 同分片号的内容冲突在此判定，不依赖 Leader 侧可能陈旧的会话快照。
std::string DistributedEngine::applyPutUploadPart(const Json &jsCmd) {
    const std::string strUploadId = stringOrEmpty(jsCmd, "upload_id");
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const int nPartNumber = jsCmd.value("part_number", -1);
    const uint64_t u64PartSize = jsCmd.value("part_size", 0ULL);
    const std::string strPartSha256 = stringOrEmpty(jsCmd, "part_sha256");
    const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
    if (!optRaw.has_value()) {
        return applyResult(false, "not_found", "上传会话不存在", Json::object());
    }
    UploadState state = unpackUploadState(*optRaw);
    if (state.m_strState != "OPEN") {
        return applyResult(false, "invalid_state", "会话不接受分片", Json::object());
    }
    for (const UploadPartRecord &part : state.m_vParts) {
        if (part.m_nNumber != nPartNumber) {
            continue;
        }
        if (part.m_u64Size == u64PartSize && part.m_strSha256 == strPartSha256) {
            // 同分片同内容：幂等成功，不重复追加。
            return applyResult(true, "ok", "",
                               Json{{"number", nPartNumber},
                                    {"size", u64PartSize},
                                    {"sha256", strPartSha256}});
        }
        return applyResult(false, "part_conflict", "该分片已记录为不同内容", Json::object());
    }
    state.m_vParts.push_back({nPartNumber, u64PartSize, strPartSha256});
    // 会话分片的反向索引与主记录在同一批内落盘。
    // 键为 chunkref/<sha>/s/<seg(project)>/<seg(upload)>/<number>，owner_id 带项目维度，
    // 跨项目同名 upload_id 不会互相命中。
    // delete_chunks 的点查据此把仍处于 OPEN 或 ASSEMBLING 的会话分片算作引用，
    // 不必再全量扫描会话。索引未启用时空写。
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), MetaState::keyUploadSession(strProjectId, strUploadId),
        packUploadState(state)));
    appendSessionChunkRefIndexWrites(state, vWrites);
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("分片进度落盘失败");
    }
    return applyResult(true, "ok", "",
                       Json{{"number", nPartNumber},
                            {"size", u64PartSize},
                            {"sha256", strPartSha256}});
}

// 生成装配块引用记录。
//
// - 值布局与 metastate 的 ChunkRef 一致：index、chunk_id、length。
// - 键为 object/<blob_id>/chunk/<index>，由调用方拼接。
std::string DistributedEngine::encodeAssemblyChunkRef(uint32_t u32Index,
                                                      const std::string &strChunkId,
                                                      uint64_t u64Length) {
    return dumpJson({{"index", u32Index}, {"chunk_id", strChunkId}, {"length", u64Length}});
}

// 前缀扫描 object/<id>/chunk/ 下的全部引用记录并逐键删除。
//
// - 只删装配块引用这一族，不触碰对象记录本身，对象记录的键不含 "/chunk/"。
void DistributedEngine::appendAssemblyChunkRefDeletes(
    const std::string &strObjectId, std::vector<MetaState::RawWrite> &vWrites,
    bool bDeleteIndex) const {
    if (strObjectId.empty()) {
        return;
    }
    // 前缀扫描 `object/<id>/chunk/` 下的全部引用记录并逐键删除。只删装配块引用这一族，
    // 不触碰对象记录本身（键不含 "/chunk/"）。
    const std::string strPrefix = keyObjectChunkPrefix(strObjectId);
    for (const MetaState::RawEntry &entry :
         m_meta->scanGenericWithKeys(MetaState::cfMeta(), strPrefix)) {
        if (entry.m_strKey.compare(0, strPrefix.size(), strPrefix) != 0) {
            continue;
        }
        vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(), entry.m_strKey));
        // bDeleteIndex 时同时删反向索引键，仅用于“无已提交对象”的过期回收场景。
        // 对象已提交时，装配索引键与 put_object 写入的索引键同族，删掉会连活跃引用一起删，
        // 点查判定随即误删活块。索引未启用时不存在这些键。
        if (bDeleteIndex && chunkRefIndexWriteEnabled()) {
            std::string strChunkId;
            uint32_t u32Index = 0;
            Json jsRef;
            try {
                jsRef = parseJsonStrict(entry.m_strValue, "ChunkRef");
            } catch (const std::exception &) {
                continue;  // 值损坏：保守保留（不删索引，宁多勿漏）
            }
            strChunkId = stringOrEmpty(jsRef, "chunk_id");
            u32Index = jsRef.value("index", uint32_t{0});
            if (!strChunkId.empty()) {
                vWrites.push_back(MetaState::rawDelete(
                    MetaState::cfChunkRefs(),
                    keyChunkRefObject(strChunkId, strObjectId, u32Index)));
            }
        }
    }
}

// 会话转 COMPLETE 或 EXPIRED 后逐分片删除反向索引键。
//
// - 键为 chunkref/<sha>/s/<seg(project)>/<seg(upload)>/<number>。
// - 以状态机内的分片列表为界，结果确定，成本为 O(分片数)。
// - 派生写规则未启用时空操作。
void DistributedEngine::appendSessionChunkRefIndexDeletes(
    const UploadState &state, std::vector<MetaState::RawWrite> &vWrites) const {
    // 会话转 COMPLETE/EXPIRED 后其分片不再被会话保护，逐分片删反向索引键
    // chunkref/<sha>/s/<seg(project)>/<seg(upload)>/<number>。以状态机内的分片列表为界
    // （确定性），成本 O(分片数)。派生写规则未启用时空操作（v1/v2 标记门控）。
    if (!chunkRefIndexWriteEnabled()) {
        return;
    }
    for (const UploadPartRecord &part : state.m_vParts) {
        if (part.m_strSha256.empty()) {
            continue;
        }
        vWrites.push_back(MetaState::rawDelete(
            MetaState::cfChunkRefs(),
            keyChunkRefSession(part.m_strSha256, state.m_strProjectId, state.m_strUploadId,
                               static_cast<uint32_t>(part.m_nNumber))));
    }
}

// 为仍处于 OPEN 或 ASSEMBLING 的会话逐分片写反向索引键，与主记录同批落盘。
//
// - 索引未启用时不写。
// - put_upload、put_upload_part 与 merge_upload_session 三条写会话的路径都必须调用，
// 否则点查判定看不到这些引用，delete_chunks 会误删仍被会话持有的分片块。
void DistributedEngine::appendSessionChunkRefIndexWrites(
    const UploadState &state, std::vector<MetaState::RawWrite> &vWrites) const {
    // 会话仍处于 OPEN 或 ASSEMBLING 时其分片是引用来源，逐分片写反向索引键，
    // 与主记录同批落盘。
    // - 索引未启用时不写。
    // - put_upload、put_upload_part 与 merge_upload_session 三条路径都必须调用，
    // 否则点查判定看不到这些引用，delete_chunks 会误删仍被会话持有的分片块。
    if (!chunkRefIndexWriteEnabled()) {
        return;
    }
    if (state.m_strState != "OPEN" && state.m_strState != "ASSEMBLING") {
        return;
    }
    for (const UploadPartRecord &part : state.m_vParts) {
        if (part.m_strSha256.empty()) {
            continue;
        }
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfChunkRefs(),
            keyChunkRefSession(part.m_strSha256, state.m_strProjectId, state.m_strUploadId,
                               static_cast<uint32_t>(part.m_nNumber)),
            dumpJson({{"owner_kind", kChunkRefOwnerSession},
                      {"project_id", state.m_strProjectId},
                      {"upload_id", state.m_strUploadId},
                      {"index", part.m_nNumber}})));
    }
}

// 对象记录被 purge_object 清除时生成其全部反向索引键的删除写入，与记录删除同批。
//
// - 派生写规则未启用时返回空表。
std::vector<MetaState::RawWrite> DistributedEngine::objectChunkRefIndexDeletes(
    const ObjectRecord &record) const {
    // 对象记录被清除（purge_object）时删它的全部反向索引键（与记录删除同批）。
    // 派生写规则未启用时无键可删（v1/v2 任一启用即可能已有索引键）。
    std::vector<MetaState::RawWrite> vWrites;
    if (!chunkRefIndexWriteEnabled()) {
        return vWrites;
    }
    for (const ChunkRef &ref : record.m_vChunks) {
        if (ref.m_strChunkId.empty()) {
            continue;
        }
        vWrites.push_back(MetaState::rawDelete(
            MetaState::cfChunkRefs(),
            keyChunkRefObject(ref.m_strChunkId, record.m_strObjectId, ref.m_u32Index)));
    }
    return vWrites;
}

bool DistributedEngine::chunkRefIndexEnabled() const {
    return m_meta != nullptr && m_meta->chunkRefIndexEnabled();
}

bool DistributedEngine::chunkRefIndexWriteEnabled() const {
    // 派生写规则：v1 或 v2 标记任一启用即维护索引键。
    // v2 的启用命令就是“启用之后完整覆盖”的复制边界：边界之后新增与修改的引用必须在
    // 同一批写索引，否则完成证明覆盖不到它们；旧引用由分页回填补齐。
    return m_meta != nullptr && m_meta->chunkRefIndexWriteEnabled();
}

// ---- 可恢复且有期限的上传装配 ----

namespace {
// 把 RFC3339 文本转成 epoch 毫秒，纯函数，不读时钟。
//
// - apply 用它与命令携带的 now_ms 比较，因此“到期”是同一条日志的纯函数，
// 不受各节点时钟影响。
// - 无法解析返回 nullopt：调用方必须拒绝臆造时间，把未知到期时间当作未到期等于无限续期。
std::optional<int64_t> rfc3339ToEpochMs(const std::string &strText) {
    if (strText.empty()) {
        return std::nullopt;
    }
    const auto optTime = parseRfc3339(strText);
    if (!optTime.has_value()) {
        return std::nullopt;
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(optTime->time_since_epoch())
        .count();
}

// 饱和加法：租约与期限计算不得溢出成负数，负值会被读成已过期或永不到期。
int64_t saturatingAddMs(int64_t i64Base, int64_t i64Delta) {
    if (i64Delta <= 0) {
        return i64Base;
    }
    if (i64Base > std::numeric_limits<int64_t>::max() - i64Delta) {
        return std::numeric_limits<int64_t>::max();
    }
    return i64Base + i64Delta;
}
}  // namespace

bool DistributedEngine::resumableUploadAssemblyEnabled() {
    return m_meta != nullptr && m_meta->resumableUploadAssemblyEnabled();
}

// 提交启用或停用可续传装配的标记。
//
// - 成功条件是提交成功且 apply 返回的 enabled 等于请求值。
// - 引擎或 Raft 未就绪、提交失败、结果不可解析都返回 false。
bool DistributedEngine::enableResumableUploadAssembly(bool bEnabled) {
    if (m_meta == nullptr || m_raft == nullptr) {
        return false;
    }
    const auto optResult = commit(cmd::encodeEnableResumableUploadAssembly(bEnabled));
    if (!optResult.has_value()) {
        return false;
    }
    Json js;
    try {
        js = parseJsonStrict(*optResult, "enable_resumable_upload_assembly");
    } catch (const std::exception &) {
        return false;
    }
    return commitSucceeded(optResult) &&
           js.value("response", Json::object()).value("enabled", false) == bEnabled;
}

// 装配启用命令的 apply，只写功能标记。
//
// - 启用命令本身是 cv=3 op：提交侧门控保证全体成员明确支持 cv=3 才可能提交成功，
// 因此本 apply 成功即构成一致的复制边界。
// - 不改任何会话或对象记录：边界之前的日志按旧语义重放。
std::string DistributedEngine::applyEnableResumableUploadAssembly(const Json &jsCmd) {
    const bool bEnabled = jsCmd.value("enabled", false);
    if (!m_meta->setResumableUploadAssemblyFlag(bEnabled)) {
        return applyStorageFailureResult("resumable_upload_assembly 功能标记落盘失败");
    }
    return applyResult(true, "ok", "", Json{{"enabled", bEnabled}});
}

// 装配拒绝码到 HTTP 的唯一映射表。
//
// - Leader 侧（提交结果）与 apply 侧（同一批码）共用它，避免 apply 拒绝与 HTTP 语义
// 漂移成两套说法。
// - 未知码一律 503 database_unavailable。
EngineResult DistributedEngine::assemblyRejectionResult(const std::string &strCode,
                                                       const std::string &strMessage) const {
    const std::string strText = strMessage.empty() ? "装配请求被拒绝" : strMessage;
    const auto make = [&strText](int nStatus, const std::string &strErrCode) {
        return EngineResult{nStatus, Json{{"error", {{"code", strErrCode}, {"message", strText}}}}};
    };
    if (strCode == "session_not_found" || strCode == "not_found") {
        return make(404, "not_found");
    }
    if (strCode == "upload_expired") {
        return make(410, "upload_expired");
    }
    if (strCode == "assembly_in_progress") {
        return make(409, "assembly_in_progress");
    }
    if (strCode == "assembly_epoch_mismatch" || strCode == "assembly_lease_expired" ||
        strCode == "assembly_not_assembling" || strCode == "session_wrong_state" ||
        strCode == "assembly_object_mismatch" || strCode == "assembly_incomplete" ||
        strCode == "assembly_protocol_required" || strCode == "assembly_epoch_required" ||
        strCode == "assembly_migration_required" || strCode == "assembly_time_unknown" ||
        strCode == "upload_expiry_unknown") {
        return make(409, strCode);
    }
    if (strCode == "invalid_request") {
        return make(400, "invalid_request");
    }
    if (strCode == "assembly_epoch_exhausted" || strCode == "assembly_protocol_disabled" ||
        strCode == "cluster_version_too_old" || strCode == "node_not_member") {
        return make(503, strCode);
    }
    return make(503, "database_unavailable");
}

// 装配写入（块登记与对象提交）的公共复核。
//
// - 全部判据只读命令与状态机，不读时钟。
// - 返回空串表示通过；否则返回拒绝码并把原因写进 strMessage。
// - 判据顺序：会话存在、处于 ASSEMBLING、命令带 now_ms、epoch 一致、总期限可证明且未过、
// 租约有效。
std::string DistributedEngine::checkAssemblyWrite(const UploadState &state, uint64_t u64Epoch,
                                                 int64_t i64NowMs,
                                                 std::string &strMessage) const {
    if (state.m_strUploadId.empty()) {
        strMessage = "上传会话不存在";
        return "session_not_found";
    }
    if (state.m_strState != "ASSEMBLING") {
        strMessage = "会话不处于 ASSEMBLING，拒绝装配写入";
        return "assembly_not_assembling";
    }
    if (i64NowMs < 0) {
        strMessage = "装配写入缺少命令时间（now_ms）";
        return "invalid_request";
    }
    if (state.m_u64AssemblyEpoch != u64Epoch) {
        strMessage = "装配代次已变更（旧装配者的迟到写入被拒绝）";
        return "assembly_epoch_mismatch";
    }
    if (state.m_i64AssemblyDeadlineMs <= 0) {
        strMessage = "会话缺少可证明的装配总期限，需显式迁移补齐";
        return "assembly_migration_required";
    }
    if (i64NowMs >= state.m_i64AssemblyDeadlineMs) {
        strMessage = "超过总装配期限";
        return "upload_expired";
    }
    if (state.m_i64AssemblyLeaseExpiresMs <= 0 || i64NowMs >= state.m_i64AssemblyLeaseExpiresMs) {
        strMessage = "装配租约已失效，当前代次的写入被拒绝";
        return "assembly_lease_expired";
    }
    return std::string();
}

// 解析装配写入命令对应的会话并复核。
//
// - 引擎未就绪或可续传装配未启用时返回 assembly_protocol_disabled：
// 带代次的装配命令只在复制边界之后生效。
// - 缺少 project_id 或 upload_id 返回 invalid_request，会话不存在返回 session_not_found。
// - 其余判据见 checkAssemblyWrite。
std::string DistributedEngine::resolveAssemblyWrite(const Json &jsCmd, UploadState &stateOut,
                                                   std::string &strMessage) const {
    if (m_meta == nullptr) {
        strMessage = "引擎未就绪";
        return "assembly_protocol_disabled";
    }
    if (!m_meta->resumableUploadAssemblyEnabled()) {
        strMessage = "resumable_upload_assembly 未启用：带代次的装配命令只在复制边界之后生效";
        return "assembly_protocol_disabled";
    }
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strUploadId = stringOrEmpty(jsCmd, "upload_id");
    if (strProjectId.empty() || strUploadId.empty()) {
        strMessage = "装配命令缺少 project_id / upload_id";
        return "invalid_request";
    }
    const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
    if (!optRaw.has_value()) {
        strMessage = "上传会话不存在";
        return "session_not_found";
    }
    stateOut = unpackUploadState(*optRaw);
    return checkAssemblyWrite(stateOut, jsCmd.value("assembly_epoch", uint64_t{0}),
                              jsCmd.value("now_ms", int64_t{-1}), strMessage);
}

// 逐块比对装配块引用记录与对象记录。
//
// - 引用记录键为 object/<blob>/chunk/<index>，装配期每次块提交都与块记录同批写入，
// 因此它是这个对象确实由当前装配逐块生成的证据。
// - 数量或任一块的 chunk_id、length 不一致都返回 false 并写 strWhy。
// - 引用记录不可解析时同样返回 false：无法证明就不能提交。
bool DistributedEngine::assemblyChunkRefsMatch(const ObjectRecord &record,
                                               std::string &strWhy) const {
    const std::string strPrefix = keyObjectChunkPrefix(record.m_strObjectId);
    std::map<uint32_t, std::pair<std::string, uint64_t>> mapRegistered;
    for (const MetaState::RawEntry &entry :
         m_meta->scanGenericWithKeys(MetaState::cfMeta(), strPrefix)) {
        Json jsRef;
        try {
            jsRef = parseJsonStrict(entry.m_strValue, "ChunkRef");
        } catch (const std::exception &) {
            strWhy = "装配块引用记录不可解析";
            return false;
        }
        mapRegistered[jsRef.value("index", uint32_t{0})] = {stringOrEmpty(jsRef, "chunk_id"),
                                                           jsRef.value("length", 0ULL)};
    }
    if (mapRegistered.size() != record.m_vChunks.size()) {
        strWhy = "装配块引用数量与对象记录不一致";
        return false;
    }
    for (const ChunkRef &ref : record.m_vChunks) {
        const auto iterRef = mapRegistered.find(ref.m_u32Index);
        if (iterRef == mapRegistered.end() || iterRef->second.first != ref.m_strChunkId ||
            iterRef->second.second != ref.m_u64Length) {
            strWhy = "装配块引用与对象记录的块内容不一致";
            return false;
        }
    }
    return true;
}

// 该对象是否还有装配块引用记录。
//
// - 引擎为空或对象 id 为空时返回 false。
bool DistributedEngine::hasAssemblyChunkRefs(const std::string &strObjectId) {
    if (m_meta == nullptr || strObjectId.empty()) {
        return false;
    }
    return m_meta->hasKeyWithPrefix(MetaState::cfMeta(), keyObjectChunkPrefix(strObjectId));
}

// 判断会话对应的对象是否已提交且与会话一致。
//
// - 这是“只补完成”的判据：同项目、大小、摘要与块引用全部一致。
// - 总期限判断必须先看它，否则一次完成状态丢失的上传会被过期规则吞掉。
// - 不一致时返回 false 并把原因写进 strWhy。
bool DistributedEngine::uploadObjectMatches(const UploadState &state, std::string &strWhy) const {
    if (m_meta == nullptr) {
        strWhy = "引擎未就绪";
        return false;
    }
    const auto optObject = m_meta->getObject(state.m_strBlobId);
    if (!optObject.has_value()) {
        strWhy = "对象记录不存在";
        return false;
    }
    if (optObject->m_eState != ObjectState::kCommitted) {
        strWhy = "对象尚未提交";
        return false;
    }
    if (optObject->m_strTenant != state.m_strProjectId) {
        strWhy = "对象归属项目与会话不一致";
        return false;
    }
    if (optObject->m_u64Size != state.m_u64Size) {
        strWhy = "对象大小与会话不一致";
        return false;
    }
    if (optObject->m_strSha256 != state.m_strSha256) {
        strWhy = "对象摘要与会话不一致";
        return false;
    }
    return assemblyChunkRefsMatch(*optObject, strWhy);
}

// 生成把会话置为过期终态的同批写入。
//
// - 过期是终态：会话记录、装配临时引用与分片反向索引在同一批内落盘。
// - 索引键只在“该 Blob 没有已提交对象”时删除：已提交对象的索引键是活跃引用，
// 删掉会让点查判定把它当孤儿回收。
// - 清掉租约与装配者标识：过期后不再有活跃装配者。保留 epoch 供诊断与审计。
void DistributedEngine::appendUploadExpiredWrites(UploadState state, const std::string &strReason,
                                                  std::vector<MetaState::RawWrite> &vWrites) {
    state.m_strState = "EXPIRED";
    state.m_strExpireReason = strReason;
    state.m_i64AssemblyLeaseExpiresMs = 0;
    state.m_strAssemblyOwner.clear();
    const auto optObject = m_meta->getObject(state.m_strBlobId);
    const bool bHasCommittedObject =
        optObject.has_value() && optObject->m_eState == ObjectState::kCommitted;
    appendAssemblyChunkRefDeletes(state.m_strBlobId, vWrites, /*bDeleteIndex=*/!bHasCommittedObject);
    appendSessionChunkRefIndexDeletes(state, vWrites);
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), MetaState::keyUploadSession(state.m_strProjectId, state.m_strUploadId),
        packUploadState(state)));
}

// 以 force 语义把会话置为过期终态。
//
// - 用于不可恢复的校验失败：首次返回 422 checksum_mismatch，随后会话被强制结束，
// 后续请求得到 410，禁止无限重复重算。
// - force 分支只在复制边界之后生效。
// - 提交失败或 apply 返回 ok=false 时返回 false。
bool DistributedEngine::forceExpireUpload(const std::string &strProjectId,
                                          const std::string &strUploadId,
                                          const std::string &strReason) {
    const auto optResult = commit(cmd::encodeExpireUpload(
        strUploadId, strProjectId, nowRfc3339(), epochMsNow(), assemblyTtlMs(),
        /*bForce=*/true, strReason));
    if (!optResult.has_value()) {
        return false;
    }
    return commitSucceeded(optResult);
}

// 装配领取的 apply。
//
// 分支顺序：
// - OPEN 未到期：进入 ASSEMBLING，写 epoch 与租约；OPEN 已到期：置 EXPIRED。
// - ASSEMBLING 且对象已完整提交：只补完成。
// - ASSEMBLING 租约有效：返回 assembly_in_progress，不重复 claim。
// - 租约失效：以 expected_epoch CAS 接管并递增 epoch。
// - 超过总期限且对象未提交：置 EXPIRED；COMPLETE 幂等，EXPIRED 拒绝。
// 所有时间来自命令，apply 不读时钟与配置。
std::string DistributedEngine::applyClaimUploadAssembly(const Json &jsCmd) {
    if (!m_meta->resumableUploadAssemblyEnabled()) {
        return applyResult(false, "assembly_protocol_disabled",
                           "resumable_upload_assembly 未启用", Json::object());
    }
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strUploadId = stringOrEmpty(jsCmd, "upload_id");
    const uint64_t u64ExpectedEpoch = jsCmd.value("expected_epoch", uint64_t{0});
    const std::string strOwner = stringOrEmpty(jsCmd, "owner");
    const int64_t i64NowMs = jsCmd.value("now_ms", int64_t{-1});
    const int64_t i64LeaseMs = jsCmd.value("lease_duration_ms", int64_t{0});
    const int64_t i64TtlMs = jsCmd.value("assembly_ttl_ms", int64_t{0});
    if (i64NowMs < 0 || i64LeaseMs <= 0 || i64TtlMs <= 0) {
        return applyResult(false, "invalid_request",
                           "claim 缺少命令时间 / 租约时长 / 总装配期限", Json::object());
    }
    const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
    if (!optRaw.has_value()) {
        return applyResult(false, "session_not_found", "上传会话不存在", Json::object());
    }
    UploadState state = unpackUploadState(*optRaw);
    // COMPLETE 幂等返回同一 blob_id、size 与 sha256，不因原 OPEN 的 expires_at 已过而变 410。
    if (state.m_strState == "COMPLETE") {
        return applyResult(true, "complete", "",
                           Json{{"blob_id", state.m_strBlobId},
                                {"size", state.m_u64Size},
                                {"sha256", state.m_strSha256},
                                {"state", "COMPLETE"},
                                {"epoch", state.m_u64AssemblyEpoch}});
    }
    if (state.m_strState == "EXPIRED") {
        return applyResult(false, "upload_expired", "上传会话已过期", Json::object());
    }
    if (state.m_strState == "OPEN") {
        const auto optExpiresMs = rfc3339ToEpochMs(state.m_strExpiresAt);
        if (!optExpiresMs.has_value()) {
            // 拒绝臆造：缺少或无法解析的到期时间不得当作未到期，那等于无限续期。
            return applyResult(false, "upload_expiry_unknown",
                               "会话缺少可解析的 expires_at，需显式迁移补齐",
                               Json{{"state", state.m_strState},
                                    {"expires_at", state.m_strExpiresAt}});
        }
        if (*optExpiresMs <= i64NowMs) {
            // OPEN 已到期：在本 apply 内置 EXPIRED，不等维护循环，此后拒绝装配。
            std::vector<MetaState::RawWrite> vWrites;
            appendUploadExpiredWrites(state, "open_expired", vWrites);
            if (!m_meta->applyBatch(vWrites)) {
                return applyStorageFailureResult("会话过期落盘失败");
            }
            Metrics::instance().increment("sp_uploads_expired_total");
            return applyResult(false, "upload_expired", "上传会话已过期", Json::object());
        }
        if (u64ExpectedEpoch != 0) {
            return applyResult(false, "assembly_epoch_mismatch",
                               "OPEN 会话的装配代次恒为 0", Json::object());
        }
        // 分片完整性以状态机内记录为准复核（Leader 侧预检可能已陈旧）。
        const int nParts =
            state.m_u64Size == 0 || state.m_u64PartSize == 0
                ? 0
                : static_cast<int>((state.m_u64Size + state.m_u64PartSize - 1) /
                                   state.m_u64PartSize);
        if (static_cast<int>(state.m_vParts.size()) != nParts) {
            return applyResult(false, "assembly_incomplete", "分片不完整，拒绝开始装配",
                               Json::object());
        }
        state.m_strState = "ASSEMBLING";
        state.m_u64AssemblyEpoch = 1;
        state.m_i64AssemblingStartedMs = i64NowMs;
        state.m_strAssemblerNodeId = strOwner;
        state.m_strAssemblyOwner = strOwner;
        state.m_i64AssemblyDeadlineMs = saturatingAddMs(i64NowMs, i64TtlMs);
        state.m_i64AssemblyLeaseExpiresMs =
            std::min(saturatingAddMs(i64NowMs, i64LeaseMs), state.m_i64AssemblyDeadlineMs);
        std::vector<MetaState::RawWrite> vWrites;
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), MetaState::keyUploadSession(strProjectId, strUploadId),
            packUploadState(state)));
        appendSessionChunkRefIndexWrites(state, vWrites);
        if (!m_meta->applyBatch(vWrites)) {
            return applyStorageFailureResult("装配领取落盘失败");
        }
        return applyResult(true, "ok", "",
                           Json{{"epoch", state.m_u64AssemblyEpoch},
                                {"lease_expires_ms", state.m_i64AssemblyLeaseExpiresMs},
                                {"deadline_ms", state.m_i64AssemblyDeadlineMs},
                                {"state", "ASSEMBLING"},
                                {"takeover", false}});
    }
    // ---- ASSEMBLING 且对象未完整提交，否则上面的只补完成分支已处理 ----
    std::string strWhy;
    if (uploadObjectMatches(state, strWhy)) {
        // 总期限判断先看已提交且匹配的对象：存在则只补完成，不把完成状态丢失的上传按期限
        // 过期。调用方随后提交 complete_upload_v3。
        return applyResult(true, "complete_ready", "",
                           Json{{"blob_id", state.m_strBlobId},
                                {"size", state.m_u64Size},
                                {"sha256", state.m_strSha256},
                                {"state", "ASSEMBLING"},
                                {"epoch", state.m_u64AssemblyEpoch}});
    }
    // 总期限：优先用会话记录的绝对期限；旧会话只有起点时用起点加命令携带的总期限推算，
    // 这是可证明的派生值，不是臆造。两者都缺则拒绝并报诊断，要求显式迁移。
    int64_t i64Deadline = state.m_i64AssemblyDeadlineMs;
    if (i64Deadline <= 0 && state.m_i64AssemblingStartedMs > 0) {
        i64Deadline = saturatingAddMs(state.m_i64AssemblingStartedMs, i64TtlMs);
    }
    if (i64Deadline <= 0) {
        return applyResult(false, "assembly_migration_required",
                           "会话缺少可证明的装配起点/总期限，需显式迁移补齐",
                           Json{{"state", state.m_strState},
                                {"assembling_started_ms", state.m_i64AssemblingStartedMs},
                                {"assembly_deadline_ms", state.m_i64AssemblyDeadlineMs},
                                {"assembly_epoch", state.m_u64AssemblyEpoch}});
    }
    if (i64NowMs >= i64Deadline) {
        std::vector<MetaState::RawWrite> vWrites;
        appendUploadExpiredWrites(state, "assembly_deadline_exceeded", vWrites);
        if (!m_meta->applyBatch(vWrites)) {
            return applyStorageFailureResult("会话过期落盘失败");
        }
        Metrics::instance().increment("sp_uploads_expired_total");
        return applyResult(false, "upload_expired", "超过总装配期限且对象未提交",
                           Json::object());
    }
    if (u64ExpectedEpoch != state.m_u64AssemblyEpoch) {
        return applyResult(false, "assembly_epoch_mismatch",
                           "装配代次与预期不符（以状态机当前代次为准）",
                           Json{{"epoch", state.m_u64AssemblyEpoch}});
    }
    if (state.m_i64AssemblyLeaseExpiresMs > i64NowMs) {
        // 租约仍有效：返回 assembly_in_progress，不重复 claim。
        return applyResult(false, "assembly_in_progress", "装配进行中（租约有效）",
                           Json{{"epoch", state.m_u64AssemblyEpoch},
                                {"lease_expires_ms", state.m_i64AssemblyLeaseExpiresMs}});
    }
    // 接管：递增 epoch，不回退也不复用。旧会话 epoch 缺省为 0，首次合法接管分配 1。
    if (state.m_u64AssemblyEpoch == std::numeric_limits<uint64_t>::max()) {
        return applyResult(false, "assembly_epoch_exhausted",
                           "装配代次已耗尽，拒绝复用", Json::object());
    }
    ++state.m_u64AssemblyEpoch;
    state.m_i64AssemblyDeadlineMs = i64Deadline;
    state.m_strAssemblyOwner = strOwner;
    state.m_strAssemblerNodeId = strOwner;
    state.m_i64AssemblyLeaseExpiresMs =
        std::min(saturatingAddMs(i64NowMs, i64LeaseMs), i64Deadline);
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), MetaState::keyUploadSession(strProjectId, strUploadId),
        packUploadState(state)));
    appendSessionChunkRefIndexWrites(state, vWrites);
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("装配接管落盘失败");
    }
    Metrics::instance().increment("sp_upload_assembly_takeovers_total");
    return applyResult(true, "ok", "",
                       Json{{"epoch", state.m_u64AssemblyEpoch},
                            {"lease_expires_ms", state.m_i64AssemblyLeaseExpiresMs},
                            {"deadline_ms", state.m_i64AssemblyDeadlineMs},
                            {"state", "ASSEMBLING"},
                            {"takeover", true}});
}

// 装配续期的 apply。
//
// - 只延长当前 epoch 的租约：不重置首次装配起点，也不延长总期限。
// - 已过期的租约一律拒绝：旧装配者失去所有权后只能重新 claim，epoch 随之递增。
// - COMPLETE 之后的续期是幂等成功，装配者可能只是没收到上一次响应。
std::string DistributedEngine::applyRenewUploadAssembly(const Json &jsCmd) {
    if (!m_meta->resumableUploadAssemblyEnabled()) {
        return applyResult(false, "assembly_protocol_disabled",
                           "resumable_upload_assembly 未启用", Json::object());
    }
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strUploadId = stringOrEmpty(jsCmd, "upload_id");
    const uint64_t u64ExpectedEpoch = jsCmd.value("expected_epoch", uint64_t{0});
    const std::string strOwner = stringOrEmpty(jsCmd, "owner");
    const int64_t i64NowMs = jsCmd.value("now_ms", int64_t{-1});
    const int64_t i64LeaseMs = jsCmd.value("lease_duration_ms", int64_t{0});
    if (i64NowMs < 0 || i64LeaseMs <= 0) {
        return applyResult(false, "invalid_request", "续期缺少命令时间 / 租约时长",
                           Json::object());
    }
    const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
    if (!optRaw.has_value()) {
        return applyResult(false, "session_not_found", "上传会话不存在", Json::object());
    }
    UploadState state = unpackUploadState(*optRaw);
    if (state.m_strState == "COMPLETE") {
        // 完成后再来的续期是幂等成功，装配者可能只是没收到上一次的响应。
        return applyResult(true, "complete", "",
                           Json{{"blob_id", state.m_strBlobId},
                                {"size", state.m_u64Size},
                                {"sha256", state.m_strSha256},
                                {"state", "COMPLETE"},
                                {"epoch", state.m_u64AssemblyEpoch}});
    }
    if (state.m_strState == "EXPIRED") {
        return applyResult(false, "upload_expired", "上传会话已过期", Json::object());
    }
    if (state.m_strState != "ASSEMBLING") {
        return applyResult(false, "assembly_not_assembling", "会话不处于 ASSEMBLING",
                           Json::object());
    }
    if (state.m_u64AssemblyEpoch != u64ExpectedEpoch) {
        return applyResult(false, "assembly_epoch_mismatch",
                           "装配代次已变更，旧装配者不得续期",
                           Json{{"epoch", state.m_u64AssemblyEpoch}});
    }
    int64_t i64Deadline = state.m_i64AssemblyDeadlineMs;
    if (i64Deadline <= 0) {
        return applyResult(false, "assembly_migration_required",
                           "会话缺少可证明的装配总期限，需显式迁移补齐", Json::object());
    }
    if (i64NowMs >= i64Deadline) {
        std::vector<MetaState::RawWrite> vWrites;
        appendUploadExpiredWrites(state, "assembly_deadline_exceeded", vWrites);
        if (!m_meta->applyBatch(vWrites)) {
            return applyStorageFailureResult("会话过期落盘失败");
        }
        Metrics::instance().increment("sp_uploads_expired_total");
        return applyResult(false, "upload_expired", "超过总装配期限且对象未提交",
                           Json::object());
    }
    if (state.m_i64AssemblyLeaseExpiresMs <= 0 || i64NowMs >= state.m_i64AssemblyLeaseExpiresMs) {
        return applyResult(false, "assembly_lease_expired",
                           "租约已失效，拒绝续期（需重新 claim）", Json::object());
    }
    state.m_i64AssemblyLeaseExpiresMs =
        std::min(saturatingAddMs(i64NowMs, i64LeaseMs), i64Deadline);
    if (!strOwner.empty()) {
        state.m_strAssemblyOwner = strOwner;
    }
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), MetaState::keyUploadSession(strProjectId, strUploadId),
        packUploadState(state)));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("装配续期落盘失败");
    }
    return applyResult(true, "ok", "",
                       Json{{"epoch", state.m_u64AssemblyEpoch},
                            {"lease_expires_ms", state.m_i64AssemblyLeaseExpiresMs},
                            {"deadline_ms", state.m_i64AssemblyDeadlineMs}});
}

// 带代次的完成提交的 apply。
//
// - 要求会话仍为 ASSEMBLING 且 epoch 匹配。
// - 对象已完整提交（同项目、大小、摘要、块引用）才原子推进 COMPLETE。
// - COMPLETE 的幂等响应不因原 OPEN 的 expires_at 已过而变 410；EXPIRED 不允许回到 COMPLETE。
std::string DistributedEngine::applyCompleteUploadV3(const Json &jsCmd) {
    if (!m_meta->resumableUploadAssemblyEnabled()) {
        return applyResult(false, "assembly_protocol_disabled",
                           "resumable_upload_assembly 未启用", Json::object());
    }
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strUploadId = stringOrEmpty(jsCmd, "upload_id");
    const uint64_t u64ExpectedEpoch = jsCmd.value("expected_epoch", uint64_t{0});
    const int64_t i64NowMs = jsCmd.value("now_ms", int64_t{-1});
    const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
    if (!optRaw.has_value()) {
        return applyResult(false, "session_not_found", "上传会话不存在", Json::object());
    }
    UploadState state = unpackUploadState(*optRaw);
    if (state.m_strState == "COMPLETE") {
        // 幂等：返回同样的 blob_id、size 与 sha256。
        return applyResult(true, "ok", "",
                           Json{{"blob_id", state.m_strBlobId},
                                {"size", state.m_u64Size},
                                {"sha256", state.m_strSha256},
                                {"state", "COMPLETE"},
                                {"epoch", state.m_u64AssemblyEpoch}});
    }
    if (state.m_strState == "EXPIRED") {
        return applyResult(false, "upload_expired", "上传会话已过期", Json::object());
    }
    if (state.m_strState != "ASSEMBLING") {
        return applyResult(false, "session_wrong_state", "会话状态不是 ASSEMBLING",
                           Json::object());
    }
    if (state.m_u64AssemblyEpoch != u64ExpectedEpoch) {
        return applyResult(false, "assembly_epoch_mismatch",
                           "装配代次已变更，旧装配者不得完成",
                           Json{{"epoch", state.m_u64AssemblyEpoch}});
    }
    std::string strWhy;
    if (!uploadObjectMatches(state, strWhy)) {
        // 对象尚未完整提交：先复核总期限与租约，再报告对象不匹配。
        // 否则旧代次可能在期限之后把状态推进到 COMPLETE。
        if (i64NowMs < 0) {
            return applyResult(false, "invalid_request", "完成提交缺少命令时间",
                               Json::object());
        }
        if (state.m_i64AssemblyDeadlineMs <= 0) {
            return applyResult(false, "assembly_migration_required",
                               "会话缺少可证明的装配总期限，需显式迁移补齐", Json::object());
        }
        if (i64NowMs >= state.m_i64AssemblyDeadlineMs) {
            std::vector<MetaState::RawWrite> vWrites;
            appendUploadExpiredWrites(state, "assembly_deadline_exceeded", vWrites);
            if (!m_meta->applyBatch(vWrites)) {
                return applyStorageFailureResult("会话过期落盘失败");
            }
            Metrics::instance().increment("sp_uploads_expired_total");
            return applyResult(false, "upload_expired", "超过总装配期限且对象未提交",
                               Json::object());
        }
        if (state.m_i64AssemblyLeaseExpiresMs <= 0 ||
            i64NowMs >= state.m_i64AssemblyLeaseExpiresMs) {
            return applyResult(false, "assembly_lease_expired",
                               "租约已失效，拒绝完成提交", Json::object());
        }
        return applyResult(false, "assembly_object_mismatch",
                           "装配对象未完整提交: " + strWhy, Json::object());
    }
    state.m_strState = "COMPLETE";
    if (i64NowMs >= 0) {
        state.m_strCompletedAt =
            formatRfc3339(TimePoint(std::chrono::milliseconds(i64NowMs)));
    }
    state.m_strExpireReason.clear();
    // 完成即无活跃装配者：清租约与装配者标识，保留 epoch（诊断与审计）。
    state.m_i64AssemblyLeaseExpiresMs = 0;
    state.m_strAssemblyOwner.clear();
    std::vector<MetaState::RawWrite> vWrites;
    // 完成时不动对象侧反向索引：对象记录已提交且内嵌同样的块引用，那些索引键正是这些块的
    // 活跃引用，删掉会让点查判定把它们当孤儿回收。
    appendAssemblyChunkRefDeletes(state.m_strBlobId, vWrites, /*bDeleteIndex=*/false);
    appendSessionChunkRefIndexDeletes(state, vWrites);
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), MetaState::keyUploadSession(strProjectId, strUploadId),
        packUploadState(state)));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("完成状态落盘失败");
    }
    Metrics::instance().increment("sp_upload_assembly_completed_total");
    return applyResult(true, "ok", "",
                       Json{{"blob_id", state.m_strBlobId},
                            {"size", state.m_u64Size},
                            {"sha256", state.m_strSha256},
                            {"state", "COMPLETE"},
                            {"epoch", state.m_u64AssemblyEpoch}});
}

// 显式迁移的 apply，只补可证明的时间字段。
//
// - 自动路径（claim、续期、完成）遇到缺失或无法解析的时间一律拒绝并报诊断。
// - 这里要求调用方显式给出起点或到期时间，把未知变成有据可查的决定，不由 apply 编造。
// - 只写会话的时间字段，不清输入分片，也不动对象与装配块引用。
// - 已处于 COMPLETE 或 EXPIRED 的会话拒绝迁移。
std::string DistributedEngine::applyMigrateUploadAssembly(const Json &jsCmd) {
    if (!m_meta->resumableUploadAssemblyEnabled()) {
        return applyResult(false, "assembly_protocol_disabled",
                           "resumable_upload_assembly 未启用", Json::object());
    }
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strUploadId = stringOrEmpty(jsCmd, "upload_id");
    const int64_t i64NowMs = jsCmd.value("now_ms", int64_t{-1});
    const int64_t i64TtlMs = jsCmd.value("assembly_ttl_ms", int64_t{0});
    if (i64NowMs < 0 || i64TtlMs <= 0) {
        return applyResult(false, "invalid_request", "迁移缺少命令时间 / 总装配期限",
                           Json::object());
    }
    const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
    if (!optRaw.has_value()) {
        return applyResult(false, "session_not_found", "上传会话不存在", Json::object());
    }
    UploadState state = unpackUploadState(*optRaw);
    if (state.m_strState == "COMPLETE" || state.m_strState == "EXPIRED") {
        return applyResult(false, "invalid_state", "会话已处于终态，无需迁移",
                           Json{{"state", state.m_strState}});
    }
    Json jsFilled = Json::array();
    if (state.m_strState == "ASSEMBLING") {
        const int64_t i64ExplicitStart = jsCmd.value("assembling_started_ms", int64_t{-1});
        int64_t i64Start = state.m_i64AssemblingStartedMs;
        if (i64Start <= 0) {
            i64Start = i64ExplicitStart;
        }
        if (i64Start <= 0) {
            // 拒绝臆造：装配起点未知且命令没有显式给出时报诊断，不写任何时间。
            return applyResult(false, "assembly_time_unknown",
                               "装配起点未知，迁移命令必须显式给出 assembling_started_ms",
                               Json{{"state", state.m_strState},
                                    {"assembling_started_ms", state.m_i64AssemblingStartedMs},
                                    {"assembly_deadline_ms", state.m_i64AssemblyDeadlineMs},
                                    {"assembly_epoch", state.m_u64AssemblyEpoch}});
        }
        if (i64Start > i64NowMs) {
            return applyResult(false, "invalid_request",
                               "装配起点晚于命令时间，不是可证明的历史值", Json::object());
        }
        if (state.m_i64AssemblingStartedMs != i64Start) {
            state.m_i64AssemblingStartedMs = i64Start;
            jsFilled.push_back("assembling_started_ms");
        }
        const int64_t i64Deadline = saturatingAddMs(i64Start, i64TtlMs);
        if (state.m_i64AssemblyDeadlineMs != i64Deadline) {
            state.m_i64AssemblyDeadlineMs = i64Deadline;
            jsFilled.push_back("assembly_deadline_ms");
        }
    } else if (state.m_strState == "OPEN") {
        const std::string strExplicitExpiry = stringOrEmpty(jsCmd, "expires_at");
        if (!rfc3339ToEpochMs(state.m_strExpiresAt).has_value()) {
            if (strExplicitExpiry.empty()) {
                return applyResult(false, "upload_expiry_unknown",
                                   "会话缺少可解析的 expires_at，迁移命令必须显式给出",
                                   Json{{"state", state.m_strState},
                                        {"expires_at", state.m_strExpiresAt}});
            }
            if (!rfc3339ToEpochMs(strExplicitExpiry).has_value()) {
                return applyResult(false, "invalid_request", "给定的 expires_at 不可解析",
                                   Json::object());
            }
            state.m_strExpiresAt = strExplicitExpiry;
            jsFilled.push_back("expires_at");
        }
    } else {
        return applyResult(false, "invalid_state", "会话状态不可迁移",
                           Json{{"state", state.m_strState}});
    }
    std::vector<MetaState::RawWrite> vWrites;
    // 迁移不清输入分片，也不动任何对象与装配块引用：只补会话的时间字段。
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), MetaState::keyUploadSession(strProjectId, strUploadId),
        packUploadState(state)));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("会话迁移落盘失败");
    }
    return applyResult(true, "ok", "",
                       Json{{"state", state.m_strState},
                            {"filled", jsFilled},
                            {"assembly_epoch", state.m_u64AssemblyEpoch},
                            {"assembling_started_ms", state.m_i64AssemblingStartedMs},
                            {"assembly_deadline_ms", state.m_i64AssemblyDeadlineMs},
                            {"expires_at", state.m_strExpiresAt}});
}

// 无代次装配起点的 apply，条件 CAS
// - 会话须为 OPEN 才能置 ASSEMBLING 并记录起点。
//
// - 时间戳由命令携带，apply 不读时钟。
// - 返回成功、session_not_found、session_wrong_state 或 database_unavailable。
// - 可续传装配启用后一律拒绝：无代次的起点无法参与所有权裁决，旧装配者与接管者无法区分，
// 客户端按 409 重试并改走 claim_upload_assembly。边界之前重放旧日志仍维持既有语义。
std::string DistributedEngine::applyBeginAssemble(const Json &jsCmd) {
    if (m_meta->resumableUploadAssemblyEnabled()) {
        return applyResult(false, "assembly_protocol_required",
                           "装配起点必须经 claim_upload_assembly 领取（本命令在启用后不再接受）",
                           Json::object());
    }
    const std::string strUploadId = stringOrEmpty(jsCmd, "upload_id");
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
    if (!optRaw.has_value()) {
        return applyResult(false, "session_not_found", "上传会话不存在", Json::object());
    }
    UploadState state = unpackUploadState(*optRaw);
    if (state.m_strState != "OPEN") {
        // 已 COMPLETE、EXPIRED 或 ASSEMBLING 时以 session_wrong_state 报告。
        // 返回 wrong_state 而非对 ASSEMBLING 幂等成功是并发控制要点：
        // - 两次并发 complete 都读到 OPEN，只有第一个的 CAS 生效。
        // - 第二个拿到 wrong_state 后由调用方复核会话状态，按幂等或过期回答，不重复装配。
        // - 重放时状态相同、结果相同，状态机确定性不受影响。
        return applyResult(false, "session_wrong_state", "会话状态不是 OPEN",
                           Json::object());
    }
    state.m_strState = "ASSEMBLING";
    state.m_i64AssemblingStartedMs = jsCmd.value("now_ms", int64_t{0});
    state.m_strAssemblerNodeId = stringOrEmpty(jsCmd, "assembler_node_id");
    if (!m_meta->putUploadSession(strProjectId, strUploadId, packUploadState(state))) {
        return applyStorageFailureResult("装配状态落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

// 无代次完成提交的 apply，条件 CAS：会话须为 ASSEMBLING 才置 COMPLETE。
//
// - 装配本身在 apply 外完成，本命令只做状态流转并清除装配块引用记录；对象记录已内嵌
// 块引用，不再需要这族临时保护。
// - 校验目标对象确已提交，否则会出现会话 COMPLETE 但 blob 读不到。
// - 可续传装配启用后拒绝：完成提交必须携带装配代次（complete_upload_v3），
// 否则旧装配者无法被挡住。
std::string DistributedEngine::applyCompleteUpload(const Json &jsCmd) {
    if (m_meta->resumableUploadAssemblyEnabled()) {
        return applyResult(false, "assembly_protocol_required",
                           "完成提交必须携带装配代次（complete_upload_v3）", Json::object());
    }
    const std::string strUploadId = stringOrEmpty(jsCmd, "upload_id");
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
    if (!optRaw.has_value()) {
        return applyResult(false, "session_not_found", "上传会话不存在", Json::object());
    }
    UploadState state = unpackUploadState(*optRaw);
    if (state.m_strState == "COMPLETE") {
        return applyResult(true, "ok", "", Json::object());  // 幂等重放
    }
    if (state.m_strState != "ASSEMBLING") {
        return applyResult(false, "session_wrong_state", "会话状态不是 ASSEMBLING",
                           Json::object());
    }
    const auto optObject = m_meta->getObject(state.m_strBlobId);
    if (!optObject.has_value() || optObject->m_eState != ObjectState::kCommitted) {
        return applyResult(false, "object_validation_failed", "装配对象未提交", Json::object());
    }
    state.m_strState = "COMPLETE";
    // 完成时刻随命令携带；旧日志没有该字段时留空，列表把耗时显示为未知。
    state.m_strCompletedAt = stringOrEmpty(jsCmd, "completed_at");
    std::vector<MetaState::RawWrite> vWrites;
    // 装配完成时不动对象侧反向索引：对象记录已提交且内嵌同样的块引用，
    // put_object 写入的 chunkref/<id>/o/<obj>/<index> 正是这些块的活跃引用，删掉点查判定
    // 就会把它们当孤儿。只删装配期的临时 ChunkRef 记录与分片索引。
    appendAssemblyChunkRefDeletes(state.m_strBlobId, vWrites, /*bDeleteIndex=*/false);
    appendSessionChunkRefIndexDeletes(state, vWrites);
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), MetaState::keyUploadSession(strProjectId, strUploadId),
        packUploadState(state)));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("完成状态落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

namespace {

/** @brief 报告 stage/owner hold 的点查结论；读取失败不得退化成“没有保护”。 */
enum class ReportBlobHoldState {
    kAbsent,
    kHeld,
    kReadError,
};

/**
 * @brief 点查 `lineage/report-stage/<seg(blob)>` 与 `lineage/report-owner/<seg(blob)>`。
 *
 * 两族键都落在 meta CF，任一存在（值即使损坏或未知格式）就构成 typed 报告保留/归属。
 * 一次读取失败必须与“键不存在”区分：调用方按既有 storage failure 处理并重试，绝不据此
 * 删除字节。本函数只做存在性判定，不解释记录内容，也不提供通用扫描。
 */
ReportBlobHoldState readReportBlobHold(MetaState *pMeta, const std::string &strBlobId) {
    try {
        const bool bStage = pMeta->getGeneric(
            MetaState::cfMeta(), lineage_report_ownership::stageKey(strBlobId)).has_value();
        const bool bOwner = pMeta->getGeneric(
            MetaState::cfMeta(), lineage_report_ownership::ownerKey(strBlobId)).has_value();
        return (bStage || bOwner) ? ReportBlobHoldState::kHeld : ReportBlobHoldState::kAbsent;
    } catch (const std::exception &) {
        return ReportBlobHoldState::kReadError;
    }
}

}  // namespace

// 删除未并入数据包的上传的 apply。
//
// - 会话记录、对象记录与两者的反向索引键在同一批内移除；块由回收器按无引用回收。
// - 已归属的 Blob 一律拒绝：归属记录由发布 apply 写入，必须走数据包删除，
// 否则会从别的包底下抽走文件。
// - typed 报告 stage/owner 也是权威保留/归属：命中时按 blob_owned 拒绝，会话与对象保留，
// 留给报告生命周期处理；读取失败按落盘失败处理，不得静默放行删除。
// - 会话已不存在时幂等成功，重放同一命令不得失败。
std::string DistributedEngine::applyDeleteUpload(const Json &jsCmd) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strUploadId = stringOrEmpty(jsCmd, "upload_id");
    const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
    if (!optRaw.has_value()) {
        // 幂等：已经被删除（或并发删除）视为成功，重放同一命令不得失败。
        return applyResult(true, "ok", "", Json{{"deleted", false}});
    }
    const UploadState state = unpackUploadState(*optRaw);
    if (!state.m_strBlobId.empty()) {
        const auto optOwnerRaw =
            m_meta->getGeneric(MetaState::cfMeta(), MetaState::keyBlobOwner(state.m_strBlobId));
        if (optOwnerRaw.has_value()) {
            Json jsOwner;
            try {
                jsOwner = parseJsonStrict(*optOwnerRaw, "BlobOwner");
            } catch (const std::exception &) {
                return applyResult(false, "blob_owned", "Blob 归属记录不可解析，拒绝删除",
                                   Json{{"blob_id", state.m_strBlobId}});
            }
            const std::string strOwnerPackage = stringOrEmpty(jsOwner, "package_id");
            if (!strOwnerPackage.empty()) {
                return applyResult(false, "blob_owned", "文件已并入数据包，只能在数据包中删除",
                                   Json{{"blob_id", state.m_strBlobId},
                                        {"package_id", strOwnerPackage}});
            }
        }
        // typed 报告 hold：任一键存在（含坏值/未知格式）都保留会话与对象；读取失败
        // 按 storage failure 重试，不得把“读不到”当成没有保护而删除字节。
        const ReportBlobHoldState eReportHold = readReportBlobHold(m_meta.get(), state.m_strBlobId);
        if (eReportHold == ReportBlobHoldState::kReadError) {
            return applyStorageFailureResult("血缘报告保护记录读取失败");
        }
        if (eReportHold == ReportBlobHoldState::kHeld) {
            return applyResult(false, "blob_owned", "Blob 受血缘报告保护，不能按上传删除",
                               Json{{"blob_id", state.m_strBlobId}});
        }
    }
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawDelete(
        MetaState::cfMeta(), MetaState::keyUploadSession(strProjectId, strUploadId)));
    appendSessionChunkRefIndexDeletes(state, vWrites);
    if (!state.m_strBlobId.empty()) {
        const auto optObject = m_meta->getObject(state.m_strBlobId);
        if (optObject.has_value()) {
            const auto vDeletes = objectChunkRefIndexDeletes(*optObject);
            vWrites.insert(vWrites.end(), vDeletes.begin(), vDeletes.end());
        }
        vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(), keyObject(state.m_strBlobId)));
        vWrites.push_back(MetaState::rawDelete(
            MetaState::cfMeta(), MetaState::keyBlobOwner(state.m_strBlobId)));
    }
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("上传记录删除落盘失败");
    }
    return applyResult(true, "ok", "",
                       Json{{"deleted", true}, {"blob_id", state.m_strBlobId}});
}

// 字段级合并会话的 apply。
//
// - 只更新允许变化的字段：分片进度、到期时间、装配起点与发起节点。
// - 状态字段一律忽略，状态流转只由专用命令推进；整份覆盖会把 EXPIRED 改回 COMPLETE。
// - 可续传装配启用后，装配起点、发起节点、租约与代次只由 claim、renew、
// complete_upload_v3 与 migrate 写：迟到的合并不得抹掉接管者的起点或租约。
// - 边界之前保持既有语义，旧日志逐字节重放。
std::string DistributedEngine::applyMergeUploadSession(const Json &jsCmd) {
    const std::string strUploadId = stringOrEmpty(jsCmd, "upload_id");
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
    if (!optRaw.has_value()) {
        return applyResult(false, "session_not_found", "上传会话不存在", Json::object());
    }
    UploadState state = unpackUploadState(*optRaw);
    Json jsFields;
    try {
        jsFields = parseJsonStrict(jsCmd.value("fields", "{}"), "upload fields");
    } catch (const std::exception &) {
        return applyResult(false, "invalid_request", "会话字段非法", Json::object());
    }
    // 只认白名单字段：state 不在其中，因此任何调用方都无法借合并把 EXPIRED 改回 COMPLETE。
    // parts 也不在此合并，分片进度走 put_upload_part 的原子追加。
    if (jsFields.contains("expires_at") && jsFields["expires_at"].is_string()) {
        state.m_strExpiresAt = jsFields["expires_at"].get<std::string>();
    }
    // 可续传装配启用后，装配字段只由专用命令写，否则一次迟到的合并就能抹掉接管者的起点或租约。
    // 边界之前保持既有语义，旧日志逐字节重放。
    const bool bAssemblyOwnership = m_meta->resumableUploadAssemblyEnabled();
    const bool bTouchesAssemblyFields =
        jsFields.contains("assembling_started_ms") || jsFields.contains("assembler_node_id") ||
        jsFields.contains("assembly_epoch") || jsFields.contains("assembly_lease_expires_ms") ||
        jsFields.contains("assembly_deadline_ms") || jsFields.contains("assembly_owner");
    if (bAssemblyOwnership && bTouchesAssemblyFields) {
        logWarn("engine.merge_upload_session_ignored_assembly_fields",
                {{"upload_id", strUploadId}, {"project_id", strProjectId}});
    }
    if (!bAssemblyOwnership && jsFields.contains("assembling_started_ms") &&
        jsFields["assembling_started_ms"].is_number()) {
        state.m_i64AssemblingStartedMs = jsFields["assembling_started_ms"].get<int64_t>();
    }
    if (!bAssemblyOwnership && jsFields.contains("assembler_node_id") &&
        jsFields["assembler_node_id"].is_string()) {
        state.m_strAssemblerNodeId = jsFields["assembler_node_id"].get<std::string>();
    }
    if (jsFields.contains("sha256") && jsFields["sha256"].is_string()) {
        state.m_strSha256 = jsFields["sha256"].get<std::string>();
    }
    // 会话仍持有分片：索引键以同键幂等重写，与主记录同批落盘。
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), MetaState::keyUploadSession(strProjectId, strUploadId),
        packUploadState(state)));
    appendSessionChunkRefIndexWrites(state, vWrites);
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("会话合并落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

}  // namespace engine
}  // namespace sp
