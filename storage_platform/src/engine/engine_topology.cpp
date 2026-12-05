/**
 * @file engine_topology.cpp
 * @brief 迁移（placement）与修复任务的 apply 分支，以及迁移推进、副本退休驱动。
 *
 * 约束：
 *   - 迁移与修复任务的状态只经 Raft apply 改写，读路径不直接写键。
 *   - placement_begin 要求状态为 IDLE 或 COMPLETE 且 expected_epoch 相符，在途即拒绝。
 *   - 迁移按游标分批，每批最多 32 块；批内先写齐目标副本，再提交权威副本切换。
 *   - 旧副本清理由独立的 retire 记录驱动，逐代判据与 chunk-GC 共用同一套。
 *   - 管理类 op 以 admin_op_id 幂等；同 ID 内容不同返回 idempotency_conflict。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <limits>
#include <set>

#include "common/crypto.h"
#include "common/fsutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"

namespace sp::engine {
namespace {
constexpr const char *kPlacementStateKey = "state/placement_v1";

bool validNodes(const std::vector<std::string> &vNodes) {
    if (vNodes.empty() || vNodes.size() > 256) return false;
    std::set<std::string> setNodes;
    for (const auto &strNode : vNodes) {
        if (strNode.empty() || strNode.size() > 128 || !setNodes.insert(strNode).second) return false;
        if (!std::all_of(strNode.begin(), strNode.end(), [](unsigned char cChar) {
            return (cChar >= 'a' && cChar <= 'z') || (cChar >= 'A' && cChar <= 'Z') ||
                   (cChar >= '0' && cChar <= '9') || cChar == '-' || cChar == '_' || cChar == '.';
        })) return false;
    }
    return true;
}
}  // namespace

Json DistributedEngine::placementState() const {
    if (m_meta != nullptr) {
        const auto optRaw = m_meta->getGeneric("placement", kPlacementStateKey);
        if (optRaw.has_value()) return parseJsonStrict(*optRaw, "Placement state");
    }
    return {{"epoch", 0ULL}, {"state", "IDLE"}, {"nodes", m_config.m_vClusterNodes}};
}

bool DistributedEngine::placementBeginAllowed(const Json &jsCommand) {
    if (m_raft == nullptr || !m_raft->readIndex()) return false;
    const auto conf = m_raft->confState();
    if (!conf.m_bSeeded || conf.m_u64ConfIndex != conf.m_u64CommittedIndex ||
        conf.m_u64CommittedIndex != jsCommand.value("expected_conf_index", 0ULL)) return false;
    for (const auto &strNode : jsCommand.at("target_nodes").get<std::vector<std::string>>()) {
        if (std::find(conf.m_vVoters.begin(), conf.m_vVoters.end(), strNode) == conf.m_vVoters.end()) return false;
    }
    return true;
}

std::string DistributedEngine::applyTopologyCommand(uint64_t u64Index, const std::string &strOp, const Json &js) {
    const bool bAdmin = strOp == "placement_begin" || strOp == "repair_control";
    const std::string strAdminId = js.value("admin_op_id", "");
    const std::string strFingerprint = bAdmin ? cmd::adminCommandFingerprint(js) : "";
    if (bAdmin) {
        std::string strCode;
        std::string strMessage;
        if (strAdminId.empty()) return applyResult(false, "invalid_request", "缺少操作 ID", {});
        if (!verifyAdminOperator(js, strCode, strMessage)) return applyResult(false, strCode, strMessage, {});
        const auto optPrevious = m_meta->getGeneric(MetaState::cfMeta(), keyAdminOp(strAdminId));
        if (optPrevious.has_value()) {
            const Json jsPrevious = parseJsonStrict(*optPrevious);
            if (jsPrevious.value("fingerprint", "") != strFingerprint) {
                return applyResult(false, "idempotency_conflict", "同一操作 ID 的内容不同", {});
            }
            return dumpJson(jsPrevious.at("result"));
        }
    }
    std::vector<MetaState::RawWrite> vPending;
    const auto execute = [&]() -> std::string {
    if (strOp == "claim_repair_task_v2" || strOp == "report_repair_task_v2") {
        const std::string strTask = js.at("task_id").get<std::string>();
        const std::string strOwner = js.at("node_id").get<std::string>();
        const int64_t i64Now = js.at("now_ms").get<int64_t>();
        const auto optRaw = m_meta->getGeneric("tasks", keyTask(strTask));
        Json jsTask = optRaw.has_value() ? parseJsonStrict(*optRaw) : Json::object();
        if (u64Index != 0 && jsTask.value("last_apply_index", 0ULL) == u64Index) {
            jsTask[strOp == "claim_repair_task_v2" ? "accepted" : "recorded"] = true;
            return applyResult(true, "", "", jsTask);
        }
        if (strOp == "claim_repair_task_v2") {
            const std::string strChunk = js.at("chunk_id").get<std::string>();
            const auto optChunk = m_meta->getChunk(strChunk);
            if (strOwner.empty() || i64Now <= 0 || !optChunk.has_value() ||
                optChunk->m_u64Generation != js.at("generation").get<uint64_t>() ||
                optChunk->m_u32PgId != js.at("pg_id").get<uint32_t>() ||
                std::find(optChunk->m_vReplicaNodes.begin(), optChunk->m_vReplicaNodes.end(), strOwner) == optChunk->m_vReplicaNodes.end()) {
                return applyResult(false, "invalid_state", "块或修复目标已改变", {});
            }
            const std::string strSource = js.at("source_node").get<std::string>();
            if (strTask != "repair/" + strChunk + "/" + std::to_string(optChunk->m_u64Generation) + "/" + strOwner ||
                strSource == strOwner || std::find(optChunk->m_vReplicaNodes.begin(), optChunk->m_vReplicaNodes.end(), strSource) == optChunk->m_vReplicaNodes.end()) {
                return applyResult(false, "invalid_argument", "任务身份或修复源非法", {});
            }
            if (jsTask.value("state", "") == "FAILED" || jsTask.value("state", "") == "CANCELLED") {
                return applyResult(true, "", "", {{"accepted", false}});
            }
            if (jsTask.value("lease_expires_ms", int64_t{0}) > i64Now && jsTask.value("owner_node", "") != strOwner) {
                return applyResult(true, "", "", {{"accepted", false}});
            }
            const uint64_t u64Epoch = jsTask.value("lease_epoch", 0ULL);
            if (u64Epoch == std::numeric_limits<uint64_t>::max()) return applyResult(false, "invalid_state", "修复代次耗尽", {});
            // 每次重新领取递增租约代次：同 node_id 的旧进程迟到回报因此对不上代次。
            jsTask["lease_epoch"] = u64Epoch + 1;
            jsTask["completed_bytes"] = jsTask.value("state", "") == "SUCCEEDED"
                ? 0ULL : jsTask.value("completed_bytes", 0ULL);
            jsTask["task_id"] = strTask;
            jsTask["kind"] = "repair";
            jsTask["chunk_id"] = strChunk;
            jsTask["pg_id"] = optChunk->m_u32PgId;
            jsTask["generation"] = optChunk->m_u64Generation;
            jsTask["source_node"] = js.at("source_node");
            jsTask["owner_node"] = strOwner;
            jsTask["state"] = "RUNNING";
            jsTask["lease_expires_ms"] = i64Now + 60000;
        } else {
            if (optRaw.has_value() && jsTask.value("state", "") == "SUCCEEDED" &&
                jsTask.value("owner_node", "") == strOwner &&
                jsTask.value("lease_epoch", 0ULL) == js.value("lease_epoch", 0ULL) &&
                !js.value("progress_only", false) && js.value("success", false) &&
                jsTask.value("completed_bytes", 0ULL) == js.value("completed_bytes", 0ULL)) {
                return applyResult(true, "", "", {{"recorded", true}});
            }
            if (!optRaw.has_value() || i64Now <= 0 || jsTask.value("state", "") != "RUNNING" ||
                jsTask.value("owner_node", "") != strOwner ||
                jsTask.value("lease_epoch", 0ULL) != js.value("lease_epoch", 0ULL) ||
                jsTask.value("lease_expires_ms", int64_t{0}) <= i64Now) {
                return applyResult(true, "", "", {{"recorded", false}});
            }
            const auto optChunk = m_meta->getChunk(jsTask.at("chunk_id").get<std::string>());
            const uint64_t u64Offset = js.at("completed_bytes").get<uint64_t>();
            if (!optChunk.has_value() || optChunk->m_u64Generation != jsTask.value("generation", 0ULL) ||
                u64Offset > optChunk->m_u64Length ||
                std::find(optChunk->m_vReplicaNodes.begin(), optChunk->m_vReplicaNodes.end(), strOwner) == optChunk->m_vReplicaNodes.end()) {
                return applyResult(true, "", "", {{"recorded", false}});
            }
            jsTask["completed_bytes"] = u64Offset;
            jsTask["lease_expires_ms"] = i64Now + 60000;
            if (!js.value("progress_only", false)) {
                const bool bSuccess = js.value("success", false);
                if (bSuccess && u64Offset != optChunk->m_u64Length) return applyResult(true, "", "", {{"recorded", false}});
                const int nAttempts = jsTask.value("attempts", 0) + (bSuccess ? 0 : 1);
                jsTask["attempts"] = nAttempts;
                jsTask["state"] = bSuccess ? "SUCCEEDED" : (nAttempts >= 3 ? "FAILED" : "PENDING");
                jsTask["lease_expires_ms"] = 0;
                jsTask["last_error"] = js.value("detail", "").substr(0, 512);
            }
        }
        jsTask["updated_at_ms"] = i64Now;
        jsTask["last_apply_index"] = u64Index;
        vPending.push_back({"tasks", keyTask(strTask), dumpJson(jsTask), false});
        Json jsResult = jsTask;
        jsResult[strOp == "claim_repair_task_v2" ? "accepted" : "recorded"] = true;
        return applyResult(true, "", "", jsResult);
    }
    if (strOp == "repair_control") {
        const std::string strTask = js.value("task_id", "");
        const auto optRaw = m_meta->getGeneric("tasks", keyTask(strTask));
        if (!optRaw.has_value()) return applyResult(false, "not_found", "修复任务不存在", {});
        Json jsTask = parseJsonStrict(*optRaw, "repair task");
        if (jsTask.value("kind", "") != "repair") return applyResult(false, "invalid_state", "任务类型错误", {});
        if (js.value("admin_op_id", "").empty()) return applyResult(false, "invalid_argument", "缺少操作 ID", {});
        if (jsTask.value("control_op_id", "") == js.value("admin_op_id", "")) return applyResult(true, "", "", {});
        if (jsTask.value("state", "") == "RUNNING" &&
            jsTask.value("lease_expires_ms", int64_t{0}) > js.value("now_ms", int64_t{0})) {
            return applyResult(false, "invalid_state", "运行中的任务须等租约结束", {});
        }
        const uint64_t u64LeaseEpoch = jsTask.value("lease_epoch", 0ULL);
        if (u64LeaseEpoch == std::numeric_limits<uint64_t>::max()) return applyResult(false, "invalid_state", "修复代次耗尽", {});
        jsTask["lease_epoch"] = u64LeaseEpoch + 1;
        if (jsTask.value("state", "") != js.value("expected_state", "")) return applyResult(false, "invalid_state", "任务状态已改变", {});
        const std::string strAction = js.value("action", "");
        if (strAction != "retry" && strAction != "cancel") return applyResult(false, "invalid_argument", "未知任务操作", {});
        jsTask["state"] = strAction == "retry" ? "PENDING" : "CANCELLED";
        jsTask["owner_node"] = "";
        jsTask["lease_expires_ms"] = 0;
        jsTask["control_op_id"] = js.value("admin_op_id", "");
        if (strAction == "retry") jsTask["attempts"] = 0;
        vPending.push_back({"tasks", keyTask(strTask), dumpJson(jsTask), false});
        return applyResult(true, "", "", {});
    }
    Json jsState = placementState();
    if (u64Index != 0 && jsState.value("last_apply_index", 0ULL) == u64Index) return applyResult(true, "", "", jsState);
    if (strOp == "placement_begin") {
        const std::string strOperation = js.value("admin_op_id", "");
        if (strOperation.empty()) return applyResult(false, "invalid_argument", "缺少操作 ID", {});
        if (jsState.value("admin_op_id", "") == strOperation) return applyResult(true, "", "", jsState);
        const uint64_t u64Epoch = jsState.value("epoch", 0ULL);
        if ((jsState.value("state", "IDLE") != "IDLE" && jsState.value("state", "IDLE") != "COMPLETE") ||
            js.value("expected_epoch", 0ULL) != u64Epoch || u64Epoch == std::numeric_limits<uint64_t>::max()) {
            return applyResult(false, "placement_conflict", "迁移在途或代次不符", {});
        }
        const auto vNodes = js.at("nodes").get<std::vector<std::string>>();
        const auto vTarget = js.at("target_nodes").get<std::vector<std::string>>();
        if (!validNodes(vNodes) || !validNodes(vTarget) || vTarget.size() < static_cast<size_t>(kReplicaCount)) return applyResult(false, "invalid_argument", "节点集合非法", {});
        if (u64Epoch != 0 && jsState.at("nodes") != js.at("nodes")) return applyResult(false, "placement_conflict", "来源节点已改变", {});
        jsState = {{"epoch", u64Epoch + 1}, {"state", "RUNNING"}, {"nodes", vNodes},
                   {"target_nodes", vTarget}, {"cursor", ""}, {"processed", 0ULL},
                   {"admin_op_id", strOperation}, {"last_apply_index", u64Index}};
        vPending.push_back({"placement", kPlacementStateKey, dumpJson(jsState), false});
        return applyResult(true, "", "", jsState);
    }
    if (strOp == "placement_retire_ack" || strOp == "placement_retire_complete") {
        if (jsState.value("state", "") != "RETIRING" || js.value("epoch", 0ULL) != jsState.value("epoch", 0ULL)) {
            return applyResult(false, "placement_conflict", "退休代次已变化", {});
        }
        if (strOp == "placement_retire_complete") {
            const auto page = m_meta->scanGenericWithKeysFrom("placement", "retire/", "", 1);
            if (page.m_bError) return applyStorageFailureResult("退休状态查询失败");
            if (!page.m_vEntries.empty()) return applyResult(false, "placement_conflict", "仍有旧副本待退休", {});
            jsState["state"] = "COMPLETE";
            jsState["last_apply_index"] = u64Index;
            vPending.push_back({"placement", kPlacementStateKey, dumpJson(jsState), false});
        } else {
            const std::string strKey = js.at("key").get<std::string>();
            const auto optRaw = m_meta->getGeneric("placement", strKey);
            if (!strKey.starts_with("retire/") || !optRaw.has_value() || *optRaw != js.at("before").get<std::string>()) {
                return applyResult(false, "placement_conflict", "退休任务已改变", {});
            }
            Json jsTask = parseJsonStrict(*optRaw);
            auto vRemaining = jsTask.at("remaining").get<std::vector<std::string>>();
            for (const auto &strNode : js.at("nodes").get<std::vector<std::string>>()) {
                vRemaining.erase(std::remove(vRemaining.begin(), vRemaining.end(), strNode), vRemaining.end());
            }
            jsTask["remaining"] = vRemaining;
            vPending.push_back({"placement", strKey, dumpJson(jsTask), vRemaining.empty()});
        }
        return applyResult(true, "", "", jsState);
    }
    if (strOp != "placement_advance") return haltApply(strOp, 0);
    if (jsState.value("state", "IDLE") != "RUNNING" ||
        js.value("epoch", 0ULL) != jsState.value("epoch", 0ULL) ||
        js.value("expected_cursor", "") != jsState.value("cursor", "")) {
        return applyResult(false, "placement_conflict", "迁移游标已改变", {});
    }
    std::vector<MetaState::RawWrite> vWrites;
    const Json &jsUpdates = js.at("updates");
    if (!jsUpdates.is_array() || jsUpdates.size() > 32) return applyResult(false, "invalid_argument", "迁移批次过大", {});
    const std::string strOldCursor = jsState.value("cursor", "");
    const auto page = m_meta->scanGenericWithKeysFrom("chunks", "chunk/", strOldCursor, 32);
    if (page.m_bError) return applyStorageFailureResult("迁移游标复核失败");
    if (jsUpdates.size() > page.m_vEntries.size()) return applyResult(false, "placement_conflict", "迁移批次不连续", {});
    Placement target;
    target.setNodes(jsState.at("target_nodes").get<std::vector<std::string>>());
    for (size_t nPos = 0; nPos < jsUpdates.size(); ++nPos) {
        const auto &jsUpdate = jsUpdates[nPos];
        const auto &entry = page.m_vEntries[nPos];
        const std::string strKey = jsUpdate.at("key").get<std::string>();
        if (strKey != entry.m_strKey || entry.m_strValue != jsUpdate.at("before").get<std::string>()) {
            return applyResult(false, "placement_conflict", "块已改变，重新扫描", {});
        }
        Json jsBefore = parseJsonStrict(entry.m_strValue);
        const auto vOldReplicas = jsBefore.at("replica_nodes").get<std::vector<std::string>>();
        const auto vTarget = target.groupForPg(jsBefore.at("pg_id").get<uint32_t>()).m_vReplicaNodes;
        jsBefore["replica_nodes"] = vTarget;
        jsBefore["placement_epoch"] = jsState.at("epoch");
        const Json jsAfter = parseJsonStrict(jsUpdate.at("after").get<std::string>());
        if (jsBefore != jsAfter) return applyResult(false, "invalid_argument", "迁移只能更新目标副本与代次", {});
        std::vector<std::string> vRetire;
        for (const auto &strOld : vOldReplicas) {
            if (std::find(vTarget.begin(), vTarget.end(), strOld) == vTarget.end()) vRetire.push_back(strOld);
        }
        if (!vRetire.empty()) {
            const auto strRetireKey = "retire/" + std::to_string(jsState.at("epoch").get<uint64_t>()) + "/" + jsBefore.at("chunk_id").get<std::string>();
            vWrites.push_back({"placement", strRetireKey, dumpJson({{"epoch", jsState.at("epoch")},
                {"chunk_id", jsBefore.at("chunk_id")}, {"generation", jsBefore.at("generation")},
                {"remaining", vRetire}}), false});
        }
        vWrites.push_back({"chunks", strKey, dumpJson(jsAfter), false});
    }
    const std::string strNext = jsUpdates.empty() ? strOldCursor : page.m_vEntries[jsUpdates.size() - 1].m_strKey;
    const bool bDone = js.value("done", false);
    if (js.value("cursor", "") != strNext ||
        (bDone && (page.m_bTruncated || jsUpdates.size() != page.m_vEntries.size())) ||
        (!bDone && jsUpdates.empty())) return applyResult(false, "placement_conflict", "迁移游标或完成标记非法", {});
    jsState["cursor"] = strNext;
    jsState["processed"] = jsState.value("processed", 0ULL) + jsUpdates.size();
    jsState["last_apply_index"] = u64Index;
    if (bDone) {
        jsState["nodes"] = jsState.at("target_nodes");
        jsState["state"] = "RETIRING";
    }
    vWrites.push_back({"placement", kPlacementStateKey, dumpJson(jsState), false});
    vPending = std::move(vWrites);
    return applyResult(true, "", "", jsState);
    };
    const std::string strResult = execute();
    if (bAdmin) {
        appendAdminOpWrites(vPending, u64Index, strAdminId, strFingerprint, parseJsonStrict(strResult),
                            strOp, strOp == "repair_control" ? "repair" : "placement", js);
    }
    if (!vPending.empty() && !m_meta->applyBatch(vPending)) return applyStorageFailureResult("拓扑与任务状态落盘失败");
    return strResult;
}

void DistributedEngine::advancePlacementMigration(int nLimit) {
    if (nLimit <= 0 || m_raft == nullptr || !m_raft->isLeader() || m_upRpcTransport == nullptr) return;
    Json jsState = placementState();
    if (jsState.value("state", "IDLE") == "RETIRING") {
        advancePlacementRetirement(nLimit);
        return;
    }
    if (jsState.value("state", "IDLE") != "RUNNING") return;
    Placement target;
    target.setNodes(jsState.at("target_nodes").get<std::vector<std::string>>());
    const std::string strCursor = jsState.value("cursor", "");
    const auto page = m_meta->scanGenericWithKeysFrom("chunks", "chunk/", strCursor,
                                                    static_cast<size_t>(std::min(nLimit, 32)));
    if (page.m_bError) return;
    Json jsUpdates = Json::array();
    std::string strNext = strCursor;
    for (const auto &entry : page.m_vEntries) {
        if (!m_bRunning.load() || !m_raft->isLeader()) return;
        Json jsChunk = parseJsonStrict(entry.m_strValue, "migration chunk");
        const std::string strChunk = jsChunk.at("chunk_id").get<std::string>();
        const uint64_t u64Length = jsChunk.at("length").get<uint64_t>();
        const uint64_t u64Generation = jsChunk.at("generation").get<uint64_t>();
        std::vector<std::string> vSources = jsChunk.at("replica_nodes").get<std::vector<std::string>>();
        const auto vTarget = target.groupForPg(jsChunk.at("pg_id").get<uint32_t>()).m_vReplicaNodes;
        std::optional<std::string> optData;
        for (const auto &strSource : vSources) {
            if (strSource == m_config.m_strNodeId) {
                std::string strData;
                if (m_store->readChunk(strChunk, 0, u64Length, strData).m_bOk) optData = std::move(strData);
            } else optData = m_upRpcTransport->readChunk(strSource, strChunk, 0, u64Length);
            if (optData.has_value() && optData->size() == u64Length && sha256Hex(*optData) == strChunk) break;
            optData.reset();
        }
        if (!optData.has_value()) return;
        for (const auto &strTarget : vTarget) {
            if (m_upRepairLimiter != nullptr) m_upRepairLimiter->take(u64Length);
            ChunkStore::WriteReserve reserve;
            if (strTarget == m_config.m_strNodeId) reserve = m_store->reserveForWrite(u64Length);
            const auto eWritten = strTarget == m_config.m_strNodeId
                ? (m_store->overwriteChunk(strChunk, strChunk, optData->data(), u64Length, u64Generation).m_bOk
                    ? ReplicaWriteStatus::kDurable : ReplicaWriteStatus::kUnavailable)
                : m_upRpcTransport->writeChunk(strTarget, strChunk, u64Generation, optData->data(), u64Length);
            if (eWritten != ReplicaWriteStatus::kDurable) return;
        }
        // 先持久化全部目标副本，再经 Raft 切换权威副本；旧文件由退休授权单独处理。
        jsChunk["replica_nodes"] = vTarget;
        jsChunk["placement_epoch"] = jsState.at("epoch");
        jsUpdates.push_back({{"key", entry.m_strKey}, {"before", entry.m_strValue}, {"after", dumpJson(jsChunk)}});
        strNext = entry.m_strKey;
    }
    const auto optResult = commit(dumpJson(cmd::withCommandVersion({{"op", "placement_advance"},
        {"epoch", jsState.at("epoch")}, {"expected_cursor", strCursor}, {"cursor", strNext},
        {"done", !page.m_bTruncated}, {"updates", jsUpdates}})));
    if (!optResult.has_value()) logWarn("engine.placement_advance_unconfirmed", {});
    if (optResult.has_value() && parseJsonStrict(*optResult).value("ok", false)) {
        failpoint("placement_after_advance_commit");
    }
    Metrics::instance().setGauge("sp_placement_epoch", static_cast<int64_t>(jsState.at("epoch").get<uint64_t>()));
}
ReplicaDeleteStatus DistributedEngine::onRetirePlacementReplica(
    const std::string &strChunkId, uint64_t u64Generation, uint64_t u64PlacementEpoch) {
    if (m_meta == nullptr || m_store == nullptr || u64PlacementEpoch == 0 || !isHexSha256(strChunkId)) return ReplicaDeleteStatus::kRejected;
    const std::string strKey = "retire/" + std::to_string(u64PlacementEpoch) + "/" + strChunkId;
    // 退休与 chunk-GC 共用一份逐代文件判据
    //
    // - 块锁内先核授权、代际侧车与 committed 记录，再决定 DELETED / ALREADY_ABSENT /
    // NEWER_PRESERVED / RETRY。
    // - 不能退回 deleteChunk的布尔路径：
    // 更新代际保护与"缺失但目录尚未同步"会被压成成功或失败两种结果。
    // - 压扁后，迟到的退休请求可能误删新副本，或提前清掉任务。
    const auto authorize = [&]() -> ChunkRetireGrant {
        ChunkRetireGrant grant;
        const Json jsState = placementState();
        if (jsState.value("epoch", 0ULL) != u64PlacementEpoch || jsState.value("state", "") != "RETIRING") {
            grant.m_strReason = kChunkRetireReasonStateConflict;
            return grant;
        }
        const auto optTask = m_meta->getGeneric("placement", strKey);
        if (!optTask.has_value()) {
            grant.m_strReason = kChunkRetireReasonNotApplied;
            return grant;
        }
        const Json jsTask = parseJsonStrict(*optTask);
        const auto optRemaining = jsTask.find("remaining");
        if (optRemaining == jsTask.end() || !optRemaining->is_array()) {
            grant.m_strReason = kChunkRetireReasonStateConflict;
            return grant;
        }
        const auto vRemaining = optRemaining->get<std::vector<std::string>>();
        if (jsTask.value("generation", 0ULL) != u64Generation ||
            std::find(vRemaining.begin(), vRemaining.end(), m_config.m_strNodeId) == vRemaining.end()) {
            grant.m_strReason = kChunkRetireReasonStateConflict;
            return grant;
        }
        const auto optChunk = m_meta->getChunk(strChunkId);
        if (optChunk.has_value()) {
            if (std::find(optChunk->m_vReplicaNodes.begin(), optChunk->m_vReplicaNodes.end(),
                          m_config.m_strNodeId) != optChunk->m_vReplicaNodes.end()) {
                grant.m_strReason = kChunkRetireReasonStateConflict;
                return grant;
            }
            grant.m_optRecordGeneration = optChunk->m_u64Generation;
        }
        grant.m_bGranted = true;
        return grant;
    };
    std::string strReason;
    std::string strError;
    const ChunkRetireOutcome eOutcome = m_store->retireChunkGeneration(
        strChunkId, u64Generation, authorize, strReason, strError);
    switch (eOutcome) {
        case ChunkRetireOutcome::kDeleted:
        case ChunkRetireOutcome::kAlreadyAbsent:
        case ChunkRetireOutcome::kNewerPreserved:
            // - DeleteChunkResponse 的 ok 表示"该节点不再保留待退役的在线副本"
            // - 以上三种逐代结果都满足该语义，远端据此提交 placement_retire_ack。
            return ReplicaDeleteStatus::kDeleted;
        case ChunkRetireOutcome::kRetry:
            return strReason == kChunkRetireReasonIoError
                ? ReplicaDeleteStatus::kIoError : ReplicaDeleteStatus::kRetryable;
        case ChunkRetireOutcome::kUnknown:
        default:
            return ReplicaDeleteStatus::kRejected;
    }
}

void DistributedEngine::advancePlacementRetirement(int nLimit) {
    const Json jsState = placementState();
    const auto page = m_meta->scanGenericWithKeysFrom("placement", "retire/", m_strPlacementRetireCursor, static_cast<size_t>(std::clamp(nLimit, 1, 32)));
    if (page.m_bError) return;
    for (const auto &entry : page.m_vEntries) {
        const Json jsTask = parseJsonStrict(entry.m_strValue);
        std::vector<std::string> vAck;
        for (const auto &strNode : jsTask.at("remaining").get<std::vector<std::string>>()) {
            const auto eResult = strNode == m_config.m_strNodeId
                ? onRetirePlacementReplica(jsTask.at("chunk_id").get<std::string>(), jsTask.at("generation").get<uint64_t>(), jsState.at("epoch").get<uint64_t>())
                : m_upRpcTransport->deleteChunkClassified(strNode, jsTask.at("chunk_id").get<std::string>(),
                    jsTask.at("generation").get<uint64_t>(), nullptr, jsState.at("epoch").get<uint64_t>());
            if (eResult == ReplicaDeleteStatus::kDeleted) {
                // - 删除副作用与 Raft 确认分开持久化：确认丢失后必须能再次确认已删的副本。
                failpoint("placement_retire_after_delete_before_ack");
                vAck.push_back(strNode);
            }
        }
        if (!vAck.empty()) (void)commit(dumpJson(cmd::withCommandVersion({{"op", "placement_retire_ack"},
            {"epoch", jsState.at("epoch")}, {"key", entry.m_strKey}, {"before", entry.m_strValue}, {"nodes", vAck}})));
    }
    if (!page.m_vEntries.empty()) m_strPlacementRetireCursor = page.m_vEntries.back().m_strKey;
    if (!page.m_bTruncated) m_strPlacementRetireCursor.clear();
    if (page.m_vEntries.empty()) (void)commit(dumpJson(cmd::withCommandVersion({{"op", "placement_retire_complete"}, {"epoch", jsState.at("epoch")}})));
}
}  // namespace sp::engine
