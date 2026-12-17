/**
 * @file engine_maintenance.cpp
 * @brief 维护循环、GC、装配所有权与块引用审计的实现。
 *
 * 约束：
 *   - 会提交 Raft 命令的维护任务只在 Leader 上发起，门控条件与会话过期扫描保持一致。
 *   - apply 内不得读取本机时钟或配置；时间与 TTL 一律随命令携带。
 *   - 引用枚举读不到或解不开时放弃本轮回收，不把不完整集合当成“无引用”。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/error.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/timeutil.h"
#include "engine/ai_project_activation.h"
#include "engine/ai_task_store.h"
#include "engine/chunkstore.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/lineage_auth.h"
#include "engine/lineage_report_adoption.h"
#include "engine/lineage_report_blob.h"
#include "engine/lineage_report_retire.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/placement.h"

namespace sp {
namespace engine {

// ---- 维护 / GC ----

// 判断上传会话是否已过 expires_at。
//
// - 只用于 Leader 侧维护决策：expireStaleUploads 挑出会话，再由 expire_upload 把时间带进
// 状态机。
// - 不得在 apply 内调用：同一份日志在时钟不同的节点会得出不同结果。
bool DistributedEngine::sessionExpired(const UploadState &state) const {
    if (state.m_strExpiresAt.empty()) {
        return false;  // 无到期时间：保守视为未过期
    }
    // expires_at 是 Leader 写入的 RFC3339（含 Z），与 nowRfc3339() 同格式，
    // 字符串按字典序比较即等价于时间比较（固定宽度 UTC）。
    return state.m_strExpiresAt <= nowRfc3339();
}

// 判断装配会话是否已超过总期限。
//
// - 只能在 apply 之外用于 Leader 侧决策；apply 内以命令携带的 now_ms/ttl 判定。
bool DistributedEngine::assemblingExpired(const UploadState &state) const {
    // 绝对期限由 claim 写入，不随每次尝试重置；缺该字段的旧会话回落到起点 + TTL。
    // 两者都未知时视为未过期：真正的裁决在 apply 内，claim 会要求显式迁移。
    if (state.m_i64AssemblyDeadlineMs > 0) {
        return epochMsNow() >= state.m_i64AssemblyDeadlineMs;
    }
    if (state.m_i64AssemblingStartedMs <= 0) {
        return false;  // 装配起点未知（旧快照/未装配）：保守视为未过期
    }
    return epochMsNow() >= state.m_i64AssemblingStartedMs + assemblyTtlMs();
}

// 提交 begin_assemble 条件命令，把会话从 OPEN 推进到 ASSEMBLING。
//
// - 时间戳与发起节点由 Leader 带入，apply 不读时钟。
// - 返回 apply 结果 JSON（ok/code）；nullopt 表示未提交（多数派不可用）。
// - 重放与并发以 apply 内的 CAS 为准。
std::optional<Json> DistributedEngine::proposeBeginAssemble(const UploadState &state) {
    const auto optResult = commit(cmd::encodeBeginAssemble(
        state.m_strUploadId, state.m_strProjectId, epochMsNow(), m_config.m_strNodeId));
    if (!optResult.has_value()) {
        return std::nullopt;
    }
    try {
        return parseJsonStrict(*optResult, "begin_assemble 结果");
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// 提交 complete_upload 条件命令
// - 把会话从 ASSEMBLING 推进到 COMPLETE。
//
// - apply 内复核对象已提交；未提交时返回 ok=false。
std::optional<Json> DistributedEngine::proposeCompleteUpload(const UploadState &state) {
    const auto optResult =
        commit(cmd::encodeCompleteUpload(state.m_strUploadId, state.m_strProjectId,
                                          nowRfc3339()));
    if (!optResult.has_value()) {
        return std::nullopt;
    }
    try {
        return parseJsonStrict(*optResult, "complete_upload 结果");
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// ---- 装配所有权（cv=3）：Leader 侧取值与提交 ----

int64_t DistributedEngine::assemblyLeaseDurationMs() const {
    return static_cast<int64_t>(std::max(1, m_config.m_nAssemblyLeaseSeconds)) * 1000;
}

int64_t DistributedEngine::assemblyRenewIntervalMs() const {
    const int64_t i64Renew =
        static_cast<int64_t>(std::max(1, m_config.m_nAssemblyRenewSeconds)) * 1000;
    // 续期必须早于租约到期：夹到租约的 1/3（毫秒，下限 100 ms）。
    // 租约取 1 秒时续期间隔也是 1 秒，装配会在两次续期之间自废所有权。
    return std::min(i64Renew, std::max<int64_t>(100, assemblyLeaseDurationMs() / 3));
}

int64_t DistributedEngine::assemblyTtlMs() const {
    return static_cast<int64_t>(std::max(1, m_config.m_nAssemblingTtlSeconds)) * 1000;
}

// 装配者标识：node_id 与进程启动时刻。
//
// - 同 node_id 重启后标识不同，只用于日志排查。
// - 权威区分仍是 epoch。
std::string DistributedEngine::assemblyOwnerToken() const {
    return m_config.m_strNodeId + "#" + std::to_string(m_i64EngineBootMs);
}

std::optional<Json> DistributedEngine::proposeClaimAssembly(const UploadState &state,
                                                            uint64_t u64ExpectedEpoch,
                                                            const std::string &strOwner) {
    const auto optResult = commit(cmd::encodeClaimUploadAssembly(
        state.m_strProjectId, state.m_strUploadId, u64ExpectedEpoch, strOwner, epochMsNow(),
        assemblyLeaseDurationMs(), assemblyTtlMs()));
    if (!optResult.has_value()) {
        return std::nullopt;
    }
    try {
        return parseJsonStrict(*optResult, "claim_upload_assembly 结果");
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

std::optional<Json> DistributedEngine::proposeRenewAssembly(const UploadState &state,
                                                            uint64_t u64Epoch,
                                                            const std::string &strOwner) {
    const auto optResult = commit(cmd::encodeRenewUploadAssembly(
        state.m_strProjectId, state.m_strUploadId, u64Epoch, strOwner, epochMsNow(),
        assemblyLeaseDurationMs()));
    if (!optResult.has_value()) {
        return std::nullopt;
    }
    try {
        return parseJsonStrict(*optResult, "renew_upload_assembly 结果");
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

std::optional<Json> DistributedEngine::proposeCompleteAssembly(const UploadState &state,
                                                               uint64_t u64Epoch,
                                                               const std::string &strOwner) {
    const auto optResult = commit(cmd::encodeCompleteUploadV3(
        state.m_strProjectId, state.m_strUploadId, u64Epoch, strOwner, epochMsNow()));
    if (!optResult.has_value()) {
        return std::nullopt;
    }
    try {
        return parseJsonStrict(*optResult, "complete_upload_v3 结果");
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// 到续期间隔时提交续期，失败则停手。
//
// - 结果不可判定（未提交或响应结构异常）返回 false，但不宣称所有权已失效。
// - apply 拒绝时把 code 写进 pstrRejectCode，调用方据此中止本代装配。
// - bForce 为 true 时跳过间隔检查，立即续期。
bool DistributedEngine::renewAssemblyIfDue(const std::string &strProjectId,
                                           const UploadState &state, uint64_t u64Epoch,
                                           const std::string &strOwner,
                                           int64_t &i64LastRenewMs, bool bForce,
                                           std::string *pstrRejectCode) {
    (void)strProjectId;
    if (pstrRejectCode != nullptr) {
        pstrRejectCode->clear();
    }
    const int64_t i64NowMs = epochMsNow();
    if (!bForce && i64LastRenewMs > 0 &&
        i64NowMs - i64LastRenewMs < assemblyRenewIntervalMs()) {
        return true;
    }
    const auto optRenew = proposeRenewAssembly(state, u64Epoch, strOwner);
    if (!optRenew.has_value() || !optRenew->is_object() ||
        !optRenew->contains("ok") || !(*optRenew)["ok"].is_boolean()) {
        return false;  // 未提交或结果不可判定：停手，但不谎报所有权已失效
    }
    if (!(*optRenew)["ok"].get<bool>()) {
        if (pstrRejectCode != nullptr) {
            *pstrRejectCode = stringOrEmpty(*optRenew, "code");
        }
        return false;
    }
    i64LastRenewMs = i64NowMs;
    return true;
}

EngineResult DistributedEngine::finishAssembly(const std::string &strProjectId,
                                               const UploadState &state, uint64_t u64Epoch,
                                               const std::string &strOwner) {
    const EngineResult resAssemble =
        assembleUploadToObject(strProjectId, state, u64Epoch, strOwner);
    if (resAssemble.m_nStatus != 200) {
        // 校验失败分两类处理：
        // - 422 checksum_mismatch：结束会话并记录理由，后续请求得到 410，不重复重算。
        // - 503/507：只停本代装配者，会话保持 ASSEMBLING，租约到期后由下一代接管。
        if (resAssemble.m_nStatus == 422 &&
            resAssemble.m_jsBody.value("error", Json::object()).value("code", std::string()) ==
                "checksum_mismatch") {
            if (forceExpireUpload(strProjectId, state.m_strUploadId, "checksum_mismatch")) {
                Metrics::instance().increment("sp_upload_assembly_failed_total");
            }
        }
        return resAssemble;
    }
    // 测试钩子：对象已提交、完成尚未 apply，仅测试构建可用。
    if (m_fnTestAssemblyAfterObjectCommit) {
        auto fnHook = std::move(m_fnTestAssemblyAfterObjectCommit);
        m_fnTestAssemblyAfterObjectCommit = nullptr;
        fnHook();
    }
    const auto optDone = proposeCompleteAssembly(state, u64Epoch, strOwner);
    if (!optDone.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "完成状态未提交，写入未达多数派"}}}}};
    }
    if (!optDone->value("ok", false)) {
        return assemblyRejectionResult(stringOrEmpty(*optDone, "code"),
                                       stringOrEmpty(*optDone, "message"));
    }
    // 测试钩子：完成已 apply、响应尚未返回，仅测试构建可用。
    failpoint("upload_assembly_after_complete_before_response");
    if (m_fnTestAssemblyAfterComplete) {
        auto fnHook = std::move(m_fnTestAssemblyAfterComplete);
        m_fnTestAssemblyAfterComplete = nullptr;
        fnHook();
    }
    return {200, {{"blob_id", state.m_strBlobId},
                  {"size", state.m_u64Size},
                  {"sha256", state.m_strSha256},
                  {"state", "COMPLETE"}}};
}

// 把上传会话按状态机推进到 COMPLETE。
//
// - 顺序：终态幂等或终态拒绝 → 只补完成 → claim（含接管）→ 装配（含续期）
// → complete_upload_v3。
// - 所有裁决以 apply 的结果为准。
EngineResult DistributedEngine::completeUploadAssembling(const std::string &strProjectId,
                                                         const std::string &strUploadId,
                                                         const UploadState &state) {
    if (state.m_strState == "COMPLETE") {
        // 幂等：不因原 OPEN 的 expires_at 已过而变 410。
        return {200, {{"blob_id", state.m_strBlobId},
                      {"size", state.m_u64Size},
                      {"sha256", state.m_strSha256},
                      {"state", "COMPLETE"}}};
    }
    if (state.m_strState == "EXPIRED") {
        return {410, {{"error", {{"code", "upload_expired"}, {"message", "上传会话已过期"}}}}};
    }
    const std::string strOwner = assemblyOwnerToken();
    // 已提交且与会话一致的对象只补完成：
    // - 重复装配会把同一份数据再写一遍，并在块层制造重复提交。
    std::string strWhy;
    if (state.m_strState == "ASSEMBLING" && uploadObjectMatches(state, strWhy)) {
        const auto optDone = proposeCompleteAssembly(state, state.m_u64AssemblyEpoch, strOwner);
        if (!optDone.has_value()) {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "完成状态未提交，写入未达多数派"}}}}};
        }
        if (!optDone->value("ok", false)) {
            return assemblyRejectionResult(stringOrEmpty(*optDone, "code"),
                                           stringOrEmpty(*optDone, "message"));
        }
        return {200, {{"blob_id", state.m_strBlobId},
                      {"size", state.m_u64Size},
                      {"sha256", state.m_strSha256},
                      {"state", "COMPLETE"}}};
    }
    // claim 的两种情形：OPEN 用 epoch=0；ASSEMBLING 且租约失效时以 expected_epoch 接管。
    const uint64_t u64ExpectedEpoch = state.m_strState == "OPEN" ? 0 : state.m_u64AssemblyEpoch;
    const auto optClaim = proposeClaimAssembly(state, u64ExpectedEpoch, strOwner);
    if (!optClaim.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "装配领取未提交，写入未达多数派"}}}}};
    }
    if (!optClaim->value("ok", false)) {
        const std::string strCode = stringOrEmpty(*optClaim, "code");
        if (strCode == "assembly_in_progress") {
            // 另一代装配者仍持有有效租约：短轮询等其收尾，超时按 409 回答。
            // SDK 只对这一条做有截止时间的退避重试。
            return waitForAssemblingOutcome(strProjectId, strUploadId, state);
        }
        if (strCode == "complete_ready") {
            // 预读之后对象刚好被另一代装配者提交完：只补完成（不重复装配）。
            const Json jsReady = optClaim->value("response", Json::object());
            const auto optDone = proposeCompleteAssembly(
                state, jsReady.value("epoch", uint64_t{0}), strOwner);
            if (!optDone.has_value()) {
                return {503, {{"error", {{"code", "database_unavailable"},
                                         {"message", "完成状态未提交，写入未达多数派"}}}}};
            }
            if (!optDone->value("ok", false)) {
                return assemblyRejectionResult(stringOrEmpty(*optDone, "code"),
                                               stringOrEmpty(*optDone, "message"));
            }
            return {200, {{"blob_id", state.m_strBlobId},
                          {"size", state.m_u64Size},
                          {"sha256", state.m_strSha256},
                          {"state", "COMPLETE"}}};
        }
        return assemblyRejectionResult(strCode, stringOrEmpty(*optClaim, "message"));
    }
    const Json jsClaimed = optClaim->value("response", Json::object());
    if (jsClaimed.value("state", std::string()) == "COMPLETE") {
        // claim 复核时对象已完成：apply 直接给了完成结果。
        return {200, {{"blob_id", jsClaimed.value("blob_id", std::string())},
                      {"size", jsClaimed.value("size", uint64_t{0})},
                      {"sha256", jsClaimed.value("sha256", std::string())},
                      {"state", "COMPLETE"}}};
    }
    const uint64_t u64Epoch = jsClaimed.value("epoch", uint64_t{0});
    // 测试钩子：claim 已提交、装配尚未开始，仅测试构建可用。
    failpoint("upload_assembly_after_claim");
    // 测试钩子：claim 成功后、装配前触发一次，用于复现装配期间 GC、并发 complete，
    // 以及领取后进程退出由租约到期接管。生产环境为空。
    if (m_fnTestCompleteBeforeAssemble) {
        auto fnHook = std::move(m_fnTestCompleteBeforeAssemble);
        m_fnTestCompleteBeforeAssemble = nullptr;
        fnHook();
    }
    return finishAssembly(strProjectId, state, u64Epoch, strOwner);
}

// 判断上传会话对应的对象是否已提交。
//
// - 对象记录缺失或仍处于非提交状态都返回 false。
bool DistributedEngine::uploadBlobCommitted(const UploadState &state) const {
    const auto optObject = m_meta->getObject(state.m_strBlobId);
    return optObject.has_value() && optObject->m_eState == ObjectState::kCommitted;
}

// 取版本记录清单引用的全部 blob id。
//
// - 记录、manifest 或 entries 任一缺失或类型不符时返回空表，不抛异常。
// - 空 blob_id 的条目跳过。
std::vector<std::string> DistributedEngine::manifestBlobIds(const std::string &strVersionJson) const {
    std::vector<std::string> vOut;
    Json js;
    try {
        js = parseJsonStrict(strVersionJson, "VersionStore");
    } catch (const std::exception &) {
        return vOut;
    }
    if (!js.contains("manifest") || js["manifest"].is_null() ||
        !js["manifest"].is_object()) {
        return vOut;
    }
    const Json &jsManifest = js["manifest"];
    if (!jsManifest.contains("entries") || !jsManifest["entries"].is_array()) {
        return vOut;
    }
    for (const auto &jsEntry : jsManifest["entries"]) {
        const std::string strBlobId = stringOrEmpty(jsEntry, "blob_id");
        if (!strBlobId.empty()) {
            vOut.push_back(strBlobId);
        }
    }
    return vOut;
}

// 释放一组块的元数据与本地副本。
//
// - 先提交 delete_chunks（Raft），再按副本组向各节点发 DeleteChunk；本地文件状态不走 Raft。
// - 已被引用的块跳过。
// - 返回实际回收的块数；提交失败与仍被引用者不计。
int DistributedEngine::releaseChunks(const std::vector<std::string> &vChunkIds) {
    if (vChunkIds.empty()) {
        return 0;
    }
    // 删除前的引用快照只用于挑候选（宁漏删、下轮再收）。
    // 真正的判定在 apply 内复核：快照与 apply 之间可能新增引用。
    // 引用集合走统一枚举，覆盖对象内嵌引用、独立 ChunkRef 记录、未 purge 墓碑与会话分片。
    // 读不到或解不开时不挑候选：不完整集合当成“没有引用”会删掉仍被引用的块。
    std::set<std::string> setReferenced;
    std::string strRefScanReason;
    if (!collectAuthoritativeChunkRefs(setReferenced, strRefScanReason)) {
        logWarn("engine.chunkref_reference_scan_failed",
                {{"node_id", m_config.m_strNodeId}, {"reason", strRefScanReason}});
        Metrics::instance().increment("sp_chunkref_reference_scan_failed_total");
        return 0;
    }
    struct Candidate {
        std::string m_strChunkId;
        uint64_t m_u64Generation = 0;
        std::vector<std::string> m_vReplicas;
    };
    std::vector<Candidate> vCandidates;
    for (const std::string &strChunkId : vChunkIds) {
        if (!isHexSha256(strChunkId) || setReferenced.count(strChunkId) != 0) {
            continue;
        }
        const auto optChunk = m_meta->getChunk(strChunkId);
        if (!optChunk.has_value()) {
            continue;
        }
        Candidate jsCandidate;
        jsCandidate.m_strChunkId = strChunkId;
        jsCandidate.m_u64Generation = optChunk->m_u64Generation;
        jsCandidate.m_vReplicas = optChunk->m_vReplicaNodes;
        vCandidates.push_back(std::move(jsCandidate));
    }
    if (vCandidates.empty()) {
        return 0;
    }
    // 一条命令删一批：apply 内做一次引用枚举并逐项核对代际。
    // 启用块 GC v2 后走 delete_chunks_v2（代际 + 完整记录值 CAS）并在同批写 pending 任务；
    // 未启用时沿用旧命令形状。
    if (m_meta->chunkGcV2Enabled()) {
        std::vector<cmd::ChunkGcDeleteItem> vItems;
        for (const Candidate &jsCandidate : vCandidates) {
            const auto optDigest = m_meta->chunkRecordValueDigest(jsCandidate.m_strChunkId);
            if (!optDigest.has_value()) {
                continue;  // 记录已变化/不存在：不猜，留给下一轮
            }
            vItems.push_back(
                {jsCandidate.m_strChunkId, jsCandidate.m_u64Generation, *optDigest});
        }
        if (vItems.empty()) {
            return 0;
        }
        if (!commitSucceeded(commit(cmd::encodeDeleteChunksV2(vItems, epochMsNow())))) {
            return 0;  // 多数派不可用：本轮跳过，下轮重试
        }
        return processPendingChunkGcV2(0);
    }
    std::vector<std::pair<std::string, uint64_t>> vBatch;
    for (const Candidate &jsCandidate : vCandidates) {
        vBatch.emplace_back(jsCandidate.m_strChunkId, jsCandidate.m_u64Generation);
    }
    if (!commitSucceeded(commit(cmd::encodeDeleteChunks(vBatch, epochMsNow())))) {
        return 0;  // 多数派不可用：本轮跳过，下轮重试
    }
    // 物理删除由持久墓碑驱动：与元数据删除同一次 apply 落盘的 `chunkgc/<id>` 记录了代际与
    // 副本集合，进程退出或 RPC 失败都不会丢待删意图。
    // 这里与 GC 每轮的 processPendingChunkGc 按墓碑重试，确认全部副本后才清墓碑。
    return processPendingChunkGc(0);
}

// 按墓碑逐副本删除本地与远端文件，全部确认后才清墓碑。
//
// - 代际必须显式可解析；判不出代际的墓碑保留，不据此删任何文件。
// - 状态机已有更新代际，或本地文件标记更新时，清墓碑且不动文件。
// - 任一副本删除失败即保留墓碑并计数，下一轮重试；删除本身幂等。
// - 返回本轮确认清理的块数。
int DistributedEngine::processPendingChunkGc(int nLimit) {
    if (m_meta == nullptr || m_store == nullptr) {
        return 0;
    }
    // 启用块 GC v2 后本函数不消费任何墓碑，改由 processPendingChunkGcV2 处理。
    // 未迁移的存量墓碑由回填（backfill_chunk_gc_pending）接管：旧逻辑只要看到墓碑就删本地
    // 副本并清墓碑，绕过了“全部目标副本逐一确认”。
    if (m_meta->chunkGcV2Enabled()) {
        return 0;
    }
    int nConfirmed = 0;
    int nProcessed = 0;
    for (const MetaState::RawEntry &entry : m_meta->listChunkGc()) {
        if (nLimit > 0 && nProcessed >= nLimit) {
            break;
        }
        Json jsGc;
        try {
            jsGc = parseJsonStrict(entry.m_strValue, "ChunkGc");
        } catch (const std::exception &) {
            continue;  // 墓碑损坏：保守跳过（保留），绝不据此删文件
        }
        const std::string strChunkId = stringOrEmpty(jsGc, "chunk_id");
        if (strChunkId.empty()) {
            continue;
        }
        // 代际必须显式可解析：按缺省 0 处理等于给“删除第 0 代”的请求发明授权。
        // 判不出代际的墓碑留在状态机里，不据此删任何文件。
        const auto iterGeneration = jsGc.is_object() ? jsGc.find("generation") : jsGc.end();
        if (iterGeneration == jsGc.end() || !iterGeneration->is_number_unsigned()) {
            Metrics::instance().increment("sp_chunk_gc_invalid_tombstone_total");
            continue;
        }
        const uint64_t u64Generation = iterGeneration->get<uint64_t>();
        ++nProcessed;
        // 写入保护：状态机里已有更新代际说明该块被新写入取代，清墓碑且不动文件。
        const auto optNow = m_meta->getChunk(strChunkId);
        if (optNow.has_value() && optNow->m_u64Generation > u64Generation) {
            if (commitSucceeded(commit(cmd::encodePurgeChunkGc(strChunkId)))) {
                Metrics::instance().increment("sp_chunk_gc_superseded_total");
            }
            continue;
        }
        // 文件标记保护：本地文件带更新代际标记，说明它是更新一次写入产生的新副本
        // （典型：提前分配代际，文件已落盘但元数据尚未提交）。
        // 此时墓碑已过时，清墓碑且不动文件；否则会一直重试并被接收端拒绝。
        // 该判定不依赖记录已提交，覆盖元数据未提交的窗口。
        if (const auto optTag = m_store->readChunkTag(strChunkId); optTag.has_value()) {
            if (*optTag > u64Generation) {
                if (commitSucceeded(commit(cmd::encodePurgeChunkGc(strChunkId)))) {
                    Metrics::instance().increment("sp_chunk_gc_superseded_total");
                }
                continue;
            }
        }
        // 逐副本删除并检查返回值：任一失败即保留墓碑，下一轮重试。
        // 删除幂等，文件不存在时 deleteChunk 返回成功。
        std::vector<std::string> vReplicas;
        if (jsGc.contains("replica_nodes") && jsGc["replica_nodes"].is_array()) {
            vReplicas = jsGc["replica_nodes"].get<std::vector<std::string>>();
        }
        bool bAllConfirmed = true;
        for (const std::string &strNode : vReplicas) {
            if (strNode == m_config.m_strNodeId) {
                // 本地副本：代际取自墓碑，仍由 ChunkStore 在块锁内核对标记，
                // 挡住“文件属于更新一代”的现场。
                if (!m_store->deleteChunk(strChunkId, u64Generation).m_bOk) {
                    Metrics::instance().increment("sp_blobs_reclaim_failed_total");
                    bAllConfirmed = false;
                }
                continue;
            }
            if (m_upRpcTransport == nullptr) {
                // 单节点未启用节点 RPC：远端副本删不掉，保留墓碑等环境具备后重试。
                bAllConfirmed = false;
                continue;
            }
            // 接收端可能只是尚未 apply 墓碑。任何非成功结果都保留墓碑，留待下一轮重试。
            // 明确拒绝单独计数与告警：它不会自行恢复，需要运维介入。
            std::string strPeerDetail;
            const ReplicaDeleteStatus eDelete = m_upRpcTransport->deleteChunkClassified(
                strNode, strChunkId, u64Generation, &strPeerDetail);
            if (eDelete != ReplicaDeleteStatus::kDeleted) {
                bAllConfirmed = false;
                if (eDelete == ReplicaDeleteStatus::kRejected) {
                    Metrics::instance().increment("sp_chunk_gc_rejected_total");
                    logWarn("engine.chunk_gc_delete_rejected",
                            {{"node_id", m_config.m_strNodeId},
                             {"peer", strNode},
                             {"chunk_id", strChunkId},
                             {"generation", u64Generation},
                             {"detail", strPeerDetail}});
                }
            }
        }
        if (!bAllConfirmed) {
            Metrics::instance().increment("sp_chunk_gc_pending_total");
            continue;
        }
        if (commitSucceeded(commit(cmd::encodePurgeChunkGc(strChunkId)))) {
            Metrics::instance().increment("sp_chunks_gc_total");
            ++nConfirmed;
        }
    }
    return nConfirmed;
}

// 把存量 GC 墓碑分批回填成逐代 pending 任务。
//
// - 仅 Leader 发起；未启用块 GC v2 或对端能力不足时拒绝，m_strRefused 给出原因。
// - 每轮最多 nMaxPages 页（nMaxPages<=0 按 1 页）；提交失败不推进游标，下一轮重试同一页。
// - 游标只在内存，换 Leader 或重启后从头开始；全量扫完后清零。
// - 扫描或核对读不到时如实报告失败，不宣称本轮完成。
ChunkGcBackfillReport DistributedEngine::backfillChunkGcPending(int nMaxPages) {
    ChunkGcBackfillReport report;
    if (m_meta == nullptr) {
        report.m_strRefused = "not_started";
        return report;
    }
    // 只有 Leader 提交回填：Follower 没有 peer 版本，无法作门控判定。
    // 回填是一条复制命令，由 Leader 一处发起即可，重复发起幂等。
    if (m_raft == nullptr || !m_raft->isLeader()) {
        report.m_strRefused = "not_leader";
        return report;
    }
    // 标记未启用时旧 purge 仍认领墓碑：此时回填会与旧语义抢同一批墓碑，
    // 且“墓碑→任务”的复制边界尚未建立。迁移顺序是启用后再回填，这里显式拒绝。
    if (!m_meta->chunkGcV2Enabled()) {
        report.m_strRefused = "not_enabled";
        return report;
    }
    // 先做对端能力门控：对端只支持 cv=2 时提交回填命令只会得到 cluster_version_too_old，
    // 什么也不写。
    // 前置判断把“门控拒绝”与“回填已跑完”区分开：后者会表现为未迁移数量 0，
    // 把能力不足误读成迁移完成。
    if (!commandVersionAcceptedByPeers(cmd::kChunkGcV2CommandVersion)) {
        report.m_strRefused = "version_gate";
        logWarn("engine.chunk_gc_backfill_version_gated",
                {{"node_id", m_config.m_strNodeId},
                 {"required_command_version", cmd::kChunkGcV2CommandVersion}});
        return report;
    }
    report.m_bRan = true;
    // 同一时刻只允许一轮推进：两轮各按旧游标提交会重复回填，并让“扫描到末尾”的判定
    // 互相干扰。游标只在内存，与复制状态无关。
    std::lock_guard<std::mutex> lkGuard(m_mtxChunkGcBackfill);
    const int nPages = nMaxPages > 0 ? nMaxPages : 1;
    for (int nPage = 0; nPage < nPages; ++nPage) {
        const MetaState::ChunkGcTombstonePage page =
            m_meta->scanChunkGcTombstonePage(m_strChunkGcBackfillCursor,
                                             kChunkGcBackfillPageSize);
        if (!page.m_bOk) {
            // 读不到不等于扫尽：不推进游标、不宣称本轮完成（下一轮从同一游标重试）。
            report.m_strError = "scan_failed";
            logWarn("engine.chunk_gc_backfill_scan_failed",
                    {{"node_id", m_config.m_strNodeId}});
            return report;
        }
        if (page.m_vEntries.empty()) {
            report.m_bPassComplete = true;
            break;
        }
        std::vector<std::pair<std::string, std::string>> vItems;
        vItems.reserve(page.m_vEntries.size());
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            std::string strChunkId;
            if (!decodeChunkGcTombstoneKey(entry.m_strKey, strChunkId)) {
                // 坏键：不猜块 id、不写任务，否则会给别的块写清理意图。
                // 这类键由审计与显式处置处理；游标照常推进，避免卡死。
                continue;
            }
            vItems.push_back({strChunkId, entry.m_strValue});
        }
        ++report.m_u64Pages;
        report.m_u64Items += vItems.size();
        if (!vItems.empty()) {
            // 测试钩子：本页已读出、命令尚未提交时插入一次新 put。
            // 新 put 会在同一批保留旧任务，回填的完整值 CAS 会跳过它，
            // 用于复现“跳过但不丢任务”。
            if (m_fnChunkGcBackfillAfterPageReadForTest) {
                m_fnChunkGcBackfillAfterPageReadForTest();
            }
            const auto optResult = commit(cmd::encodeBackfillChunkGcPending(vItems));
            if (!commitSucceeded(optResult)) {
                // 提交失败（多数派不可达/门控拒绝）：不推进游标，下一轮重试同一页。
                report.m_strError = "commit_failed";
                return report;
            }
            try {
                const Json jsResult = parseJsonStrict(*optResult, "backfill result");
                if (jsResult.contains("response") && jsResult["response"].is_object()) {
                    const Json &jsResponse = jsResult["response"];
                    if (jsResponse.contains("applied") && jsResponse["applied"].is_array()) {
                        report.m_u64Applied += jsResponse["applied"].size();
                    }
                    if (jsResponse.contains("skipped") && jsResponse["skipped"].is_array()) {
                        report.m_u64Skipped += jsResponse["skipped"].size();
                    }
                }
            } catch (const std::exception &) {
                // 结果不可解析不影响已经落盘的事实：按"已提交"推进游标，不重复投递同一页。
            }
        }
        // 游标只按键顺序推进；同值 CAS 幂等，重复扫描无害。
        m_strChunkGcBackfillCursor = page.m_vEntries.back().m_strKey;
        if (!page.m_bHasMore) {
            report.m_bPassComplete = true;
            break;
        }
    }
    if (!report.m_bPassComplete) {
        return report;
    }
    // 全量扫描结束后核对未迁移数量。
    // 判据取自状态机全量扫描（countChunkGcMigration），不用本地布尔或本轮计数：
    // 后者会把“本页跳过”误读成“没有剩余”。
    const MetaState::ChunkGcMigrationCounts counts = m_meta->countChunkGcMigration();
    report.m_bReconciled = counts.m_bOk;
    if (!counts.m_bOk) {
        // 读不到就报未知（gauge 置 NaN），绝不报 0。
        report.m_strError = "reconcile_failed";
        logWarn("engine.chunk_gc_backfill_reconcile_failed",
                {{"node_id", m_config.m_strNodeId}});
    } else {
        report.m_u64Remaining = counts.m_u64Remaining;
        report.m_u64Unrepresentable = counts.m_u64Unrepresentable;
        std::lock_guard<std::mutex> lkMetric(m_mtxChunkGcBackfillMetrics);
        m_u64ChunkGcBackfillRemaining = counts.m_u64Remaining;
        m_u64ChunkGcBackfillUnrepresentable = counts.m_u64Unrepresentable;
        m_bChunkGcBackfillReconciled = true;
        if (counts.m_u64Remaining == 0) {
            logInfo("engine.chunk_gc_backfill_pass_complete",
                    {{"node_id", m_config.m_strNodeId},
                     {"tombstones", counts.m_u64Tombstones},
                     {"pending_tasks", counts.m_u64PendingTasks},
                     {"unrepresentable", counts.m_u64Unrepresentable}});
        } else {
            // 未迁移仍非 0：回填未覆盖或有矛盾任务。保留结论供观测查询，下一轮从头重扫。
            logWarn("engine.chunk_gc_backfill_incomplete",
                    {{"node_id", m_config.m_strNodeId},
                     {"remaining", counts.m_u64Remaining},
                     {"unrepresentable", counts.m_u64Unrepresentable}});
        }
    }
    // 全量扫描完成即重置游标：下一轮从墓碑键族头部重新开始，重启或换 Leader 语义相同。
    // 扫描期间新增的墓碑最多晚一轮被覆盖，不会被永久跳过。
    m_strChunkGcBackfillCursor.clear();
    return report;
}

// 复位 GC 回填游标，下一轮从头开始扫描。
void DistributedEngine::resetChunkGcBackfillCursor() {
    std::lock_guard<std::mutex> lkGuard(m_mtxChunkGcBackfill);
    m_strChunkGcBackfillCursor.clear();
}

// 消费逐代 pending 任务：全部目标副本确认后才提交完成。
//
// - 未启用块 GC v2 时直接返回 0，旧墓碑驱动路径是唯一消费方。
// - 未收齐确认就保留任务，不以超时或多数派代替全部副本确认。
// - 完成命令带完整任务值 CAS；任务已被别的线程完成时 apply 视为幂等成功。
// - 返回本轮完成的任务数。
int DistributedEngine::processPendingChunkGcV2(int nLimit) {
    if (m_meta == nullptr || m_store == nullptr) {
        return 0;
    }
    if (!m_meta->chunkGcV2Enabled()) {
        return 0;  // 未启用：历史墓碑驱动路径仍是唯一消费方
    }
    int nCompleted = 0;
    int nProcessed = 0;
    std::string strAfterKey;
    bool bScanDone = false;
    size_t nScanPages = 0;
    while (!bScanDone && (nLimit <= 0 || nProcessed < nLimit)) {
        if (++nScanPages > 1024) {
            Metrics::instance().increment("sp_chunk_gc_pending_query_failures_total");
            break;
        }
        const MetaState::ScanPage page = m_meta->scanChunkGcPendingFrom(strAfterKey, 256);
        if (page.m_bError) {
            // 读不到任务不等于没有积压：本轮不完成任何任务，由观测告警暴露。
            Metrics::instance().increment("sp_chunk_gc_pending_query_failures_total");
            return nCompleted;
        }
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
        strAfterKey = entry.m_strKey;
        if (nLimit > 0 && nProcessed >= nLimit) {
            break;
        }
        std::string strChunkId;
        uint64_t u64Generation = 0;
        if (!decodeChunkGcPendingKey(entry.m_strKey, strChunkId, u64Generation)) {
            continue;  // 键不属于本键族（前缀扫描的防御性判断）
        }
        const auto optTask = decodeChunkGcTaskValue(entry.m_strValue);
        if (!optTask.has_value()) {
            // 坏任务值：不猜副本集合、不猜代际，保留并由审计/告警处理。
            Metrics::instance().increment("sp_chunk_gc_pending_corrupt_total");
            continue;
        }
        ++nProcessed;
        // task_digest 只由完整 canonical 值计算，不掺入可变确认进度：
        // RPC 两侧与完成命令的 CAS 因此指向同一份不可变任务。
        const std::string strTaskDigest = chunkGcTaskDigest(entry.m_strValue);
        bool bAllConfirmed = true;
        std::vector<lineage_report_retire::ReplicaRetireOutcome> vOutcomes;
        vOutcomes.reserve(optTask->m_vReplicaNodes.size());
        for (const std::string &strNode : optTask->m_vReplicaNodes) {
            if (strNode == m_config.m_strNodeId) {
                // 本地副本与 RPC 接收端走同一个处理函数，判据只有一份。
                std::string strReason;
                const ChunkRetireOutcome eLocal = onRetireChunkGeneration(
                    strChunkId, u64Generation, strTaskDigest, strReason);
                if (!chunkRetireOutcomeIsConfirmed(eLocal)) {
                    bAllConfirmed = false;
                }
                lineage_report_retire::ReplicaRetireOutcome localOutcome;
                localOutcome.m_strReplica = strNode;
                localOutcome.m_u64Generation = u64Generation;
                localOutcome.m_eOutcome = eLocal;
                vOutcomes.push_back(std::move(localOutcome));
                continue;
            }
            if (m_upRpcTransport == nullptr) {
                // 无 RPC（未编译 gRPC 或未配置节点端点）：远端副本无法确认，任务保留。
                // 拿不到 RPC 不能当作已确认，否则远端副本会永久留在原地。
                bAllConfirmed = false;
                Metrics::instance().increment("sp_chunk_gc_retire_rpc_unavailable_total");
                continue;
            }
            std::string strReason;
            const ChunkRetireOutcome ePeer = m_upRpcTransport->retireChunkGeneration(
                strNode, strChunkId, u64Generation, strTaskDigest, &strReason);
            lineage_report_retire::ReplicaRetireOutcome peerOutcome;
            peerOutcome.m_strReplica = strNode;
            peerOutcome.m_u64Generation = u64Generation;
            peerOutcome.m_eOutcome = ePeer;
            vOutcomes.push_back(std::move(peerOutcome));
            if (!chunkRetireOutcomeIsConfirmed(ePeer)) {
                bAllConfirmed = false;
                if (strReason == kChunkRetireReasonRpcUnavailable) {
                    Metrics::instance().increment("sp_chunk_gc_retire_rpc_unavailable_total");
                }
            }
        }
        if (!bAllConfirmed) {
            // 未收齐确认：整代任务保持 pending（不以超时或多数派代替全部副本确认）。
            Metrics::instance().increment("sp_chunk_gc_pending_total");
            continue;
        }
        // 测试钩子：全部目标已确认、完成命令尚未提交时改写或替换任务，或换 Leader。
        // 用于验证完成 CAS 不匹配时保留任务，以及只命中完整值。
        if (m_fnChunkGcBeforeCompleteCommitForTest &&
            !m_fnChunkGcBeforeCompleteCommitForTest()) {
            // 模拟“全部确认已收齐、完成命令尚未进日志”（进程崩溃或换 Leader）：
            // 保留任务，下一轮由新 Leader 重新确认全部目标后再提交。
            continue;
        }
        // 收齐确认才提交完成：完整任务值 CAS。
        // 任务已被别的线程完成时 apply 把“任务不存在”视为幂等成功，不会误清另一代。
        // 报告 Blob 的 pending 必须先走 atomic owner RETIRED + pending CAS，不能由 generic
        // ack 先清 pending。
        bool bReportRetire = false;
        std::string strProjectId;
        std::string strBlobId;
        uint64_t u64OwnerGeneration = 0;
        try {
            const std::optional<std::string> optIdentity = m_meta->getGeneric(
                MetaState::cfMeta(),
                lineage_report_retire::retireByChunkKey(strChunkId, u64Generation));
            if (optIdentity.has_value()) {
                const Json jsIdentity = parseJsonStrict(*optIdentity, "retire identity");
                strProjectId = jsIdentity.value("project_id", std::string());
                strBlobId = jsIdentity.value("blob_id", std::string());
                u64OwnerGeneration =
                    jsIdentity.value("owner_generation", uint64_t{0});
                bReportRetire = !strBlobId.empty() && u64OwnerGeneration != 0;
            }
        } catch (const std::exception &) {
            continue;  // 读不到 identity 不猜，保留 pending
        }
        if (bReportRetire) {
            std::optional<std::string> optRetireRaw;
            std::optional<std::string> optOwnerRaw;
            try {
                optRetireRaw = m_meta->getGeneric(
                    MetaState::cfMeta(), lineage_report_retire::retireKey(strBlobId));
                optOwnerRaw = m_meta->getGeneric(
                    MetaState::cfMeta(), lineage_report_ownership::ownerKey(strBlobId));
            } catch (const std::exception &) {
                continue;
            }
            if (!optRetireRaw.has_value() || !optOwnerRaw.has_value()) {
                continue;
            }
            std::vector<Json> vJsOutcomes;
            vJsOutcomes.reserve(vOutcomes.size());
            for (const lineage_report_retire::ReplicaRetireOutcome &outcome : vOutcomes) {
                vJsOutcomes.push_back({{"replica", outcome.m_strReplica},
                                       {"generation", outcome.m_u64Generation},
                                       {"outcome", static_cast<int>(outcome.m_eOutcome)}});
            }
            // 内部维护提交：显式 internal principal，项目与命令一致；不经 HTTP
            // 授权上下文，apply 侧仍按 op 复核 lineage_auth。
            const auto optComplete = commitLineage(
                cmd::encodeLineageReportBlobRetireComplete(
                    strProjectId, strBlobId, strChunkId, u64Generation,
                    u64OwnerGeneration, *optRetireRaw, *optOwnerRaw, vJsOutcomes),
                lineage::makeAuth(strProjectId, lineage::kActorInternal, std::string(),
                                  std::string(), std::string(), 0, 0));
            if (!commitSucceeded(optComplete)) {
                continue;  // 保留 pending/owner RETIRING，下一轮重试
            }
            ++nCompleted;
            continue;
        }
        if (!commitSucceeded(commit(cmd::encodeCompleteChunkGcPending(
                strChunkId, u64Generation, entry.m_strValue, strTaskDigest)))) {
            continue;  // 提交失败/CAS 不匹配：保留任务，下一轮重试
        }
        Metrics::instance().increment("sp_chunks_gc_total");
        ++nCompleted;
        }
        if (!page.m_bTruncated || page.m_vEntries.empty()) {
            bScanDone = true;
        }
    }
    return nCompleted;
}

// ---- 权威块引用：统一定义与枚举 ----
//
// 当前被引用的块集合由三部分组成：对象记录内嵌的块列表、独立的
// object/<id>/chunk/<index> 记录、仍处于 OPEN 或 ASSEMBLING 的上传会话分片。
// GC 判据是补集，所有引用来源都要算进来。
//
// collectAuthoritativeChunkRefs 会在 apply（delete_chunks）内被调用：
// - 不得读本机时钟；到期与否只由已提交的状态决定。
// - 曾用 sessionExpired() 判定“到期即不再引用”，同一份日志在时钟不同的节点会算出不同
// 的引用集合，同一条命令出现 deleted=0 与 deleted=1，块元数据因此分叉。
// - 维护循环先把会话经 Raft 置 EXPIRED（expire_upload），其分片才不再算引用，
// 同一轮的 releaseChunks 才回收这些块。
// - 未提交的过期只让回收晚一轮，不会提前删掉活数据。
//
// “谁在引用某块”只有一份解码枚举规则：回填审计、点查门控失败时的兜底复核与 GC 兜底共用。
// 旧实现的审计只认已 COMMITTED 对象的内嵌引用，独立引用记录、未 purge 墓碑与会话分片
// 因此没有索引，点查一旦启用就会把这些块当孤儿删掉。

// 计算这条引用在索引键空间中的位置。
//
// - 会话来源写 session 键族，对象来源写 object 键族。
std::string DistributedEngine::AuthoritativeChunkRef::indexKey() const {
    if (m_strOwnerKind == kChunkRefOwnerSession) {
        return keyChunkRefSession(m_strChunkId, m_strProjectId, m_strUploadId, m_u32Index);
    }
    return keyChunkRefObject(m_strChunkId, m_strObjectId, m_u32Index);
}

// 解码 object/ 前缀下一条记录的块引用。
//
// - 键含 /chunk/ 视为独立引用记录，否则视为对象记录。
// - 解码失败返回 false 并写 strReason；调用方据此保留块、阻止回填完成。
// - 对象记录不要求已 COMMITTED：kCreating 与未 purge 的 kDeleted 同样在保护范围。
bool DistributedEngine::decodeObjectFamilyChunkRefs(const std::string &strKey,
                                                    const std::string &strValue,
                                                    std::vector<AuthoritativeChunkRef> &vOut,
                                                    std::string &strReason) const {
    vOut.clear();
    strReason.clear();
    // 键形态分派，与 metastate 的族判定同一依据：独立引用记录的键必含 "/chunk/"，
    // 对象记录的键在 ID 段之后即结束。
    if (strKey.find(kSepChunk) != std::string::npos) {
        std::string strObjectId;
        uint32_t u32Index = 0;
        if (!decodeObjectChunkKey(strKey, strObjectId, u32Index)) {
            strReason = "object_chunk_key_bad_layout";
            return false;
        }
        Json js;
        try {
            js = parseJsonStrict(strValue, "ChunkRef");
        } catch (const std::exception &) {
            // 解不出块 id 就无法证明这个位置没有引用：保留块并阻止回填完成。
            strReason = "object_chunk_value_unparsable";
            return false;
        }
        const std::string strChunkId = stringOrEmpty(js, "chunk_id");
        if (strChunkId.empty()) {
            strReason = "object_chunk_value_without_chunk_id";
            return false;
        }
        AuthoritativeChunkRef ref;
        ref.m_strChunkId = strChunkId;
        ref.m_strOwnerKind = kChunkRefOwnerObject;
        ref.m_strObjectId = strObjectId;
        // owner 序号以键为准：索引键的落点必须与扫描到的存储位置一致。
        // 值里的 index 只是副本。若它声称了另一个序号，说明记录本身可疑；
        // 按键写索引不会指向不存在的位置，也不会漏掉该位置上的引用。
        ref.m_u32Index = u32Index;
        vOut.push_back(std::move(ref));
        return true;
    }
    // 对象记录不要求已 COMMITTED：现存记录的块引用都是权威引用。
    // 装配中间阶段（kCreating）与未 purge 的墓碑（kDeleted）同样在保护范围；
    // 墓碑只表示待回收，在 purge_object 移除记录与索引之前，它的块必须继续算作引用。
    const std::optional<ObjectRecord> optRecord = MetaState::decodeObjectValue(strValue);
    if (!optRecord.has_value()) {
        strReason = "object_record_undecodable";
        return false;
    }
    std::string strObjectId = optRecord->m_strObjectId;
    if (strObjectId.empty()) {
        // 值里缺 object_id：退回键里的 ID，写入路径总是把两者写成同一个。
        static_cast<void>(decodeObjectKey(strKey, strObjectId));
    }
    if (strObjectId.empty()) {
        strReason = "object_record_without_object_id";
        return false;
    }
    for (const ChunkRef &ref : optRecord->m_vChunks) {
        if (ref.m_strChunkId.empty()) {
            continue;
        }
        AuthoritativeChunkRef out;
        out.m_strChunkId = ref.m_strChunkId;
        out.m_strOwnerKind = kChunkRefOwnerObject;
        out.m_strObjectId = strObjectId;
        out.m_u32Index = ref.m_u32Index;
        vOut.push_back(std::move(out));
    }
    return true;
}

// 解码一条上传会话记录持有的分片块引用。
//
// - 只把 OPEN 与 ASSEMBLING 会话算作引用来源，与 expire_upload 的清除规则一致。
// - 终态会话的分片索引在转终态的同批里已删除，再算引用会永久挡住块回收。
// - 读不出来返回 false：必须与“终态”区分，前者一律保留块。
bool DistributedEngine::decodeSessionChunkRefs(const std::string &strJson,
                                               std::vector<AuthoritativeChunkRef> &vOut,
                                               std::string &strReason) const {
    vOut.clear();
    strReason.clear();
    try {
        static_cast<void>(parseJsonStrict(strJson, "UploadState"));
    } catch (const std::exception &) {
        strReason = "upload_session_undecodable";
        return false;
    }
    const UploadState state = unpackUploadState(strJson);
    // 只有仍持有分片的会话是引用来源，与维护端 expire_upload / complete 的清除规则一致。
    // 终态会话的分片索引在转终态的同批里已删除，再算引用会永久挡住块回收。
    // 读不出来必须与终态分开：前者一律保留块。
    if (state.m_strState != "OPEN" && state.m_strState != "ASSEMBLING") {
        return true;
    }
    if (state.m_strProjectId.empty() || state.m_strUploadId.empty()) {
        strReason = "upload_session_without_owner";
        return false;
    }
    for (const UploadPartRecord &part : state.m_vParts) {
        if (part.m_strSha256.empty()) {
            continue;
        }
        AuthoritativeChunkRef out;
        out.m_strChunkId = part.m_strSha256;
        out.m_strOwnerKind = kChunkRefOwnerSession;
        out.m_strProjectId = state.m_strProjectId;
        out.m_strUploadId = state.m_strUploadId;
        out.m_u32Index = static_cast<uint32_t>(part.m_nNumber);
        vOut.push_back(std::move(out));
    }
    return true;
}

// 带缓存地解码一条记录的块 id 列表。
//
// - 缓存键为记录键，命中条件是原始值逐字节相同。
// - 缓存上限 64 MiB 与 32768 条；超限时整体清空，不逐条淘汰。
bool DistributedEngine::decodeAuthoritativeChunkIdsCached(
    const MetaState::RawEntry &entry, bool bObjectFamily,
    std::vector<std::string> &vChunkIds, std::string &strReason) {
    vChunkIds.clear();
    strReason.clear();
    {
        std::lock_guard<std::mutex> lkCache(m_mtxChunkRefDecodeCache);
        const auto iter = m_mapChunkRefDecodeCache.find(entry.m_strKey);
        if (iter != m_mapChunkRefDecodeCache.end() &&
            iter->second.m_strRawValue == entry.m_strValue) {
            vChunkIds = iter->second.m_vChunkIds;
            return true;
        }
    }
    // 不持缓存锁解码，防止维护扫描把 apply 阻塞在另一轮全量解析后面。
    Metrics::instance().increment("sp_chunkref_reference_decodes_total");
    std::vector<AuthoritativeChunkRef> vRefs;
    const bool bOk = bObjectFamily
        ? decodeObjectFamilyChunkRefs(entry.m_strKey, entry.m_strValue, vRefs, strReason)
        : decodeSessionChunkRefs(entry.m_strValue, vRefs, strReason);
    if (!bOk) return false;
    for (const AuthoritativeChunkRef &ref : vRefs) vChunkIds.push_back(ref.m_strChunkId);

    ChunkRefDecodeCacheEntry cached;
    cached.m_strRawValue = entry.m_strValue;
    cached.m_vChunkIds = vChunkIds;
    // 记录原始值、解码串、容器与节点开销；上限不随仓库规模增长。
    cached.m_nBytes = sizeof(cached) + 128 + entry.m_strKey.size() +
                     cached.m_strRawValue.capacity() +
                     cached.m_vChunkIds.capacity() * sizeof(std::string);
    for (const std::string &strId : cached.m_vChunkIds) cached.m_nBytes += strId.capacity();
    constexpr size_t kMaxCacheBytes = 64ULL << 20;
    constexpr size_t kMaxCacheEntries = 32768;
    if (cached.m_nBytes <= kMaxCacheBytes) {
        std::lock_guard<std::mutex> lkCache(m_mtxChunkRefDecodeCache);
        if (const auto iter = m_mapChunkRefDecodeCache.find(entry.m_strKey);
            iter != m_mapChunkRefDecodeCache.end()) {
            m_nChunkRefDecodeCacheBytes -= iter->second.m_nBytes;
            m_mapChunkRefDecodeCache.erase(iter);
        }
        if (m_nChunkRefDecodeCacheBytes + cached.m_nBytes > kMaxCacheBytes ||
            m_mapChunkRefDecodeCache.size() >= kMaxCacheEntries) {
            m_mapChunkRefDecodeCache.clear();
            m_nChunkRefDecodeCacheBytes = 0;
        }
        m_nChunkRefDecodeCacheBytes += cached.m_nBytes;
        m_mapChunkRefDecodeCache.emplace(entry.m_strKey, std::move(cached));
    }
    return true;
}

// 枚举全部权威块引用，写入 setReferenced。
//
// - 覆盖 object/ 前缀（对象记录与独立引用记录）与上传会话族。
// - 用带错误信号的全前缀扫描：读不到必须能与“没有记录”区分，否则会删掉仍被引用的数据。
// - 任一记录解码失败即返回 false 并写 strReason，调用方放弃本轮回收。
// - 审计路径不用本函数：它必须按键真分页，不得先全量成 vector 再截断。
bool DistributedEngine::collectAuthoritativeChunkRefs(std::set<std::string> &setReferenced,
                                                      std::string &strReason) {
    setReferenced.clear();
    strReason.clear();
    // GC 兜底是整集合判定，因此用带错误信号的全前缀扫描。
    // 读不到必须能与“没有记录”区分：当成“没有引用”就会删掉仍被引用的数据。
    // 审计路径不用本函数，它必须按键真分页。
    std::vector<MetaState::RawEntry> vEntries;
    if (!m_meta->scanGenericWithKeysChecked(MetaState::cfMeta(), std::string(kPrefixObject),
                                            vEntries)) {
        strReason = "object_family_scan_failed";
        return false;
    }
    for (const MetaState::RawEntry &entry : vEntries) {
        std::vector<std::string> vChunkIds;
        std::string strWhy;
        if (!decodeAuthoritativeChunkIdsCached(entry, true, vChunkIds, strWhy)) {
            strReason = strWhy;
            return false;
        }
        setReferenced.insert(vChunkIds.begin(), vChunkIds.end());
    }
    if (!m_meta->scanGenericWithKeysChecked(MetaState::cfMeta(),
                                            std::string(kPrefixUploadSession), vEntries)) {
        strReason = "session_scan_failed";
        return false;
    }
    for (const MetaState::RawEntry &entry : vEntries) {
        std::vector<std::string> vChunkIds;
        std::string strWhy;
        if (!decodeAuthoritativeChunkIdsCached(entry, false, vChunkIds, strWhy)) {
            strReason = strWhy;
            return false;
        }
        setReferenced.insert(vChunkIds.begin(), vChunkIds.end());
    }
    return true;
}

// 核对某个 owner 当前是否仍声明这条块引用。
//
// - 会话 owner 读会话记录，对象 owner 同时看独立引用记录与对象记录内嵌引用。
// - 两个来源取并集：一个来源缺失不能抵消另一个仍有效的引用。
// - 读不到或解不开时把 *pbOk 置 false 并返回 false，调用方不得据此判定为孤立。
bool DistributedEngine::ownerStillDeclaresChunkRef(
    const std::string &strOwnerKind, const std::string &strObjectId,
    const std::string &strProjectId, const std::string &strUploadId, uint32_t u32Index,
    const std::string &strChunkId, bool *pbOk) const {
    if (pbOk != nullptr) {
        *pbOk = true;
    }
    if (strOwnerKind == kChunkRefOwnerSession) {
        const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
        if (!optRaw.has_value()) {
            return false;  // 会话已被 purge：该索引键已成孤立
        }
        std::vector<AuthoritativeChunkRef> vRefs;
        std::string strWhy;
        if (!decodeSessionChunkRefs(*optRaw, vRefs, strWhy)) {
            if (pbOk != nullptr) {
                *pbOk = false;  // 读不出来：不得据此判定孤立，宁可漏删
            }
            return false;
        }
        for (const AuthoritativeChunkRef &ref : vRefs) {
            if (ref.m_u32Index == u32Index && ref.m_strChunkId == strChunkId) {
                return true;
            }
        }
        return false;
    }
    // 对象 owner：独立引用记录与对象记录内嵌引用都是权威来源，任一仍在声明即可。
    // 重叠来源取并集：一个来源缺失不能抵消另一个仍有效的引用。
    const std::string strRefKey = keyObjectChunk(strObjectId, u32Index);
    const auto optRefRaw = m_meta->getGeneric(MetaState::cfMeta(), strRefKey);
    if (optRefRaw.has_value()) {
        std::vector<AuthoritativeChunkRef> vRefs;
        std::string strWhy;
        if (!decodeObjectFamilyChunkRefs(strRefKey, *optRefRaw, vRefs, strWhy)) {
            if (pbOk != nullptr) {
                *pbOk = false;  // 坏记录：不能据此说没有引用
            }
            return false;
        }
        for (const AuthoritativeChunkRef &ref : vRefs) {
            if (ref.m_u32Index == u32Index && ref.m_strChunkId == strChunkId) {
                return true;
            }
        }
    }
    const auto optObject = m_meta->getObject(strObjectId);
    if (optObject.has_value()) {
        for (const ChunkRef &ref : optObject->m_vChunks) {
            if (ref.m_u32Index == u32Index && ref.m_strChunkId == strChunkId) {
                return true;
            }
        }
    }
    return false;
}

// 回收孤儿块与过期 trash，返回本轮处理数量。
//
// 块级 GC 兜底：移除既不被任何存活对象或块引用记录引用、也不属于仍 OPEN 的上传会话的
// 块元数据。覆盖两条泄漏路径：已提交 EXPIRED 的上传留下的分片块，以及墓碑版本回收后
// 残留的块。另回收 trash 中超过保留期的分代。
//
// - trash 回收是节点本地文件操作，不进 Raft，留在 Leader 门控之外：每个节点都会因 GC 的
// DeleteChunk RPC 往自己的 trash 放副本文件，只有本节点能清；一律门控会让 follower 的
// trash 永久堆积。
// - 其余部分提交 Raft 命令（delete_chunks / purge_chunk_gc），只在 Leader 上发起。
// 门控条件与会话过期扫描一致：每个节点都跑会让两个节点先后提交同一批块的回收，
// 踩中 apply 不幂等，lastApplied 停住后全集群不可写。
int DistributedEngine::reclaimOrphans(int nLimit) {
    std::lock_guard<std::mutex> lkOrphanScan(m_mtxOrphanScan);
    const int nTrash = m_store != nullptr
                           ? static_cast<int>(m_store->reclaimTrash(7 * 24 * 3600))
                           : 0;
    // 其余部分会提交 Raft 命令，只在 Leader 上发起，门控条件与会话过期扫描一致。
    // 旧实现每个节点都跑，两节点先后提交同一批块的回收，踩中 apply 不幂等后
    // lastApplied 停住、全集群不可写。
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        return nTrash;
    }
    // 先处理遗留的待回收意图，失败重试不依赖本轮是否又扫出孤儿块。
    // 启用块 GC v2 后只消费逐代 pending 任务；未迁移墓碑由回填接管，
    // 旧本地 purge 路径不再认领任何墓碑。
    const bool bChunkGcV2 = m_meta->chunkGcV2Enabled();
    // 先把存量墓碑分批回填成逐代任务，再消费任务。顺序反了会白跑一轮。
    // 两者都不依赖本地布尔：回填判据是墓碑的完整值 CAS，消费判据是 pending 任务。
    if (bChunkGcV2) {
        // 每轮有界（4 页 = 512 条墓碑）：本轮还要做引用枚举与删除，不能让回填占满整轮。
        // 未跑完的页由下一轮从游标继续；跑完则从头开始下一轮全量扫描。
        const ChunkGcBackfillReport backfillReport = backfillChunkGcPending(4);
        if (!backfillReport.m_bRan && backfillReport.m_strRefused == "version_gate") {
            // 对端能力不足：本轮不消费（任务补不齐时消费没有意义），把积压留给观测。
            return nTrash;
        }
    }
    int nRetried = bChunkGcV2 ? processPendingChunkGcV2(nLimit)
                              : processPendingChunkGc(nLimit);
    // CV47 bounded post-restart maintenance cursor：Phase A gate 后做 protection-only
    // legacy adoption；Phase B gate 后扫描 PURGED 候选并尝试一个 exact retire。
    // 两条都是 fixed-CV47 命令，cursor 与写入在 apply 内同批落盘。
    {
        // 全局扫描没有项目域：内部 principal 携带空 project_id，apply 侧只要求
        // 内部白名单与结构完整。
        bool bGateOk = true;
        if (lineage_report_blob::readReportBlobGate(*m_meta, &bGateOk) && bGateOk) {
            static_cast<void>(commitSucceeded(commitLineage(
                cmd::encodeLineageReportBlobAdoptScan(
                    lineage_report_adoption::kAdoptionPageLimit),
                lineage::makeAuth(std::string(), lineage::kActorInternal, std::string(),
                                  std::string(), std::string(), 0, 0))));
        }
        bool bRetireGateOk = true;
        if (lineage_report_retire::readReportBlobRetireGate(*m_meta, &bRetireGateOk) &&
            bRetireGateOk) {
            static_cast<void>(commitSucceeded(commitLineage(
                cmd::encodeLineageReportBlobRetireScan(16, epochMsNow()),
                lineage::makeAuth(std::string(), lineage::kActorInternal, std::string(),
                                  std::string(), std::string(), 0, 0))));
        }
    }
    // GC 兜底的引用集合来自统一枚举，读不到或解不开时放弃本轮孤儿回收。
    // 不完整集合当成“没有引用”会删掉仍被引用的块。
    std::set<std::string> setReferenced;
    std::string strRefScanReason;
    if (!collectAuthoritativeChunkRefs(setReferenced, strRefScanReason)) {
        logWarn("engine.chunkref_reference_scan_failed",
                {{"node_id", m_config.m_strNodeId}, {"reason", strRefScanReason}});
        Metrics::instance().increment("sp_chunkref_reference_scan_failed_total");
        return nTrash + nRetried;
    }
    // 扫描全部块元数据（chunks CF，键前缀 chunk/），回收无引用者。
    // 三道保护，任一缺失都可能误删仍被引用的数据：
    // - 只由该 PG 的副本持有者发起回收：块记录的副本集合由 PG 派生，非持有者本地没有
    // 文件也无法校验副本状态，由它删除等于在远端删掉无法验证的数据。
    // - 记录年龄宽限（created_at_ms）：装配中“块已写、对象未提交”期间该块无引用，
    // 而此窗口内非持有者本地本就没有文件可判断，只能用记录自带的时间。
    // - 本地文件年龄宽限：记录刚提交、本地文件仍在复制中。
    const int64_t i64GraceSeconds = std::max(1, m_config.m_nGcGraceSeconds);
    const int64_t i64GraceMs = i64GraceSeconds * 1000;
    const int64_t i64NowMs = epochMsNow();
    std::vector<std::string> vOrphans;
    const auto pageOrphans = m_meta->scanGenericWithKeysFrom(
        "chunks", "chunk/", m_strOrphanScanCursor, static_cast<size_t>(std::clamp(nLimit, 1, 512)));
    if (pageOrphans.m_bError) return nTrash + nRetried;
    for (const auto &entryOrphan : pageOrphans.m_vEntries) {
        m_strOrphanScanCursor = entryOrphan.m_strKey;
        const std::string &strChunkJson = entryOrphan.m_strValue;
        ChunkRecord chunk;
        try {
            Json js = parseJsonStrict(strChunkJson, "ChunkRecord");
            chunk.m_strChunkId = stringOrEmpty(js, "chunk_id");
            chunk.m_u32PgId = js.value("pg_id", 0U);
            chunk.m_u64Generation = js.value("generation", 0ULL);
            chunk.m_i64CreatedAtMs = js.value("created_at_ms", int64_t{0});
            chunk.m_vReplicaNodes = js.value("replica_nodes", std::vector<std::string>{});
        } catch (const std::exception &) {
            continue;
        }
        if (chunk.m_strChunkId.empty() || setReferenced.count(chunk.m_strChunkId) != 0) {
            continue;
        }
        // 保护 1：本节点必须是该 PG 的副本持有者。
        const auto &vReplicas = chunk.m_vReplicaNodes;
        if (std::find(vReplicas.begin(), vReplicas.end(), m_config.m_strNodeId) ==
            vReplicas.end()) {
            continue;
        }
        // 保护 2：记录年龄未知（升级前写入）或过新时都保守跳过。
        if (chunk.m_i64CreatedAtMs <= 0 ||
            i64NowMs - chunk.m_i64CreatedAtMs < i64GraceMs) {
            continue;
        }
        // 保护 3：本地文件很新（可能仍在复制）时跳过。
        const int64_t i64Age = m_store->chunkFileAgeSeconds(chunk.m_strChunkId);
        if (i64Age >= 0 && i64Age < i64GraceSeconds) {
            continue;
        }
        vOrphans.push_back(chunk.m_strChunkId);
        if (nLimit > 0 && static_cast<int>(vOrphans.size()) >= nLimit) {
            break;
        }
    }
    if (!pageOrphans.m_bTruncated) m_strOrphanScanCursor.clear();
    return nTrash + nRetried + releaseChunks(vOrphans);
}

namespace {
// 审计分页预算：键数、owner 数、累计读取字节与单条修复命令大小同时设界，取先命中者。
// 维护循环给的 nLimit 再被压上这些硬上界，保证单轮内存、IO 与 Raft 命令大小都与仓库
// 规模无关。
// 前瞻条数是 1：完全处理完的键无法从键本身推出后继键（按键猜后继会踩长度前缀里的
// '/'），因此多读一条来确定下一轮的含端起点。
constexpr size_t kChunkRefPageMaxKeys = 512;
constexpr uint64_t kChunkRefPageMaxBytes = 4ULL << 20;
constexpr size_t kChunkRefPageMaxOwners = 512;
constexpr size_t kChunkRefRepairMaxOwners = 256;
constexpr size_t kChunkRefPageLookahead = 1;
}  // namespace

// 执行一页块引用审计，返回本页补写的条数。
//
// - 按阶段推进本地游标，每轮只做一页；键数、owner 数、累计读取字节与单条修复命令大小
// 同时设界，取先命中者，因此单轮资源与仓库规模无关。
// - 修复经 Raft 提交成功后才推进游标；提交失败保留原游标，下一轮重试同一页。
// 未生效的补偿不能记成已扫过。
// - 大对象或大会话内部也能分段：owner 偏移随游标保存在内存里。
// - 读不到或解不开一律置 m_bSweepBlocked：保留块、阻止完成标记并报告原因。
int DistributedEngine::runChunkRefAuditPage(size_t nKeyBudget, size_t nOwnerBudget,
                                            size_t nRepairBudget, uint64_t u64Generation,
                                            bool *pbPhaseDone, bool *pbCursorAdvanced) {
    *pbPhaseDone = false;
    *pbCursorAdvanced = true;
    const ChunkRefAuditPhase ePhase = static_cast<ChunkRefAuditPhase>(m_auditCursor.m_u32Phase);
    std::string strCf;
    std::string strPrefix;
    switch (ePhase) {
        case ChunkRefAuditPhase::kStandaloneRefs:
        case ChunkRefAuditPhase::kObjectRecords:
            // 两族键共用 object/ 前缀：独立引用记录含 "/chunk/"，对象记录不含。
            // 各阶段只处理属于自己形态的键，键族与游标域因此是明确的。
            strCf = MetaState::cfMeta();
            strPrefix = std::string(kPrefixObject);
            break;
        case ChunkRefAuditPhase::kSessionParts:
            strCf = MetaState::cfMeta();
            strPrefix = std::string(kPrefixUploadSession);
            break;
        case ChunkRefAuditPhase::kIndexReconcile:
            strCf = MetaState::cfChunkRefs();
            strPrefix = std::string(kPrefixChunkRef);
            break;
        case ChunkRefAuditPhase::kDone:
        default:
            *pbPhaseDone = true;
            return 0;
    }
    // 含端起点为游标记录的键（空表示前缀头）；多读一条用于确定下一轮从哪里继续。
    // 完全处理完的键无法从键本身推出后继键，按键猜后继会踩长度前缀里的 '/'。
    const uint64_t u64ByteBudget = m_u64TestChunkRefPageMaxBytes > 0
                                       ? m_u64TestChunkRefPageMaxBytes
                                       : kChunkRefPageMaxBytes;
    const MetaState::BoundedScanResult page =
        m_meta->scanPrefixBounded(strCf, strPrefix, m_auditCursor.m_strResumeKey,
                                  nKeyBudget + kChunkRefPageLookahead, u64ByteBudget);
    if (!page.m_bOk) {
        m_auditCursor.m_bSweepBlocked = true;
        logWarn("engine.chunkref_audit_scan_failed",
                {{"node_id", m_config.m_strNodeId}, {"phase", static_cast<uint64_t>(ePhase)}});
        Metrics::instance().increment("sp_chunkref_audit_scan_failed_total");
        *pbCursorAdvanced = false;  // 读不到：保留原游标，下一轮重试同一页
        return 0;
    }
    std::vector<cmd::ChunkRefOwner> vRepair;
    std::set<std::string> setRepairKeys;  // 页内按规范索引键去重（重叠来源只补一次）
    size_t nOwnersUsed = 0;
    bool bStoppedMidKey = false;
    std::string strNextResumeKey;
    uint32_t u32NextOffset = 0;
    int nOrphans = 0;
    const size_t nEntriesToProcess =
        std::min(page.m_vEntries.size(), static_cast<size_t>(nKeyBudget));
    for (size_t i = 0; i < nEntriesToProcess; ++i) {
        const MetaState::RawEntry &entry = page.m_vEntries[i];
        if (ePhase == ChunkRefAuditPhase::kIndexReconcile) {
            // 索引核对：键解出 (chunk, owner, index)，再按 owner 反查该位置是否仍声明此引用。
            // 多余索引只诊断保留，它挡住的是删除，不阻塞完成。
            // 坏键可能藏着未知引用，必须保留并阻止完成。
            ChunkRefKeyParts parts;
            if (!decodeChunkRefKey(entry.m_strKey, parts)) {
                m_auditCursor.m_bSweepBlocked = true;
                logWarn("engine.chunkref_index_undecodable",
                        {{"node_id", m_config.m_strNodeId}, {"key", entry.m_strKey}});
                Metrics::instance().increment("sp_chunkref_undecodable_total");
                continue;
            }
            bool bCheckOk = true;
            const bool bDeclared = ownerStillDeclaresChunkRef(
                parts.m_strOwnerKind, parts.m_strObjectId, parts.m_strProjectId,
                parts.m_strUploadId, parts.m_u32Index, parts.m_strChunkId, &bCheckOk);
            if (!bCheckOk) {
                m_auditCursor.m_bSweepBlocked = true;  // 读不到：不得据此判定多余
                continue;
            }
            if (!bDeclared) {
                ++nOrphans;
                logWarn("engine.chunkref_orphan", {{"node_id", m_config.m_strNodeId},
                                                   {"chunk_id", parts.m_strChunkId},
                                                   {"key", entry.m_strKey}});
            }
            continue;
        }
        // 键形态过滤：object/ 前缀下两族共存，各阶段只认自己的形态。
        // 不匹配者视作已处理、零 owner，游标照常前进。
        const bool bIsStandaloneKey = entry.m_strKey.find(kSepChunk) != std::string::npos;
        if (ePhase == ChunkRefAuditPhase::kStandaloneRefs && !bIsStandaloneKey) {
            continue;
        }
        if (ePhase == ChunkRefAuditPhase::kObjectRecords && bIsStandaloneKey) {
            continue;
        }
        std::vector<AuthoritativeChunkRef> vRefs;
        std::string strWhy;
        const bool bDecoded = (ePhase == ChunkRefAuditPhase::kSessionParts)
                                  ? decodeSessionChunkRefs(entry.m_strValue, vRefs, strWhy)
                                  : decodeObjectFamilyChunkRefs(entry.m_strKey, entry.m_strValue,
                                                                vRefs, strWhy);
        if (!bDecoded) {
            m_auditCursor.m_bSweepBlocked = true;
            logWarn("engine.chunkref_undecodable", {{"node_id", m_config.m_strNodeId},
                                                    {"key", entry.m_strKey},
                                                    {"reason", strWhy}});
            Metrics::instance().increment("sp_chunkref_undecodable_total");
            continue;
        }
        // 续扫：只对本页第一条（游标停在的那条记录）跳过已处理的 owner。
        const uint32_t u32Start = (i == 0 && entry.m_strKey == m_auditCursor.m_strResumeKey)
                                      ? m_auditCursor.m_u32OwnerOffset
                                      : 0;
        for (size_t j = 0; j < vRefs.size(); ++j) {
            if (j < static_cast<size_t>(u32Start)) {
                continue;
            }
            if (nOwnersUsed >= nOwnerBudget || vRepair.size() >= nRepairBudget) {
                // 页预算先命中：停在该 owner 之前，下一轮从同一记录的同一偏移续扫。
                bStoppedMidKey = true;
                strNextResumeKey = entry.m_strKey;
                u32NextOffset = static_cast<uint32_t>(j);
                break;
            }
            ++nOwnersUsed;
            const AuthoritativeChunkRef &ref = vRefs[j];
            const std::string strIndexKey = ref.indexKey();
            if (!setRepairKeys.insert(strIndexKey).second) {
                continue;  // 页内重复（重叠来源）：只补一次
            }
            if (m_meta->getGeneric(MetaState::cfChunkRefs(), strIndexKey).has_value()) {
                continue;  // 已在：缺失优先补，多余一律不删
            }
            cmd::ChunkRefOwner owner;
            owner.m_strChunkId = ref.m_strChunkId;
            owner.m_strOwnerKind = ref.m_strOwnerKind;
            owner.m_strOwnerId = ref.m_strObjectId;
            owner.m_strProjectId = ref.m_strProjectId;
            owner.m_strUploadId = ref.m_strUploadId;
            owner.m_u32Index = ref.m_u32Index;
            vRepair.push_back(std::move(owner));
        }
        if (bStoppedMidKey) {
            break;
        }
    }
    if (!vRepair.empty()) {
        // 补偿命令按当前 schema 选择：
        // - v2 已启用：repair_chunk_refs_v2，带代次，apply 复核代次与预期主引用。
        // - 只有 v1 标记：repair_chunk_refs（cv=2 的旧命令），启用边界之后同样逐条复核
        // owner 是否仍声明该引用。
        // 两者写同一个索引键空间，差别只在这次补写属于哪一代。
        const std::string strRepairCmd =
            m_meta->chunkRefIndexV2Flag().m_bEnabled
                ? cmd::encodeRepairChunkRefsV2(u64Generation, vRepair)
                : cmd::encodeRepairChunkRefs(vRepair);
        const auto optPropose = commit(strRepairCmd);
        if (!commitSucceeded(optPropose)) {
            // 提交失败（门控拒绝或多数派不可达）：补偿未生效，游标保持原值，
            // 下一轮重扫同一页，不把未生效的补写记成已对账。
            logWarn("engine.chunkref_repair_commit_failed",
                    {{"node_id", m_config.m_strNodeId},
                     {"repaired", static_cast<uint64_t>(vRepair.size())}});
            *pbCursorAdvanced = false;
            return 0;
        }
        Metrics::instance().increment("sp_chunkref_repaired_total",
                                      static_cast<int64_t>(vRepair.size()));
        logInfo("engine.chunkref_audit_repair", {{"node_id", m_config.m_strNodeId},
                                                 {"repaired", static_cast<uint64_t>(vRepair.size())}});
    }
    if (nOrphans > 0) {
        Metrics::instance().increment("sp_chunkref_orphan_total", nOrphans);
    }
    // 推进游标，三种情形：停在页内某条记录的 owner 偏移；从多读的前瞻条目继续；前缀扫尽。
    if (bStoppedMidKey) {
        m_auditCursor.m_strResumeKey = strNextResumeKey;
        m_auditCursor.m_u32OwnerOffset = u32NextOffset;
    } else if (page.m_vEntries.size() > static_cast<size_t>(nKeyBudget)) {
        m_auditCursor.m_strResumeKey = page.m_vEntries[nKeyBudget].m_strKey;
        m_auditCursor.m_u32OwnerOffset = 0;
    } else if (page.m_bHasMore && !page.m_vEntries.empty()) {
        // 因累计字节上限停止（条目数未触顶）：最后一条之后还有键。
        // 必须做一次前瞻 Seek 拿到它的后继作为下一轮的含端起点：直接把最后一条当起点，
        // 会在单条记录本身超过字节预算时永远停在同一键上，游标不再前进。
        // 前瞻只按条目数设界（最多两条），与键数、字节预算无关，因此一定能拿到后继
        // 或确认已到末尾。
        const MetaState::BoundedScanResult nextPage = m_meta->scanPrefixBounded(
            strCf, strPrefix, page.m_vEntries.back().m_strKey, 2,
            std::numeric_limits<uint64_t>::max());
        if (!nextPage.m_bOk) {
            m_auditCursor.m_bSweepBlocked = true;
            logWarn("engine.chunkref_audit_scan_failed", {{"node_id", m_config.m_strNodeId},
                                                          {"phase", static_cast<uint64_t>(ePhase)},
                                                          {"stage", "lookahead"}});
            Metrics::instance().increment("sp_chunkref_audit_scan_failed_total");
            *pbCursorAdvanced = false;
            return static_cast<int>(vRepair.size());
        }
        if (nextPage.m_vEntries.size() >= 2) {
            m_auditCursor.m_strResumeKey = nextPage.m_vEntries[1].m_strKey;
            m_auditCursor.m_u32OwnerOffset = 0;
        } else {
            *pbPhaseDone = true;  // 最后一条就是前缀末键
        }
    } else {
        *pbPhaseDone = true;
    }
    return static_cast<int>(vRepair.size());
}

// 提交块引用索引回填完成标记。
//
// - v1 兼容字段只在真正扫完的证据下置位；点查门控不再信任它，旧 backfill_complete 不能
// 作为新 schema 完整性的证明。
// - v2 完成命令携带预期代次，apply 复核当前代次一致才置位，迟到的旧代次请求不能把新代次
// 标成完整。
// - 任一提交失败返回 false，调用方下一轮重试。
bool DistributedEngine::commitChunkRefBackfillComplete(uint64_t u64Generation) {
    bool bAllOk = true;
    // v1 兼容字段（旧命令与旧报表读它）只在同一份“真正扫完”的证据下置位。
    if (m_meta->chunkRefIndexEnabled() && !m_meta->chunkRefIndexBackfillComplete()) {
        if (commitSucceeded(commit(cmd::encodeSetChunkRefIndexEnabled(true, true)))) {
            logInfo("engine.chunkref_backfill_complete_v1", {{"node_id", m_config.m_strNodeId}});
        } else {
            bAllOk = false;
        }
    }
    const MetaState::ChunkRefIndexV2Flag flag = m_meta->chunkRefIndexV2Flag();
    if (flag.m_bEnabled && !flag.m_bBackfillComplete) {
        // 完成命令携带预期代次，apply 复核一致才置位：
        // 迟到的旧代次完成请求不能把新代次标成完整。
        if (commitSucceeded(commit(cmd::encodeCompleteChunkRefBackfillV2(u64Generation)))) {
            logInfo("engine.chunkref_backfill_complete",
                    {{"node_id", m_config.m_strNodeId}, {"generation", u64Generation}});
        } else {
            bAllOk = false;
        }
    }
    return bAllOk;
}

// 复位块引用审计游标。
void DistributedEngine::resetChunkRefAuditCursor() {
    m_auditCursor = ChunkRefAuditCursor();
}

// 推进一轮块引用索引审计，返回本轮补写的条数。
//
// - 本地游标不是复制状态，用互斥锁保证同一时刻只有一轮审计在推进它。
// - 与其他提交 Raft 命令的维护任务一致，只在 Leader 上跑；补偿写经 Raft 提交，多节点
// 各自提交会重复。nLimit<=0 表示本轮不做。
// - 换角色、换任期、换代次或重启都作废游标重扫：游标不代表已证实的覆盖。
// - 全部阶段在同一代次内扫完且未受阻才提交完成标记，受阻时保留块并报告原因。
int DistributedEngine::auditChunkRefs(int nLimit) {
    std::lock_guard<std::mutex> lkCursor(m_mtxAuditCursor);
    // 门控条件与 reclaimOrphans 一致。
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        // 角色变化：本地游标立即作废，它不是复制完成证据。
        resetChunkRefAuditCursor();
        return 0;
    }
    // 派生写规则未启用（v1/v2 都没有）：无索引可维护，也不做回填。
    // 标记未提交前所有版本的 apply 都不写索引键。
    if (!m_meta->chunkRefIndexWriteEnabled()) {
        resetChunkRefAuditCursor();
        return 0;
    }
    const uint64_t u64Generation = m_meta->chunkRefIndexV2Flag().m_u64Generation;
    const uint64_t u64Term = m_meta->term();
    const uint64_t u64Epoch = m_meta->restoreEpoch();
    // 游标复核：回填代次、Leader 任期、本地恢复代次任一变化即整条作废重扫。
    // 重启天然落到这里（游标只在内存）；安装快照会改写索引的权威内容，重启或换角色同理。
    if (!m_auditCursor.m_bValid || m_auditCursor.m_u64BackfillGeneration != u64Generation ||
        m_auditCursor.m_u64LeaderTerm != u64Term || m_auditCursor.m_u64RestoreEpoch != u64Epoch) {
        resetChunkRefAuditCursor();
        m_auditCursor.m_bValid = true;
        m_auditCursor.m_u64BackfillGeneration = u64Generation;
        m_auditCursor.m_u64LeaderTerm = u64Term;
        m_auditCursor.m_u64RestoreEpoch = u64Epoch;
    }
    // 本轮预算：nLimit 是维护循环给的上限，再压上硬上界（键数/owner 数/修复条数/字节）。
    const size_t nKeyBudget =
        std::min<size_t>(kChunkRefPageMaxKeys, static_cast<size_t>(nLimit));
    const size_t nOwnerBudget =
        std::min<size_t>(kChunkRefPageMaxOwners, static_cast<size_t>(nLimit));
    const size_t nRepairBudget =
        std::min<size_t>(kChunkRefRepairMaxOwners, static_cast<size_t>(nLimit));
    const uint32_t u32PhaseBeforePage = m_auditCursor.m_u32Phase;
    bool bPhaseDone = false;
    bool bCursorAdvanced = true;
    const int nRepaired = runChunkRefAuditPage(nKeyBudget, nOwnerBudget, nRepairBudget,
                                               u64Generation, &bPhaseDone, &bCursorAdvanced);
    if (!bCursorAdvanced || !bPhaseDone) {
        return nRepaired;
    }
    // 本阶段扫尽：推进到下一阶段（游标域随之切换）。
    m_auditCursor.m_u32Phase = u32PhaseBeforePage + 1;
    m_auditCursor.m_strResumeKey.clear();
    m_auditCursor.m_u32OwnerOffset = 0;
    if (m_auditCursor.m_u32Phase != static_cast<uint32_t>(ChunkRefAuditPhase::kDone)) {
        return nRepaired;
    }
    // 全部阶段在同一代次内扫完才置完成标记。受阻（读不到或解不开）时不得置位：
    // 无法解码的权威记录要保留块并报告原因，宁可继续全量复核。
    if (m_auditCursor.m_bSweepBlocked) {
        logWarn("engine.chunkref_backfill_blocked",
                {{"node_id", m_config.m_strNodeId}, {"generation", u64Generation}});
        Metrics::instance().increment("sp_chunkref_backfill_blocked_total");
    } else {
        static_cast<void>(commitChunkRefBackfillComplete(u64Generation));
    }
    // 无论是否置位都开启新的一轮扫描：完成之后继续按轮审计，缺失补写、多余诊断。
    resetChunkRefAuditCursor();
    m_auditCursor.m_bValid = true;
    m_auditCursor.m_u64BackfillGeneration = u64Generation;
    m_auditCursor.m_u64LeaderTerm = u64Term;
    m_auditCursor.m_u64RestoreEpoch = u64Epoch;
    return nRepaired;
}

// 回收窗口早已过期的登录失败记录，返回删除条数。
//
// - login-attempt 记录按 60 秒窗口计数，但记录本身不过期：任意用户名或来源都能在状态机
// 留下永久键，未认证请求还会放大复制日志。
// - 保留 1 小时宽限，远大于计数窗口，避免与进行中的尝试竞争。
// - 只在 Leader 上发起，删除经 Raft 提交，各节点一致推进，不本地直删。
int DistributedEngine::sweepLoginAttempts(int nLimit) {
    // 只在 Leader 上发起，且删除经 Raft 提交。
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        return 0;
    }
    constexpr int64_t kRetentionMs = 3600 * 1000;
    const int64_t i64Now = epochMsNow();
    std::vector<std::tuple<std::string, std::string, int64_t>> vExpired;
    for (const std::string &strJson :
         m_meta->scanGeneric(MetaState::cfMeta(), std::string(kPrefixLoginAttempt))) {
        if (static_cast<int>(vExpired.size()) >= nLimit) {
            break;
        }
        try {
            const Json js = parseJsonStrict(strJson, "LoginAttemptRecord");
            const std::string strDimension = stringOrEmpty(js, "dimension");
            const std::string strSubject = stringOrEmpty(js, "subject");
            const int64_t i64WindowStart = js.value("window_start_ms", int64_t{0});
            if (strDimension.empty() || strSubject.empty() || i64WindowStart <= 0) {
                continue;
            }
            if (i64Now - i64WindowStart < kRetentionMs) {
                continue;
            }
            // 记下扫描时看到的窗口起点：删除命令据此做 CAS，避免误删期间被刷新的记录。
            vExpired.emplace_back(strDimension, strSubject, i64WindowStart);
        } catch (const std::exception &) {
            continue;
        }
    }
    int nDeleted = 0;
    for (const auto &[strDimension, strSubject, i64WindowStart] : vExpired) {
        const auto optResult =
            commit(cmd::encodeDeleteLoginAttempt(strDimension, strSubject, i64WindowStart));
        if (!optResult.has_value()) {
            continue;
        }
        try {
            if (parseJsonStrict(*optResult, "delete_login_attempt").value("ok", false)) {
                ++nDeleted;
            }
        } catch (const std::exception &) {
            continue;
        }
    }
    return nDeleted;
}

// 按阈值触发一次自动快照。
//
// - 维护线程每轮调用；阈值与最小间隔见 Config。
// - 落后节点的追赶由复制循环按 nextIndex 转 InstallSnapshot，不经过本函数。
// - m_raft 为空时返回 false。
bool DistributedEngine::maybeSnapshot() {
    if (m_raft == nullptr) {
        return false;
    }
    return m_raft->maybeSnapshot();
}
// 在后台线程投递一轮装配恢复，不等待结果。
//
// - 上一轮仍在运行时直接返回，维护线程继续处理其它任务。
// - 前一轮线程即使已结束也要 join 回收资源后才投递下一轮。
// - 投递失败时复位运行标志并把异常抛给调用方。
void DistributedEngine::recoverAssembling(int nLimit) {
    if (nLimit <= 0 || !m_bRunning.load()) {
        return;
    }
    bool bExpected = false;
    if (!m_bAssemblyRecoveryRunning.compare_exchange_strong(bExpected, true)) {
        return;  // 上一轮仍在装配：维护线程继续处理其它任务。
    }
    // 前一轮可能已经结束但 std::thread 仍可 join；回收其线程资源后再投递下一轮。
    if (m_threadAssemblyRecovery.joinable()) {
        m_threadAssemblyRecovery.join();
    }
    try {
        m_threadAssemblyRecovery = std::thread([this, nLimit] {
            try {
                recoverAssemblingBatch(nLimit);
            } catch (const std::exception &errorException) {
                logWarn("engine.assembly_recovery_failed",
                        {{"node_id", m_config.m_strNodeId}, {"error", errorException.what()}});
            } catch (...) {
                logWarn("engine.assembly_recovery_failed",
                        {{"node_id", m_config.m_strNodeId}, {"error", "unknown"}});
            }
            m_bAssemblyRecoveryRunning.store(false);
        });
    } catch (...) {
        m_bAssemblyRecoveryRunning.store(false);
        throw;
    }
}

// 等待后台装配恢复线程结束，仅测试使用。
void DistributedEngine::waitAssemblyRecoveryForTest() {
    if (m_threadAssemblyRecovery.joinable()) {
        m_threadAssemblyRecovery.join();
    }
}

// 接管租约已失效、总期限未到的装配会话，自己把装配做完。
//
// - 上一位装配者崩溃或失联后会话停在 ASSEMBLING，租约到期后没有客户端会再推进它。
// - 以 expected_epoch CAS 接管：同根重启后要求有限时间内恢复并返回同一 Blob。
// - 只在 Leader 上跑；游标跨轮推进，不会永远卡在队头；每轮接管数受 nLimit 限制。
// - 未启用可续传装配时直接返回，边界之前没有所有权语义，接管会与旧路径争抢。
void DistributedEngine::recoverAssemblingBatch(int nLimit) {
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        return;
    }
    if (!m_meta->resumableUploadAssemblyEnabled()) {
        return;  // 边界之前没有所有权语义：接管会与仍在跑旧路径的装配者抢
    }
    const int64_t i64NowMs = epochMsNow();
    const std::string strOwner = assemblyOwnerToken();
    std::string strAfter;
    {
        std::lock_guard<std::mutex> lkScan(m_mtxAssemblyScan);
        strAfter = m_strAssemblyScanCursor;
    }
    int nRecovered = 0;
    std::string strNextCursor = strAfter;
    std::vector<UploadState> vCandidates;
    std::string strPageAfter = strAfter;
    bool bScanComplete = false;
    size_t nScanPages = 0;
    while (!bScanComplete && static_cast<int>(vCandidates.size()) < nLimit) {
        if (!m_bRunning.load()) {
            return;
        }
        if (++nScanPages > 1024) {
            logWarn("engine.assembly_scan_budget_exhausted",
                    {{"node_id", m_config.m_strNodeId}});
            return;
        }
        const MetaState::ScanPage page = m_meta->scanUploadSessionsFrom(strPageAfter, 256);
        if (page.m_bError) {
            logWarn("engine.assembly_scan_failed", {{"node_id", m_config.m_strNodeId}});
            return;
        }
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            UploadState state = unpackUploadState(entry.m_strValue);
            if (state.m_strUploadId.empty() || state.m_strState != "ASSEMBLING") {
                continue;
            }
            // 租约仍有效：别的装配者还在跑，不接管。这是“不重复装配”的判据。
            if (state.m_i64AssemblyLeaseExpiresMs > i64NowMs) {
                continue;
            }
            vCandidates.push_back(state);
            strNextCursor = entry.m_strKey;
            if (static_cast<int>(vCandidates.size()) >= nLimit) {
                break;
            }
        }
        if (!page.m_bTruncated || page.m_vEntries.empty()) {
            bScanComplete = true;
        } else {
            strPageAfter = page.m_vEntries.back().m_strKey;
        }
    }
    if (vCandidates.empty() && !strAfter.empty()) {
        // 游标之后没有候选：回绕到从头再扫一轮（下一轮从队头开始）。
        {
            std::lock_guard<std::mutex> lkScan(m_mtxAssemblyScan);
            m_strAssemblyScanCursor.clear();
        }
        return;
    }
    for (const UploadState &state : vCandidates) {
        if (!m_bRunning.load()) {
            break;
        }
        if (!m_raft->isLeader()) {
            break;  // 中途失去领导权：立即停手，交给新 Leader
        }
        // 先判已提交且匹配的对象：只补完成，不把完成状态丢失的上传判成过期。
        std::string strWhy;
        if (uploadObjectMatches(state, strWhy)) {
            const auto optDone = proposeCompleteAssembly(state, state.m_u64AssemblyEpoch, strOwner);
            if (optDone.has_value() && optDone->value("ok", false)) {
                Metrics::instance().increment("sp_upload_assembly_recovered_total");
                ++nRecovered;
            }
            continue;
        }
        // 以 expected_epoch CAS 接管：租约已失效才走到这里。
        // claim 判定超过总期限时会在 apply 内置 EXPIRED 并返回 upload_expired，无需额外处理。
        const auto optClaim = proposeClaimAssembly(state, state.m_u64AssemblyEpoch, strOwner);
        if (!optClaim.has_value() || !optClaim->value("ok", false)) {
            continue;
        }
        const Json jsClaimed = optClaim->value("response", Json::object());
        if (jsClaimed.value("state", std::string()) == "COMPLETE") {
            ++nRecovered;
            continue;
        }
        const uint64_t u64Epoch = jsClaimed.value("epoch", uint64_t{0});
        if (finishAssembly(state.m_strProjectId, state, u64Epoch, strOwner).m_nStatus == 200) {
            Metrics::instance().increment("sp_upload_assembly_recovered_total");
            ++nRecovered;
        }
        // 失败（分片暂不可读或未达多数派）：本代停止，租约到期后下一轮再接管。
        // 超过总期限时由 claim 的 apply 置 EXPIRED。
    }
    if (nRecovered > 0) {
        logInfo("engine.assembly_recovered",
                {{"node_id", m_config.m_strNodeId}, {"count", nRecovered}});
    }
    {
        std::lock_guard<std::mutex> lkScan(m_mtxAssemblyScan);
        m_strAssemblyScanCursor = strNextCursor;
    }
}

// 有界提交 AI 任务到期命令（cv27 ai_task_expire_v1）。
//
// - 只在 Leader 上发起；命令经 Raft 提交，apply 仍由既有 expireAiTask 做 revision/deadline
//   CAS、成功后同批释放 pin。本函数不重试、不发网络、不创建新 op。
// - 每轮最多处理一个激活项目（含 disabled），任务扫描单页；项目未扫尽时下一轮继续同一
//   项目，扫尽后沿激活记录游标推进。激活与任务游标都只是内存态字符串，不累积候选列表。
// - 失去领导权或提交返回空立即停手，不推进游标；下一轮从同一页重试（已 EXPIRED 记录会被
//   扫描器跳过）。
int DistributedEngine::expireAiTasks(int nLimit) {
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        return 0;
    }
    std::string strActivationAfter;
    std::string strActivationKey;
    std::string strProjectId;
    std::string strTaskAfter;
    {
        std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
        strActivationAfter = m_strAiTaskExpireActivationAfterKey;
        strActivationKey = m_strAiTaskExpireActivationKey;
        strProjectId = m_strAiTaskExpireProjectId;
        strTaskAfter = m_strAiTaskExpireTaskAfterKey;
    }
    if (strProjectId.empty()) {
        // 单条激活记录一页；扫完标注再扫独立 QC 授权（包括停用记录）。使用 QC
        // 前缀本身作为切换阶段的游标哨兵，不需要新增持久化状态。
        const bool bQc = strActivationAfter.starts_with(ai::kAiProjectActivationQcPrefix);
        const auto ePurpose = bQc ? ai::AiProjectActivationPurpose::kQc
                                  : ai::AiProjectActivationPurpose::kAnnotation;
        const std::string strAfter = strActivationAfter == ai::kAiProjectActivationQcPrefix
                                         ? std::string() : strActivationAfter;
        const ai::AiProjectActivationPage page =
            ai::listAiProjectActivations(*m_meta, strAfter, 1, ePurpose,
                                         /*bAllowQcEpisode=*/bQc);
        if (!page.m_bOk) {
            logWarn("engine.ai_task_expire_activation_scan_failed",
                    {{"node_id", m_config.m_strNodeId}});
            return 0;
        }
        if (page.m_vEntries.empty()) {
            std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
            m_strAiTaskExpireActivationAfterKey =
                bQc ? std::string() : ai::kAiProjectActivationQcPrefix;
            m_strAiTaskExpireActivationKey.clear();
            m_strAiTaskExpireProjectId.clear();
            m_strAiTaskExpireTaskAfterKey.clear();
            return 0;
        }
        const ai::AiProjectActivationSummary &activation = page.m_vEntries.front();
        if (!activation.m_bValid || activation.m_strProjectId.empty()) {
            // 损坏/不可解码的激活记录不阻塞后续项目：跳过它并推进激活游标。
            std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
            m_strAiTaskExpireActivationAfterKey = activation.m_strKey;
            m_strAiTaskExpireActivationKey.clear();
            m_strAiTaskExpireProjectId.clear();
            m_strAiTaskExpireTaskAfterKey.clear();
            return 0;
        }
        strActivationKey = activation.m_strKey;
        strProjectId = activation.m_strProjectId;
        strTaskAfter.clear();
        {
            std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
            m_strAiTaskExpireActivationKey = strActivationKey;
            m_strAiTaskExpireProjectId = strProjectId;
            m_strAiTaskExpireTaskAfterKey.clear();
        }
    }

    ai::MetaStateAiTaskStoreIo io(*m_meta);
    ai::AiTaskExpireScanRequest request;
    request.m_strProjectId = strProjectId;
    request.m_strAfterKey = strTaskAfter;
    request.m_nMaxRows =
        std::min<size_t>(ai::kAiTaskExpireScanMaxRows, static_cast<size_t>(nLimit));
    request.m_u64MaxBytes = ai::kAiTaskExpireScanMaxBytes;
    request.m_i64NowMs = epochMsNow();
    const ai::AiTaskExpireScanResult scan = ai::scanAiTaskExpireCandidates(io, request);
    if (scan.m_eStatus != ai::AiTaskExpireScanStatus::kOk) {
        logWarn("engine.ai_task_expire_scan_failed",
                {{"node_id", m_config.m_strNodeId},
                 {"project_id", strProjectId},
                 {"code", scan.m_strCode}});
        if (scan.m_eStatus == ai::AiTaskExpireScanStatus::kCorruptRecord ||
            scan.m_eStatus == ai::AiTaskExpireScanStatus::kByteLimitExceeded) {
            // 损坏/超大记录不会自愈：跳到下一激活项目，避免永久卡住整个清扫器。
            std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
            m_strAiTaskExpireActivationAfterKey = strActivationKey;
            m_strAiTaskExpireActivationKey.clear();
            m_strAiTaskExpireProjectId.clear();
            m_strAiTaskExpireTaskAfterKey.clear();
        }
        return 0;
    }

    int nAttempted = 0;
    bool bStopped = false;
    for (const ai::AiTaskExpireCommand &command : scan.m_vCandidates) {
        if (nAttempted >= nLimit) break;
        if (!m_raft->isLeader()) {
            bStopped = true;
            break;
        }
        const Json jsCommand = {{"op", cmd::kAiTaskExpireV1},
                                {"cv", cmd::kAiOpenAiCommandVersion},
                                {"project_id", command.m_strProjectId},
                                {"task_id", command.m_strTaskId},
                                {"expected_revision", command.m_u64ExpectedRevision},
                                {"deadline_ms", command.m_i64DeadlineMs},
                                {"now_ms", command.m_i64NowMs}};
        if (!commit(dumpJson(jsCommand)).has_value()) {
            bStopped = true;
            break;
        }
        ++nAttempted;
    }
    if (bStopped) {
        return nAttempted;
    }
    if (scan.m_bHasMore) {
        std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
        m_strAiTaskExpireTaskAfterKey = scan.m_strNextCursor;
        return nAttempted;
    }
    // 当前项目扫尽：激活游标排他推进到本项目记录，下一轮取下一个项目。
    std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
    m_strAiTaskExpireActivationAfterKey = strActivationKey;
    m_strAiTaskExpireActivationKey.clear();
    m_strAiTaskExpireProjectId.clear();
    m_strAiTaskExpireTaskAfterKey.clear();
    return nAttempted;
}

// 把过期的上传会话置 EXPIRED 并回收其分片，返回过期会话数。
//
// - OPEN 按 expires_at 到期，ASSEMBLING 按 assembling_started_ms + ASSEMBLING_TTL 到期；
// 这里只是 Leader 侧预判，裁决在 apply 内以命令携带的 now_ms 与 ttl 复核。
// - COMPLETE / EXPIRED 跳过；装配仍持有有效租约的会话本轮不判过期。
// - 不做过期回收则分片数据、块元数据与会话记录永不释放，getUpload 的 410 分支也走不到。
// - 会提交 Raft 命令（expire_upload / delete_chunks），只在 Leader 上发起。
// 每个节点都跑会让两节点先后提交同一会话的过期与同一批块的回收。
void DistributedEngine::expireStaleUploads(int nLimit) {
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        return;
    }
    const std::string strNow = nowRfc3339();
    const int64_t i64NowMs = epochMsNow();
    const int64_t i64AssemblingTtlMs = assemblyTtlMs();
    int nExpired = 0;
    std::string strAfter;
    bool bDone = false;
    size_t nScanPages = 0;
    while (!bDone && nExpired < nLimit) {
        if (++nScanPages > 1024) {
            logWarn("engine.upload_expiry_scan_budget_exhausted",
                    {{"node_id", m_config.m_strNodeId}});
            return;
        }
        const MetaState::ScanPage page = m_meta->scanUploadSessionsFrom(strAfter, 256);
        if (page.m_bError) {
            logWarn("engine.upload_expiry_scan_failed", {{"node_id", m_config.m_strNodeId}});
            return;
        }
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            strAfter = entry.m_strKey;
            UploadState state = unpackUploadState(entry.m_strValue);
        if (state.m_strUploadId.empty()) {
            continue;
        }
        // 到期判定：OPEN 看 expires_at，ASSEMBLING 看起点 + TTL；COMPLETE 与 EXPIRED 跳过。
        const bool bOpenExpired = state.m_strState == "OPEN" && sessionExpired(state);
        // 装配仍持有有效租约：还有装配者在推进它，本轮不判过期。
        // 否则会在总期限边界上把正常装配直接切掉。
        const bool bLeaseActive =
            state.m_i64AssemblyLeaseExpiresMs > 0 && state.m_i64AssemblyLeaseExpiresMs > i64NowMs;
        const bool bAssemblingExpired =
            state.m_strState == "ASSEMBLING" && !bLeaseActive && assemblingExpired(state);
        if (!bOpenExpired && !bAssemblingExpired) {
            continue;
        }
        std::vector<std::string> vChunkIds;
        for (const UploadPartRecord &part : state.m_vParts) {
            vChunkIds.push_back(part.m_strSha256);
        }
        // 条件过期：apply 以状态机当前会话复核。
        // 不能用 persistUploadState 整份覆盖：会话可能刚被并发写入新分片或已完成，
        // 覆盖会丢进度或把 COMPLETE 改回 EXPIRED。
        // now_ms 与 ttl 随命令携带，apply 不读时钟与配置。
        if (!commitSucceeded(commit(cmd::encodeExpireUpload(
                state.m_strUploadId, state.m_strProjectId, strNow, i64NowMs,
                i64AssemblingTtlMs)))) {
            continue;  // 多数派不可用或状态已变：本轮跳过，下轮重试
        }
        // 会话已过期：分片块不再可能被合并，回收无引用者。
        // 已提交的装配块由 reclaimOrphans 回收，过期 apply 已清除其引用记录。
        (void)releaseChunks(vChunkIds);
        Metrics::instance().increment("sp_uploads_expired_total");
        ++nExpired;
        if (nLimit > 0 && nExpired >= nLimit) {
            break;
        }
        }
        if (!page.m_bTruncated || page.m_vEntries.empty()) {
            bDone = true;
        }
    }
}
// 清理陈旧的 staging 子目录。
//
// - 只删 mtime 早于最大请求时长（RECEIVE_TIMEOUT_SECONDS）的目录，不能无差别删除：
// staging 目录名是 requestId（upload_id 或 object_id），正在进行的分片写入把它当临时目录，
// 写入途中 remove_all 会让随后的原子 rename 因 ENOENT 失败，表现为随机的 500 分片落盘
// 失败。
// - 在途写入的目录总是新近修改的，不会落在阈值之外。
// - 读取 mtime 失败或删除失败都只记日志与计数，下一轮重试。
// - nLimit 未使用，每轮遍历整个 staging 目录。
void DistributedEngine::cleanupTemporaryDirs(int nLimit) {
    (void)nLimit;
    const fs::path pathStaging = m_config.m_pathRoot / "staging";
    if (!fs::exists(pathStaging)) {
        return;
    }
    const auto tpNow = std::filesystem::file_time_type::clock::now();
    const auto tpCutoff =
        tpNow - std::chrono::seconds(std::max(60, m_config.m_nReceiveTimeoutSeconds));
    for (const auto &entryDir : fs::directory_iterator(pathStaging)) {
        std::error_code ecTime;
        const auto tpMtime = fs::last_write_time(entryDir.path(), ecTime);
        if (ecTime || tpMtime > tpCutoff) {
            continue;  // 读取失败或仍在时限内：保守跳过，留待下一轮
        }
        std::error_code ecError;
        fs::remove_all(entryDir.path(), ecError);
        if (ecError) {
            Metrics::instance().increment("sp_blobs_reclaim_failed_total");
            logWarn("engine.tmp_cleanup_failed",
                    {{"path", entryDir.path().string()}, {"error", ecError.message()}});
        }
    }
}

// 周期 scrub 线程主体。
//
// - 与维护主循环分离，避免整块 SHA 校验阻塞 tick 与 GC。
// - 按 chunk_id 分页扫描本地块目录，游标只在内存，重启从头开始；每块强制完整校验。
// - 只隔离摘要不符的真损坏副本，并从健康副本重建；不在本地推进副本元数据。
// - 按 SCRUB_BANDWIDTH 独立限速；单轮失败只记日志，不终止线程。
// - 扫描周期沿用维护节奏 EXPIRE_SWEEP_SECONDS，生产默认 300 s；测试设成秒级时清扫也在
// 同一窗口内生效。
void DistributedEngine::scrubLoop() {
    const int64_t i64PeriodMs =
        static_cast<int64_t>(std::max(1, m_config.m_nExpireSweepSeconds)) * 1000;
    int64_t i64NextScanMs = i64PeriodMs;  // 启动后先等一个周期，避免与启动自检争 IO
    int64_t i64ElapsedMs = 0;
    while (m_bRunning.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        i64ElapsedMs += 100;
        if (i64ElapsedMs < i64NextScanMs) {
            continue;
        }
        i64NextScanMs = i64ElapsedMs + i64PeriodMs;
        try {
            scrubLocalChunks(kScrubPageEntries);
        } catch (const std::exception &errorException) {
            // 巡检是尽力而为的本地维护：单轮失败不得终止线程或进程。
            logWarn("engine.scrub_failed", {{"error", errorException.what()}});
        }
    }
}

// 校验本地块并隔离损坏副本，返回本轮检查的块数。
//
// - 游标读写持锁，后台线程与测试的同步驱动不会产生数据竞争。
// - 游标是内存值，无论成败都前进，避免卡在同一块上。
// - kOk、kNotFound 与 kIoError 都不隔离：只有摘要不符才是真损坏。
size_t DistributedEngine::scrubLocalChunks(size_t nMax) {
    if (m_store == nullptr || m_meta == nullptr) {
        return 0;
    }
    // 游标读写持锁：后台 scrub 线程与测试的同步驱动不会产生数据竞争。
    std::string strAfter;
    {
        std::lock_guard<std::mutex> lkCursor(m_mtxScrubCursor);
        strAfter = m_strScrubAfterChunkId;
    }
    const ChunkStore::LocalChunkPage page = m_store->scanLocalChunkIdsFrom(strAfter, nMax);
    size_t nChecked = 0;
    for (const std::string &strChunkId : page.m_vChunkIds) {
        if (!m_bRunning.load()) {
            break;  // 停机中：本页到此为止，不推进游标（下轮从头重试未完成部分）
        }
        {
            std::lock_guard<std::mutex> lkCursor(m_mtxScrubCursor);
            m_strScrubAfterChunkId = strChunkId;  // 内存游标：无论成败都前进，避免卡同一块
        }
        // 限速：整块读取按段（≤1 MiB）预取代币，不在锁内长时间等待。
        const auto fnTake = [this](uint64_t u64Bytes) {
            if (m_upScrubLimiter != nullptr) {
                m_upScrubLimiter->take(u64Bytes);
            }
        };
        const ChunkOpenStatus eStatus = m_store->verifyChunkForcedResult(strChunkId, fnTake);
        ++nChecked;
        if (eStatus == ChunkOpenStatus::kOk || eStatus == ChunkOpenStatus::kNotFound ||
            eStatus == ChunkOpenStatus::kIoError) {
            // 完好、已被回收或瞬时 IO 故障都不隔离，只有摘要不符才是真损坏。
            if (eStatus == ChunkOpenStatus::kIoError) {
                Metrics::instance().increment("sp_chunks_read_io_error_total");
            }
            continue;
        }
        // 真损坏：隔离本地副本，读路径与修复随后从健康副本重建。
        logWarn("engine.scrub_corrupt",
                {{"node_id", m_config.m_strNodeId}, {"chunk_id", strChunkId}});
        if (m_store->quarantineChunk(strChunkId)) {
            Metrics::instance().increment("sp_chunks_scrub_corrupt_total");
        }
    }
    if (!page.m_bTruncated) {
        std::lock_guard<std::mutex> lkCursor(m_mtxScrubCursor);
        m_strScrubAfterChunkId.clear();  // 一轮扫完：下轮从头开始
    }
    return nChecked;
}

// 为缺失或长度不符的本地副本发起修复，返回本轮修复的块数。
//
// - 每个节点只修自己持有的副本，向 Leader 领取持久化任务后执行可续传传输。
// - 副本归属以 ChunkRecord 的持久化 pg_id 为准：对象的 PG 只是派生值，chunk_id 全局复用
// 时会落在别的 PG 上；记录缺失时跳过，避免向错误的 PG 索取而制造游离副本。
// - 巡检只做存在性与长度检查，整块 SHA 交给独立 scrub 线程：整块哈希会让 256 MiB 块把
// 维护主循环连同 GC 与快照检查一起拖住。
// - 单节点（无 RPC 或无 ChunkStore）直接返回 0。
int DistributedEngine::repairMissingReplicas(int nLimit) {
    // 自动 Placement 先推进规划/启动；随后复用同一迁移 worker。budget=0 时是常数级早退。
    advanceAutoPlacement();
    advancePlacementMigration(std::min(nLimit, 32));
    // 每个节点发现自己的缺失副本，向 Leader 领取持久化任务后执行可续传传输。
    // 目标副本以 ChunkRecord 为准，不能以尚未切换的 Placement 推导迁移中归属。
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0) {
        return 0;
    }
    if (m_upRpcTransport == nullptr || m_store == nullptr) {
        return 0;  // 单节点：无副本可修
    }
    int nRepaired = 0;
    std::string strAfterObject;
    bool bScanDone = false;
    size_t nScanPages = 0;
    while (!bScanDone) {
        if (++nScanPages > 1024) {
            logWarn("engine.repair_object_scan_budget_exhausted",
                    {{"node_id", m_config.m_strNodeId}});
            break;
        }
        const MetaState::ScanPage page =
            m_meta->scanGenericWithKeysFrom(MetaState::cfMeta(), "object/", strAfterObject, 256);
        if (page.m_bError) {
            logWarn("engine.repair_object_scan_failed", {{"node_id", m_config.m_strNodeId}});
            break;
        }
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            strAfterObject = entry.m_strKey;
            const auto optRecord = MetaState::decodeObjectValue(entry.m_strValue);
            if (!optRecord.has_value()) {
                continue;
            }
            const ObjectRecord &record = *optRecord;
            if (record.m_eState != ObjectState::kCommitted) {
                continue;
            }
            // 块副本归属以 ChunkRecord 的持久化 pg_id 为准：对象的 PG 只是派生值，
            // chunk_id 全局复用时会落在别的 PG 上；记录缺失时保守跳过，避免向错误
            // 的 PG 索取而制造游离副本。
            for (const ChunkRef &ref : record.m_vChunks) {
                const auto optChunk = m_meta->getChunk(ref.m_strChunkId);
                if (!optChunk.has_value()) {
                    logWarn("engine.repair_chunk_record_missing",
                            {{"node_id", m_config.m_strNodeId}, {"chunk_id", ref.m_strChunkId}});
                    continue;
                }
                const auto &vReplicas = optChunk->m_vReplicaNodes;
                // 本节点不是该 PG 的副本持有者：不负责修复。
                if (std::find(vReplicas.begin(), vReplicas.end(), m_config.m_strNodeId) ==
                    vReplicas.end()) {
                    continue;
                }
                // 巡检只做存在性与长度检查，整块 SHA 交给 scrub 线程。
                // 此前每轮对每个本地块做整块哈希，256 MiB 块会把维护主循环拖住。
                const uint64_t u64Local = m_store->chunkLength(ref.m_strChunkId);
                if (u64Local == ref.m_u64Length) {
                    // 文件已经 durable 但最终回报丢失时补齐任务，不重新传输整块。
                    const std::string strTask = "repair/" + ref.m_strChunkId + "/" +
                        std::to_string(optChunk->m_u64Generation) + "/" + m_config.m_strNodeId;
                    const auto optTask = m_meta->getGeneric("tasks", keyTask(strTask));
                    if (optTask.has_value()) {
                        const Json jsTask = parseJsonStrict(*optTask);
                        const std::string strState = jsTask.value("state", "");
                        const std::string strLeader = m_raft->leaderId();
                        const auto pathDir = m_config.m_pathRoot / "repair-checkpoints" / sha256Hex(strTask);
                        const auto pathPart = pathDir / "checkpoint.part";
                        // 成功回报可能已 apply，而响应丢失或进程在 unlink 前退出。
                        // 先确认残留再校验整块，避免无检查点的健康副本每轮重新哈希。
                        if (strState == "SUCCEEDED" && jsTask.value("owner_node", "") == m_config.m_strNodeId &&
                            jsTask.value("chunk_id", "") == ref.m_strChunkId &&
                            jsTask.value("generation", 0ULL) == optChunk->m_u64Generation &&
                            jsTask.value("completed_bytes", 0ULL) == ref.m_u64Length &&
                            fs::exists(pathPart) && m_store->verifyChunk(ref.m_strChunkId)) {
                            removeFileChecked(pathPart);
                            fsyncDir(pathDir);
                        } else if ((strState == "RUNNING" || strState == "PENDING") && !strLeader.empty() &&
                            jsTask.value("completed_bytes", 0ULL) == ref.m_u64Length && m_store->hasChunk(ref.m_strChunkId)) {
                            const auto optClaim = strLeader == m_config.m_strNodeId
                                ? onClaimRepairTaskResumable(optChunk->m_u32PgId, ref.m_strChunkId,
                                    optChunk->m_u64Generation, jsTask.value("source_node", ""), m_config.m_strNodeId)
                                : m_upRpcTransport->claimRepairTask(strLeader, optChunk->m_u32PgId, ref.m_strChunkId,
                                    optChunk->m_u64Generation, jsTask.value("source_node", ""), true);
                            if (optClaim.has_value() && optClaim->m_bAccepted && optClaim->m_bSupportsResume &&
                                m_store->verifyChunk(ref.m_strChunkId)) {
                                std::optional<RepairProgressResult> optReport;
                                if (strLeader == m_config.m_strNodeId) {
                                    optReport = onReportRepairCheckpoint(strTask, true, "durable_reconcile", m_config.m_strNodeId,
                                        ref.m_u64Length, optClaim->m_u64LeaseEpoch, false);
                                } else {
                                    optReport = m_upRpcTransport->reportRepairProgress(strLeader, strTask, true, "durable_reconcile",
                                        ref.m_u64Length, optClaim->m_u64LeaseEpoch, false);
                                }
                                if (optReport.has_value() && optReport->m_bRecorded) {
                                    if (fs::exists(pathDir)) {
                                        removeFileChecked(pathPart);
                                        fsyncDir(pathDir);
                                    }
                                }
                            }
                        }
                    }
                    continue;  // 同长度坏块仍由 scrub 隔离后触发修复
                }
                if (u64Local != 0) {
                    // 长度不符：文件被截断/改写，按损坏记录（scrub 会强制校验并隔离）。
                    Metrics::instance().increment("sp_chunks_scrub_corrupt_total");
                    logWarn("engine.scrub_corrupt",
                            {{"node_id", m_config.m_strNodeId}, {"chunk_id", ref.m_strChunkId}});
                }
                const std::string strLeader = m_raft->leaderId();
                if (strLeader.empty()) continue;
                std::string strSource;
                for (const std::string &strNode : vReplicas) {
                    if (strNode == m_config.m_strNodeId) continue;
                    ChunkDigestInfo digest;
                    digest.m_strChunkId = ref.m_strChunkId;
                    digest.m_strSha256 = ref.m_strChunkId;
                    digest.m_u64Length = ref.m_u64Length;
                    digest.m_u64Generation = optChunk->m_u64Generation;
                    const auto optMissing = m_upRpcTransport->exchangeDigest(strNode, optChunk->m_u32PgId, {digest});
                    if (optMissing.has_value() && optMissing->empty()) {
                        strSource = strNode;
                        break;
                    }
                }
                if (strSource.empty()) continue;
                const auto optClaim = strLeader == m_config.m_strNodeId
                    ? onClaimRepairTaskResumable(optChunk->m_u32PgId, ref.m_strChunkId,
                                        optChunk->m_u64Generation, strSource, m_config.m_strNodeId)
                    : m_upRpcTransport->claimRepairTask(strLeader, optChunk->m_u32PgId,
                                        ref.m_strChunkId, optChunk->m_u64Generation, strSource, true);
                if (!optClaim.has_value() || !optClaim->m_bAccepted || optClaim->m_strTaskId.empty()) continue;
                const auto tpRepairStart = std::chrono::steady_clock::now();
                Metrics::instance().increment("sp_repair_tasks_active", 1);
                const bool bRestored = executeRepairTransfer(*optClaim, *optChunk, strLeader);
                Metrics::instance().increment("sp_repair_tasks_active", -1);
                Metrics::instance().observeHistogram("sp_repair_tasks_duration_seconds", "",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - tpRepairStart).count());
                if (bRestored) {
                    ++nRepaired;
                    Metrics::instance().increment("sp_chunks_repaired_total");
                } else {
                    Metrics::instance().increment("sp_repair_tasks_failed_total");
                }
                if (nRepaired >= nLimit) {
                    return nRepaired;
                }
            }
        }
        if (!page.m_bTruncated || page.m_vEntries.empty()) {
            bScanDone = true;
        }
    }
    return nRepaired;
}
}  // namespace engine
}  // namespace sp
