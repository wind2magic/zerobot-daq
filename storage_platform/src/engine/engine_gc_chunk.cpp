/**
 * @file engine_gc_chunk.cpp
 * @brief 块级 GC（v2 状态机）、反向索引回填与修复、版本发布与转换的 apply。
 *
 * 约束：
 *   - apply 只读状态机自身的键与命令携带的预期值与时刻，不读时钟、网络应答与本地文件
 *     状态，同一条日志在任何节点得到同一结果。
 *   - 坏输入是业务失败（invalid_request），不能报成落盘失败：后者会让 lastApplied 停住。
 *   - 删除与回收都以墓碑加预期值做 CAS；判据不满足时保留现状，不猜删除范围。
 *   - chunk_gc_v2 的启用命令是单向的：不接受关闭参数，撤销属于回滚流程。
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
#include "engine/ai_task_store.h"
#include "engine/annotationrec.h"
#include "engine/chunkretire.h"
#include "engine/chunkstore.h"
#include "engine/command.h"
#include "engine/workflow.h"
#include "engine/engine_internal.h"
#include "engine/lineage_report_retire.h"
#include "engine/feedback_reservation.h"
#include "engine/keycodec.h"
#include "engine/lineage.h"
#include "engine/lineage_store.h"
#include "engine/metastate.h"
#include "engine/placement.h"

namespace sp {
namespace engine {
namespace {

/**
 * @brief 校验 cv45 发布命令携带的 platform_package 事实。
 *
 * apply 不能重跑依赖在线反馈上下文的完整投影，但必须拒绝缺失、畸形或未固定到本次
 * 包/版本的事实；否则 marker 激活后仍可能出现"发布成功但事实丢失"。
 */
bool validatePlatformPackageFact(const Json &jsCmd, const std::string &strPackageId,
                                 uint64_t u64Version, const Json &jsPublishedManifest,
                                 const std::string &strManifestDigest,
                                 std::string &strError) {
    const auto iterOutbox = jsCmd.find("lineage_outbox");
    if (iterOutbox == jsCmd.end() || !iterOutbox->is_array() ||
        iterOutbox->size() != 1) {
        strError = "cv45 发布必须携带且仅携带一个 lineage_outbox 条目";
        return false;
    }
    const Json &jsEntry = (*iterOutbox)[0];
    if (!jsEntry.is_object()) {
        strError = "cv45 发布 outbox 条目必须是对象";
        return false;
    }
    const auto iterId = jsEntry.find("outbox_id");
    const auto iterFact = jsEntry.find("fact");
    if (iterId == jsEntry.end() || !iterId->is_string() ||
        iterId->get<std::string>().size() != 32 || iterFact == jsEntry.end() ||
        !iterFact->is_object()) {
        strError = "cv45 发布 outbox 条目缺少合法 outbox_id/fact";
        return false;
    }
    const Json &jsFact = *iterFact;
    if (stringOrEmpty(jsFact, "record_type") != "platform_package") {
        strError = "cv45 发布只允许 platform_package 事实";
        return false;
    }
    std::string strFactError;
    if (!lineage::validateNativeFact(jsFact, strFactError)) {
        strError = "platform_package 事实非法：" + strFactError;
        return false;
    }
    const Json jsSubject = jsFact.value("subject", Json::object());
    if (stringOrEmpty(jsSubject, "kind") != "package" ||
        stringOrEmpty(jsSubject, "id") != strPackageId ||
        jsSubject.value("version", uint64_t{0}) != u64Version ||
        stringOrEmpty(jsSubject, "digest") != strManifestDigest) {
        strError = "platform_package 事实未固定到本次发布包/版本/Manifest";
        return false;
    }
    // native_ref/source 必须绑定不可变 Manifest 正文与发布摘要；仅匹配包/版本不足以
    // 证明事实描述的是本次实际发布的清单。
    const std::string strPublishedManifestSha =
        sha256Hex(canonicalJson(jsPublishedManifest) + "\n");
    const Json jsNativeRef = jsFact.value("native_ref", Json::object());
    if (stringOrEmpty(jsNativeRef, "kind") != "PACKAGE_MANIFEST" ||
        stringOrEmpty(jsNativeRef, "package_id") != strPackageId ||
        jsNativeRef.value("version", uint64_t{0}) != u64Version ||
        stringOrEmpty(jsNativeRef, "manifest_digest") != strManifestDigest ||
        stringOrEmpty(jsNativeRef, "sha256") != strPublishedManifestSha) {
        strError = "platform_package native_ref 未绑定本次发布 Manifest 摘要";
        return false;
    }
    const Json jsSource = jsFact.value("source", Json::object());
    if (stringOrEmpty(jsSource, "path") != "manifest.json" ||
        stringOrEmpty(jsSource, "sha256") != strPublishedManifestSha) {
        strError = "platform_package source 未绑定本次发布 Manifest 字节";
        return false;
    }
    if (!jsFact.value("source_ref", Json()).is_null()) {
        strError = "platform_package 必须使用 PACKAGE_MANIFEST native_ref 而非 source_ref";
        return false;
    }
    const std::string strExpectedNativeId =
        "platform_package/" + strPackageId + "/v" + std::to_string(u64Version) +
        "/published";
    if (stringOrEmpty(jsFact, "native_id") != strExpectedNativeId) {
        strError = "platform_package native_id 未固定到本次发布身份";
        return false;
    }
    // outbox_id 必须与 apply 循环实际消费的键一致，防止合法事实配伪造/重复键。
    const std::string strExpectedId =
        sha256Hex(canonicalJson(jsFact)).substr(0, 32);
    if (iterId->get<std::string>() != strExpectedId) {
        strError = "cv45 发布 outbox_id 与事实摘要不一致";
        return false;
    }
    return true;
}

}  // namespace
std::string DistributedEngine::applySetChunkRefIndexEnabled(const Json &jsCmd) {
    // 翻转反向索引功能标记（cv=2，提交经 §5.8 提交侧门控）。
    //
    // - apply 只写标记键，确定性，不读时钟与配置。
    // - enabled 与 backfill_complete 由命令携带：先置 enabled 且未完成开始回填，回填与
    //   审计通过后再置完成。
    const bool bEnabled = jsCmd.value("enabled", false);
    const bool bBackfill = jsCmd.value("backfill_complete", false);
    if (!m_meta->setChunkRefIndexFlag(bEnabled, bBackfill)) {
        return applyStorageFailureResult("反向索引功能标记落盘失败");
    }
    return dumpJson({{"enabled", bEnabled}, {"backfill_complete", bBackfill}});
}

// ---- 跨节点 GC 的四条复制命令的 apply（cv=3） ----
// 共同约束：
//
// - apply 只读状态机自身的键与命令携带的预期值、时刻，不读时钟、网络应答与本地文件状态。
// - 坏输入是业务失败（invalid_request），不是落盘失败：不能让 lastApplied 卡住。
std::string DistributedEngine::applyEnableChunkGcV2(const Json &jsCmd) {
    // 单向命令，只接受启用。任何关闭参数（enabled=false、disable=true）都返回
    // invalid_request，不做幂等成功。
    //
    // 一条误发或迟到的关闭命令会让保留辅助函数整段失效，把删除意图重新变回只存在墓碑里、
    // 随时被下一次写入清掉的状态。
    if (jsCmd.contains("enabled")) {
        const Json &jsEnabled = jsCmd["enabled"];
        if (!jsEnabled.is_boolean() || !jsEnabled.get<bool>()) {
            return applyResult(false, "invalid_request", "chunk_gc_v2 只能单向启用",
                               Json::object());
        }
    }
    if (jsCmd.contains("disable") && jsCmd["disable"].is_boolean() &&
        jsCmd["disable"].get<bool>()) {
        return applyResult(false, "invalid_request", "chunk_gc_v2 只能单向启用",
                           Json::object());
    }
    const bool bAlreadyEnabled = m_meta->chunkGcV2Enabled();
    if (!bAlreadyEnabled && !m_meta->setChunkGcV2Flag(true)) {
        return applyStorageFailureResult("chunk_gc_v2 标记落盘失败");
    }
    // 已启用时幂等：不再写标记键，结果形状保持一致（changed=false）。
    return applyResult(true, "ok", "", {{"enabled", true}, {"changed", !bAlreadyEnabled}});
}

std::string DistributedEngine::applyDeleteChunksV2(const Json &jsCmd) {
    // 坏输入让整条命令返回 invalid_request，不跳过坏项继续删。
    //
    // - 命令由 Leader 构造，字段形状错说明两端协议不一致。
    // - 部分执行会让 Leader 把没处理的项当成已处理。
    // - 重复的 chunk_id 同样拒绝：同一批里对同一块的两份声明会写出互相覆盖的写集。
    if (!jsCmd.contains("items") || !jsCmd["items"].is_array()) {
        return applyResult(false, "invalid_request", "items 必须是数组", Json::object());
    }
    // 条目上限先于逐项解析。
    //
    // - 超限的整条命令一律 invalid_request，不部分执行。
    // - 也不让解析本身成为 apply 锁内的长尾（见 kDeleteChunksBatchMax）。
    if (jsCmd["items"].size() > kDeleteChunksBatchMax) {
        return applyResult(false, "invalid_request", "单条删除命令的条目数超过上限",
                           Json::object());
    }
    int64_t i64DeletedAtMs = 0;
    if (!readChunkGcInt64(jsCmd, "deleted_at_ms", i64DeletedAtMs) || i64DeletedAtMs < 0) {
        return applyResult(false, "invalid_request", "deleted_at_ms 非法", Json::object());
    }
    struct DeletePlan {
        std::string m_strChunkId;
        uint64_t m_u64Generation = 0;
        std::string m_strRecordDigest;
    };
    std::vector<DeletePlan> vPlans;
    std::set<std::string> setSeenIds;
    for (const Json &jsItem : jsCmd["items"]) {
        if (!jsItem.is_object()) {
            return applyResult(false, "invalid_request", "items 元素必须是对象",
                               Json::object());
        }
        DeletePlan plan;
        plan.m_strChunkId = stringOrEmpty(jsItem, "chunk_id");
        if (!isHexSha256(plan.m_strChunkId) || !setSeenIds.insert(plan.m_strChunkId).second) {
            return applyResult(false, "invalid_request", "chunk_id 非法或重复",
                               Json::object());
        }
        if (!readChunkGcUint64(jsItem, "expected_generation", plan.m_u64Generation) ||
            plan.m_u64Generation == 0) {
            return applyResult(false, "invalid_request", "expected_generation 非法",
                               Json::object());
        }
        plan.m_strRecordDigest = stringOrEmpty(jsItem, "expected_record_digest");
        if (!isHexSha256(plan.m_strRecordDigest)) {
            return applyResult(false, "invalid_request", "expected_record_digest 非法",
                               Json::object());
        }
        vPlans.push_back(std::move(plan));
    }
    // 引用复核的判据不在这里改动。
    //
    // - 只有当前 schema 与当前代次的完成证明才允许点查 chunkref/<id>/ 前缀。
    // - 否则退化为权威引用的全量复核；读不到一律当作仍有引用，宁可漏删也不删活块。
    const bool bIndexReady = m_meta->chunkRefIndexV2Ready();
    std::set<std::string> setReferenced;
    bool bRefCacheLoaded = false;
    bool bRefsOk = true;
    Json jsApplied = Json::array();
    Json jsSkipped = Json::array();
    std::vector<MetaState::ChunkGcDeleteWrite> vWrites;
    for (const DeletePlan &plan : vPlans) {
        const auto optChunk = m_meta->getChunk(plan.m_strChunkId);
        if (!optChunk.has_value()) {
            // 记录已不在：幂等跳过，不写墓碑。没有代际可记，写了反而挡住后续写入。
            jsSkipped.push_back(
                {{"chunk_id", plan.m_strChunkId}, {"reason", "record_absent"}});
            continue;
        }
        if (optChunk->m_u64Generation != plan.m_u64Generation) {
            jsSkipped.push_back(
                {{"chunk_id", plan.m_strChunkId}, {"reason", "generation_mismatch"}});
            continue;
        }
        // 完整记录值 CAS：代际没变但记录内容变了也算变化。
        //
        // 同内容并发重传、字段修正都会改动值；按旧内容删会把新写入的副本集合写进墓碑。
        const auto optDigest = m_meta->chunkRecordValueDigest(plan.m_strChunkId);
        if (!optDigest.has_value() || *optDigest != plan.m_strRecordDigest) {
            jsSkipped.push_back(
                {{"chunk_id", plan.m_strChunkId}, {"reason", "record_changed"}});
            continue;
        }
        bool bReferenced = false;
        if (bIndexReady) {
            bool bCheckOk = true;
            bReferenced = m_meta->hasKeyWithPrefixChecked(MetaState::cfChunkRefs(),
                                                          keyChunkRefPrefix(plan.m_strChunkId),
                                                          &bCheckOk);
            if (!bCheckOk) {
                // 本地迭代器读失败不是"没有引用"：健康副本可能已删掉该块并写墓碑，出错的
                // 副本若把它当成功跳过并推进 lastApplied，两边状态就永久分叉。整条命令按
                // 未施加处理，丢弃已累计的写集，留日志给本副本恢复后重放。
                return applyStorageFailureResult("块引用索引读取失败");
            }
        } else {
            std::string strWhy;
            if (!bRefCacheLoaded) {
                bRefsOk = collectAuthoritativeChunkRefs(setReferenced, strWhy);
                if (!bRefsOk) {
                    logWarn("engine.chunkref_reference_scan_failed",
                            {{"node_id", m_config.m_strNodeId}, {"reason", strWhy}});
                    Metrics::instance().increment("sp_chunkref_reference_scan_failed_total");
                }
                bRefCacheLoaded = true;
            }
            if (!bRefsOk) {
                // 迭代器/离盘读取失败必须整条命令视为未施加：把它当"仍有引用"的成功跳过
                // 会让本副本不删块却推进 lastApplied，与健康副本分叉。解码失败是同一份
                // 复制状态上的确定性判定，仍按逐项跳过处理（不猜删除范围）。
                const bool bReadFailure = strWhy == "object_family_scan_failed" ||
                                          strWhy == "session_scan_failed";
                if (bReadFailure) {
                    return applyStorageFailureResult("块引用全量复核读取失败");
                }
                jsSkipped.push_back(
                    {{"chunk_id", plan.m_strChunkId}, {"reason", "reference_scan_failed"}});
                continue;
            }
            bReferenced = setReferenced.count(plan.m_strChunkId) != 0;
        }
        if (bReferenced) {
            jsSkipped.push_back(
                {{"chunk_id", plan.m_strChunkId}, {"reason", "referenced"}});
            continue;
        }
        ChunkGcTask task;
        task.m_strChunkId = plan.m_strChunkId;
        task.m_u64Generation = plan.m_u64Generation;
        task.m_vReplicaNodes = optChunk->m_vReplicaNodes;
        task.m_i64DeletedAtMs = i64DeletedAtMs;
        // 空或坏的副本集合不能清理。
        //
        // - 没有非空目标集合就没有可确认的删除范围，猜当前 PG 等于按今天的放置去删别人的
        //   文件。
        // - 跳过并告警，留给审计。
        std::vector<std::string> vNormalizedNodes;
        if (!normalizeChunkGcReplicaNodes(task.m_vReplicaNodes, vNormalizedNodes) ||
            vNormalizedNodes.empty()) {
            logWarn("engine.chunk_gc_bad_replica_nodes",
                    {{"node_id", m_config.m_strNodeId}, {"chunk_id", plan.m_strChunkId}});
            jsSkipped.push_back(
                {{"chunk_id", plan.m_strChunkId}, {"reason", "bad_replica_nodes"}});
            continue;
        }
        task.m_vReplicaNodes = vNormalizedNodes;
        const std::string strPendingValue = encodeChunkGcTaskValue(task);
        const std::string strTombstoneValue = encodeChunkGcTombstoneValue(task);
        if (strPendingValue.empty() || strTombstoneValue.empty()) {
            return applyResult(false, "invalid_request", "任务值编码失败", Json::object());
        }
        // 同代矛盾任务必须在落盘前检查，整批不写。
        //
        // 否则会留下删了元数据、任务却是另一份副本集合的半状态。
        if (const auto optExisting =
                m_meta->getChunkGcPending(plan.m_strChunkId, plan.m_u64Generation);
            optExisting.has_value() && *optExisting != strPendingValue) {
            return applyResult(false, "pending_conflict", "同代已有矛盾任务，整批不写",
                               {{"applied", Json::array()},
                                {"skipped", Json::array()},
                                {"conflict", {{"chunk_id", plan.m_strChunkId},
                                              {"generation", plan.m_u64Generation}}}});
        }
        MetaState::ChunkGcDeleteWrite write;
        write.m_strChunkId = plan.m_strChunkId;
        write.m_strTombstoneValue = strTombstoneValue;
        write.m_strPendingValue = strPendingValue;
        write.m_u64Generation = plan.m_u64Generation;
        vWrites.push_back(std::move(write));
        jsApplied.push_back(
            {{"chunk_id", plan.m_strChunkId}, {"generation", plan.m_u64Generation}});
    }
    const MetaState::ChunkGcWriteOutcome eOutcome = m_meta->applyChunkGcDeletes(vWrites);
    if (eOutcome == MetaState::ChunkGcWriteOutcome::kConflict) {
        // 预检已拦住矛盾；走到这里说明批内写集自相矛盾，同样整批不写。
        return applyResult(false, "pending_conflict", "同代已有矛盾任务，整批不写",
                           {{"applied", Json::array()}, {"skipped", Json::array()}});
    }
    if (eOutcome == MetaState::ChunkGcWriteOutcome::kStorageFailure) {
        return applyStorageFailureResult("块回收意图落盘失败");
    }
    return applyResult(true, "ok", "", {{"applied", jsApplied}, {"skipped", jsSkipped}});
}

std::string DistributedEngine::applyBackfillChunkGcPending(const Json &jsCmd) {
    if (!jsCmd.contains("items") || !jsCmd["items"].is_array()) {
        return applyResult(false, "invalid_request", "items 必须是数组", Json::object());
    }
    struct BackfillPlan {
        std::string m_strChunkId;
        std::string m_strExpectedTombstone;
    };
    std::vector<BackfillPlan> vPlans;
    std::set<std::string> setSeenIds;
    for (const Json &jsItem : jsCmd["items"]) {
        if (!jsItem.is_object() || !jsItem.contains("expected_tombstone_json") ||
            !jsItem["expected_tombstone_json"].is_string()) {
            return applyResult(false, "invalid_request", "expected_tombstone_json 非法",
                               Json::object());
        }
        BackfillPlan plan;
        plan.m_strChunkId = stringOrEmpty(jsItem, "chunk_id");
        if (!isHexSha256(plan.m_strChunkId) || !setSeenIds.insert(plan.m_strChunkId).second) {
            return applyResult(false, "invalid_request", "chunk_id 非法或重复",
                               Json::object());
        }
        plan.m_strExpectedTombstone = jsItem["expected_tombstone_json"].get<std::string>();
        vPlans.push_back(std::move(plan));
    }
    Json jsApplied = Json::array();
    Json jsSkipped = Json::array();
    std::vector<MetaState::ChunkGcBackfillWrite> vWrites;
    for (const BackfillPlan &plan : vPlans) {
        const auto optCurrent = m_meta->getChunkGc(plan.m_strChunkId);
        if (!optCurrent.has_value()) {
            jsSkipped.push_back(
                {{"chunk_id", plan.m_strChunkId}, {"reason", "tombstone_missing"}});
            continue;
        }
        // 完整值 CAS：墓碑变了说明删除后又有写入，或已被别的命令重写。
        //
        // 按旧值回填会把一个过期的副本集合当成本轮任务。
        if (*optCurrent != plan.m_strExpectedTombstone) {
            jsSkipped.push_back(
                {{"chunk_id", plan.m_strChunkId}, {"reason", "tombstone_changed"}});
            continue;
        }
        ChunkGcTask task;
        std::string strReason;
        bool bRepresentable = false;
        try {
            bRepresentable = chunkGcTombstoneProjection(
                parseJsonStrict(*optCurrent, "chunkgc tombstone"), task, &strReason);
        } catch (const std::exception &) {
            strReason = "bad_json";
        }
        if (bRepresentable && task.m_strChunkId != plan.m_strChunkId) {
            bRepresentable = false;
            strReason = "chunk_id_mismatch";
        }
        if (!bRepresentable) {
            // 旧墓碑（generation 为 0）、缺字段、含未知字段或副本集合坏掉时只留未迁移告警。
            //
            // - 不推断构造可删除任务：猜删除范围就会删错副本。
            // - 不清墓碑：清理义务要留给后续流程处置。
            logWarn("engine.chunk_gc_backfill_unmigrated",
                    {{"node_id", m_config.m_strNodeId},
                     {"chunk_id", plan.m_strChunkId},
                     {"reason", strReason}});
            jsSkipped.push_back(
                {{"chunk_id", plan.m_strChunkId}, {"reason", "unmigrated_tombstone"}});
            continue;
        }
        // 回填保留原 deleted_at_ms：旧单块删除可能是 0，表示未知时间。
        //
        // 不凭回填时的时钟重新定龄，否则保留期会被推迟。
        const std::string strPendingValue = encodeChunkGcTaskValue(task);
        if (strPendingValue.empty()) {
            jsSkipped.push_back(
                {{"chunk_id", plan.m_strChunkId}, {"reason", "unmigrated_tombstone"}});
            continue;
        }
        const auto optExisting =
            m_meta->getChunkGcPending(plan.m_strChunkId, task.m_u64Generation);
        if (optExisting.has_value()) {
            if (*optExisting != strPendingValue) {
                // 同代矛盾：保留现状并报错，整批不写，也不清墓碑。
                return applyResult(false, "pending_conflict", "同代已有矛盾任务，整批不写",
                                   {{"applied", Json::array()},
                                    {"skipped", Json::array()},
                                    {"conflict", {{"chunk_id", plan.m_strChunkId},
                                                  {"generation", task.m_u64Generation}}}});
            }
            // 同值幂等：任务已存在（例如 delete_chunks_v2 刚写过同一代），此时不动墓碑。
            //
            // - 旧 GC 路径仍把墓碑当授权凭据，提前清掉会让迟到的旧流程失去判断依据。
            // - 回填的职责是保证任务存在，这里它已经存在。
            jsSkipped.push_back(
                {{"chunk_id", plan.m_strChunkId}, {"reason", "already_pending"}});
            continue;
        }
        MetaState::ChunkGcBackfillWrite write;
        write.m_strChunkId = plan.m_strChunkId;
        write.m_u64Generation = task.m_u64Generation;
        write.m_strPendingValue = strPendingValue;
        vWrites.push_back(std::move(write));
        jsApplied.push_back(
            {{"chunk_id", plan.m_strChunkId}, {"generation", task.m_u64Generation}});
    }
    const MetaState::ChunkGcWriteOutcome eOutcome = m_meta->applyChunkGcBackfill(vWrites);
    if (eOutcome == MetaState::ChunkGcWriteOutcome::kConflict) {
        return applyResult(false, "pending_conflict", "同代已有矛盾任务，整批不写",
                           {{"applied", Json::array()}, {"skipped", Json::array()}});
    }
    if (eOutcome == MetaState::ChunkGcWriteOutcome::kStorageFailure) {
        return applyStorageFailureResult("回填任务落盘失败");
    }
    return applyResult(true, "ok", "", {{"applied", jsApplied}, {"skipped", jsSkipped}});
}

std::string DistributedEngine::applyCompleteChunkGcPending(const Json &jsCmd) {
    const std::string strChunkId = stringOrEmpty(jsCmd, "chunk_id");
    if (!isHexSha256(strChunkId)) {
        return applyResult(false, "invalid_request", "chunk_id 非法", Json::object());
    }
    uint64_t u64Generation = 0;
    if (!readChunkGcUint64(jsCmd, "generation", u64Generation) || u64Generation == 0) {
        return applyResult(false, "invalid_request", "generation 非法", Json::object());
    }
    if (!jsCmd.contains("expected_task_json") || !jsCmd["expected_task_json"].is_string()) {
        return applyResult(false, "invalid_request", "expected_task_json 非法",
                           Json::object());
    }
    const std::string strExpectedTask = jsCmd["expected_task_json"].get<std::string>();
    const std::string strTaskDigest = stringOrEmpty(jsCmd, "task_digest");
    // 命令自洽：摘要必须是预期完整值的 SHA-256。
    //
    // 摘要对不上说明 Leader 侧的预期值已不是它以为的那份任务，或两端对 canonical 形式
    // 理解不同，不能拿它做 CAS。
    if (!isHexSha256(strTaskDigest) || chunkGcTaskDigest(strExpectedTask) != strTaskDigest) {
        return applyResult(false, "invalid_request", "task_digest 与预期任务不匹配",
                           Json::object());
    }
    const auto optPending = m_meta->getChunkGcPending(strChunkId, u64Generation);
    if (!optPending.has_value()) {
        // 不存在视为已经完成（本轮或上一轮已完成）：幂等成功，不做任何写入。
        //
        // 同时不动墓碑：没有任务就没有哪一代的授权，不能凭命令删墓碑。
        return applyResult(true, "ok",
                           "", {{"completed", true},
                                {"already_completed", true},
                                {"tombstone_deleted", false}});
    }
    if (*optPending != strExpectedTask) {
        // 完整任务 CAS 不匹配：任务已是另一份（副本集合或时刻不同），必须保留。
        return applyResult(false, "stale_task", "任务完整值已变化，保留任务",
                           {{"completed", false},
                            {"already_completed", false},
                            {"tombstone_deleted", false}});
    }
    // 只有任务与当前墓碑的四字段完整投影一致、且无未知字段时才同批清墓碑。
    //
    // - 比较规范化后的字段值（replica_nodes 排序去重），不比较两种格式的原始 JSON 字节。
    // - schema 字段不参与比较：否则含 schema 的任务与无 schema 的墓碑永远不等，墓碑再也
    //   清不掉。
    // - 多一个未知字段时必须不清：那可能是更新协议写入的语义，丢掉等于丢约束。
    bool bDeleteTombstone = false;
    if (const auto optTask = decodeChunkGcTaskValue(*optPending); optTask.has_value()) {
        if (const auto optTombstone = m_meta->getChunkGc(strChunkId);
            optTombstone.has_value()) {
            ChunkGcTask tombstoneTask;
            std::string strReason;
            bool bProjected = false;
            try {
                bProjected = chunkGcTombstoneProjection(
                    parseJsonStrict(*optTombstone, "chunkgc tombstone"), tombstoneTask,
                    &strReason);
            } catch (const std::exception &) {
                strReason = "bad_json";
            }
            if (bProjected) {
                bDeleteTombstone =
                    tombstoneTask.m_strChunkId == optTask->m_strChunkId &&
                    tombstoneTask.m_u64Generation == optTask->m_u64Generation &&
                    tombstoneTask.m_i64DeletedAtMs == optTask->m_i64DeletedAtMs &&
                    tombstoneTask.m_vReplicaNodes == optTask->m_vReplicaNodes;
            } else {
                logWarn("engine.chunk_gc_tombstone_kept",
                        {{"node_id", m_config.m_strNodeId},
                         {"chunk_id", strChunkId},
                         {"reason", strReason}});
            }
        }
    }
    // 报告 Blob 的 pending 只能由 atomic owner RETIRED + pending CAS 完成；generic ack
    // 不得先删 pending。存在 exact (chunk,generation) retire identity 时拒绝 generic ack。
    try {
        if (m_meta->getGeneric(
                MetaState::cfMeta(),
                lineage_report_retire::retireByChunkKey(strChunkId, u64Generation))
                .has_value()) {
            return applyResult(false, "report_retire_pending",
                               "报告 Blob 待原子完成", Json::object());
        }
    } catch (const std::exception &) {
        return applyStorageFailureResult("报告 retire identity 读取失败");
    }
    if (!m_meta->applyChunkGcCompletion(strChunkId, u64Generation, bDeleteTombstone)) {
        return applyStorageFailureResult("任务完成落盘失败");
    }
    return applyResult(true, "ok",
                       "", {{"completed", true},
                            {"already_completed", false},
                            {"tombstone_deleted", bDeleteTombstone}});
}

std::string DistributedEngine::applyDisposeChunkGcTombstone(const Json &jsCmd) {
    // 只在启用标记之后接受处置。
    //
    // - 启用前旧 purge 仍认领墓碑（历史语义），人工删墓碑等于替旧语义做了一次没有复制
    //   依据的清理授权，且与回填统一搬运意图的迁移顺序冲突。
    // - 启用后旧 purge 不再认领，这些墓碑才真正滞留，才需要这条退出路径。
    if (!m_meta->chunkGcV2Enabled()) {
        return applyResult(false, "invalid_request", "chunk_gc_v2 未启用，不接受墓碑处置",
                           Json::object());
    }
    if (!jsCmd.contains("items") || !jsCmd["items"].is_array() || jsCmd["items"].empty()) {
        return applyResult(false, "invalid_request", "items 必须是非空数组", Json::object());
    }
    if (jsCmd["items"].size() > kChunkGcBackfillPageSize) {
        return applyResult(false, "invalid_request", "单条处置命令的条目上限为 128",
                           Json::object());
    }
    int64_t i64DisposedAtMs = 0;
    if (!readChunkGcInt64(jsCmd, "now_ms", i64DisposedAtMs) || i64DisposedAtMs <= 0) {
        return applyResult(false, "invalid_request", "now_ms 非法", Json::object());
    }
    struct DisposalPlan {
        cmd::ChunkGcDisposalItem m_item;
    };
    std::vector<DisposalPlan> vPlans;
    std::set<std::string> setSeenIds;
    for (const Json &jsItem : jsCmd["items"]) {
        if (!jsItem.is_object() || !jsItem.contains("expected_tombstone_json") ||
            !jsItem["expected_tombstone_json"].is_string() ||
            !jsItem.contains("reason") || !jsItem["reason"].is_string()) {
            return applyResult(false, "invalid_request", "处置条目字段非法", Json::object());
        }
        DisposalPlan plan;
        plan.m_item.m_strChunkId = stringOrEmpty(jsItem, "chunk_id");
        if (!isHexSha256(plan.m_item.m_strChunkId) ||
            !setSeenIds.insert(plan.m_item.m_strChunkId).second) {
            return applyResult(false, "invalid_request", "chunk_id 非法或重复", Json::object());
        }
        plan.m_item.m_strAction = stringOrEmpty(jsItem, "action");
        // 动作是白名单：既不允许隐式的"顺手删"，也不接受新模式（可审计性是协议的一部分）。
        if (plan.m_item.m_strAction != "delete" &&
            plan.m_item.m_strAction != "quarantine") {
            return applyResult(false, "invalid_request", "action 必须是 delete/quarantine",
                               Json::object());
        }
        plan.m_item.m_strExpectedTombstone =
            jsItem["expected_tombstone_json"].get<std::string>();
        plan.m_item.m_strReason = jsItem["reason"].get<std::string>();
        if (plan.m_item.m_strReason.empty() || plan.m_item.m_strReason.size() > 256) {
            // 理由必填且有界：处置记录要能回答"谁为什么丢掉了这条未知清理义务"，
            // 无理由的处置与"静默删除"没有区别。
            return applyResult(false, "invalid_request", "reason 必填且不超过 256 字节",
                               Json::object());
        }
        vPlans.push_back(std::move(plan));
    }
    Json jsApplied = Json::array();
    Json jsSkipped = Json::array();
    for (const DisposalPlan &plan : vPlans) {
        const MetaState::ChunkGcDisposalOutcome eOutcome = m_meta->disposeChunkGcTombstone(
            plan.m_item.m_strChunkId, plan.m_item.m_strExpectedTombstone,
            plan.m_item.m_strAction, plan.m_item.m_strReason, i64DisposedAtMs);
        switch (eOutcome) {
            case MetaState::ChunkGcDisposalOutcome::kApplied:
                jsApplied.push_back({{"chunk_id", plan.m_item.m_strChunkId},
                                     {"action", plan.m_item.m_strAction}});
                break;
            case MetaState::ChunkGcDisposalOutcome::kNotFound:
                jsSkipped.push_back(
                    {{"chunk_id", plan.m_item.m_strChunkId}, {"reason", "tombstone_missing"}});
                break;
            case MetaState::ChunkGcDisposalOutcome::kChanged:
                jsSkipped.push_back(
                    {{"chunk_id", plan.m_item.m_strChunkId}, {"reason", "tombstone_changed"}});
                break;
            case MetaState::ChunkGcDisposalOutcome::kRepresentable:
                // 可规范化的墓碑有真实清理义务：人工丢弃会把一次待确认的副本回收
                // 静默作废。这类墓碑只能走回填，因此逐项拒绝而不是整条命令失败
                // （同批里真正的不可规范化墓碑仍可被处置）。
                jsSkipped.push_back({{"chunk_id", plan.m_item.m_strChunkId},
                                     {"reason", "representable_tombstone"}});
                break;
            case MetaState::ChunkGcDisposalOutcome::kBadAction:
                return applyResult(false, "invalid_request", "action 必须是 delete/quarantine",
                                   Json::object());
            case MetaState::ChunkGcDisposalOutcome::kStorageFailure:
                // 落盘失败不推进 lastApplied：处置记录与墓碑删除是同一批，不能半写。
                return applyStorageFailureResult("墓碑处置落盘失败");
        }
    }
    return applyResult(true, "ok", "", {{"applied", jsApplied}, {"skipped", jsSkipped}});
}

std::string DistributedEngine::applyRepairChunkRefs(const Json &jsCmd) {
    // 回填与审计发现主记录在、索引缺之后，经 Raft 补写索引键。
    //
    // - 以同键同值幂等重写，重放安全；只补缺，不删多余，apply 不读时钟与配置。
    // - 派生写规则未启用时不写，避免在索引语义开启前制造半启用的索引键。
    // - 本命令不带代次，启用边界之后必须逐条复核 owner 当前是否仍声明该引用。
    //   否则扫描后已被 purge 的 owner 会写回孤立索引（§3.2 的迟到旧命令约束）。
    if (!m_meta->chunkRefIndexWriteEnabled()) {
        return applyResult(true, "ok", "索引未启用，跳过补偿写", Json::object());
    }
    std::vector<MetaState::RawWrite> vWrites;
    uint64_t u64Skipped = 0;
    for (const auto &jsOwner : jsCmd.value("owners", Json::array())) {
        const std::string strChunkId = stringOrEmpty(jsOwner, "chunk_id");
        const std::string strKind = stringOrEmpty(jsOwner, "owner_kind");
        const uint32_t u32Index = jsOwner.value("index", uint32_t{0});
        if (strChunkId.empty()) {
            ++u64Skipped;
            continue;
        }
        if (strKind == kChunkRefOwnerSession) {
            const std::string strProjectId = stringOrEmpty(jsOwner, "project_id");
            const std::string strUploadId = stringOrEmpty(jsOwner, "upload_id");
            if (strProjectId.empty() || strUploadId.empty()) {
                ++u64Skipped;
                continue;
            }
            if (!ownerStillDeclaresChunkRef(strKind, std::string(), strProjectId, strUploadId,
                                            u32Index, strChunkId, nullptr)) {
                ++u64Skipped;
                continue;
            }
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfChunkRefs(),
                keyChunkRefSession(strChunkId, strProjectId, strUploadId, u32Index),
                dumpJson({{"owner_kind", kChunkRefOwnerSession},
                          {"project_id", strProjectId},
                          {"upload_id", strUploadId},
                          {"index", u32Index}})));
        } else {
            const std::string strObjectId = stringOrEmpty(jsOwner, "owner_id");
            if (strObjectId.empty()) {
                ++u64Skipped;
                continue;
            }
            if (!ownerStillDeclaresChunkRef(kChunkRefOwnerObject, strObjectId, std::string(),
                                            std::string(), u32Index, strChunkId, nullptr)) {
                ++u64Skipped;
                continue;
            }
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfChunkRefs(), keyChunkRefObject(strChunkId, strObjectId, u32Index),
                dumpJson({{"owner_kind", kChunkRefOwnerObject},
                          {"owner_id", strObjectId},
                          {"index", u32Index}})));
        }
    }
    if (vWrites.empty()) {
        return applyResult(true, "ok", "无补偿写", Json::object());
    }
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("索引补偿写落盘失败");
    }
    return dumpJson({{"repaired", vWrites.size()}});
}

std::string DistributedEngine::applyEnableChunkRefIndexV2(const Json &jsCmd) {
    // §4.1：建立启用之后的派生写规则这一复制边界，并置回填代次。
    //
    // apply 只读状态机自身的标记键与命令携带的代次，不读时钟与配置，结果完全确定。
    const uint64_t u64Generation = jsCmd.value("generation", 0ULL);
    if (u64Generation == 0) {
        return applyResult(false, "invalid_request", "回填代次必须 >= 1", Json::object());
    }
    const MetaState::ChunkRefIndexV2Flag flag = m_meta->chunkRefIndexV2Flag();
    if (flag.m_bEnabled && u64Generation < flag.m_u64Generation) {
        // 代次单调不减：迟到的旧启用请求不得把代次回退。
        //
        // 回退会让不同节点对当前代次产生分歧，完成标记携带的预期代次随即失去意义。
        return applyResult(false, "invalid_request", "回填代次不得小于当前代次", Json::object());
    }
    // 每次启用都从回填中开始：新代次的完成只能由携带该代次的完成命令置位，不能继承上一
    // 代次的完成状态（§4.1：旧的 backfill_complete 不是新 schema 的证明）。
    if (!m_meta->setChunkRefIndexV2Flag(true, u64Generation, /*bBackfillComplete=*/false)) {
        return applyStorageFailureResult("索引 schema v2 标记落盘失败");
    }
    return dumpJson(
        {{"enabled", true}, {"generation", u64Generation}, {"backfill_complete", false}});
}

std::string DistributedEngine::applyRepairChunkRefsV2(const Json &jsCmd) {
    // 代次补偿写（§4.1）：每条 owner 携带预期主引用 chunk_id，apply 按当前复制状态逐条
    // 复核后才补写。
    //
    // 扫描结束到 apply 之间 owner 可能已被 purge（对象移除、会话过期）；照命令直接写会留下
    // 无人声明的孤立索引，永久挡住该块的回收。
    const uint64_t u64Generation = jsCmd.value("generation", 0ULL);
    const MetaState::ChunkRefIndexV2Flag flag = m_meta->chunkRefIndexV2Flag();
    if (!flag.m_bEnabled) {
        return applyResult(true, "ok", "索引 schema v2 未启用，跳过补偿写", Json::object());
    }
    if (u64Generation != flag.m_u64Generation) {
        // 代次不匹配（旧代次的迟到补偿，或未来代次）：整条跳过，不污染当前代次的索引。
        return applyResult(true, "ok", "回填代次不匹配，跳过补偿写", Json::object());
    }
    std::vector<MetaState::RawWrite> vWrites;
    uint64_t u64Skipped = 0;
    for (const auto &jsOwner : jsCmd.value("owners", Json::array())) {
        const std::string strChunkId = stringOrEmpty(jsOwner, "chunk_id");
        const std::string strKind = stringOrEmpty(jsOwner, "owner_kind");
        const uint32_t u32Index = jsOwner.value("index", uint32_t{0});
        if (strChunkId.empty()) {
            ++u64Skipped;
            continue;
        }
        if (strKind == kChunkRefOwnerSession) {
            const std::string strProjectId = stringOrEmpty(jsOwner, "project_id");
            const std::string strUploadId = stringOrEmpty(jsOwner, "upload_id");
            if (strProjectId.empty() || strUploadId.empty()) {
                ++u64Skipped;
                continue;
            }
            if (!ownerStillDeclaresChunkRef(strKind, std::string(), strProjectId, strUploadId,
                                            u32Index, strChunkId, nullptr)) {
                ++u64Skipped;
                continue;
            }
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfChunkRefs(),
                keyChunkRefSession(strChunkId, strProjectId, strUploadId, u32Index),
                dumpJson({{"owner_kind", kChunkRefOwnerSession},
                          {"project_id", strProjectId},
                          {"upload_id", strUploadId},
                          {"index", u32Index}})));
        } else if (strKind == kChunkRefOwnerObject) {
            const std::string strObjectId = stringOrEmpty(jsOwner, "owner_id");
            if (strObjectId.empty()) {
                ++u64Skipped;
                continue;
            }
            if (!ownerStillDeclaresChunkRef(kChunkRefOwnerObject, strObjectId, std::string(),
                                            std::string(), u32Index, strChunkId, nullptr)) {
                ++u64Skipped;
                continue;
            }
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfChunkRefs(), keyChunkRefObject(strChunkId, strObjectId, u32Index),
                dumpJson({{"owner_kind", kChunkRefOwnerObject},
                          {"owner_id", strObjectId},
                          {"index", u32Index}})));
        } else {
            ++u64Skipped;  // 未知 owner 类型：不是本 schema 的引用来源
        }
    }
    if (vWrites.empty()) {
        return dumpJson({{"repaired", 0}, {"skipped", u64Skipped}});
    }
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("索引 v2 补偿写落盘失败");
    }
    return dumpJson({{"repaired", vWrites.size()}, {"skipped", u64Skipped}});
}

std::string DistributedEngine::applyCompleteChunkRefBackfillV2(const Json &jsCmd) {
    // 完成标记（§4.1）：只在当前 v2 代次等于命令携带的预期代次且已启用时置位。
    //
    // - 迟到的旧代次完成请求不得把新代次标成完整（§3.2 的旧协议迟到命令约束）。
    // - 旧的 set_chunkref_index_enabled 只写自己的 v1 字段，够不到这里的代次完成。
    const uint64_t u64Generation = jsCmd.value("generation", 0ULL);
    const MetaState::ChunkRefIndexV2Flag flag = m_meta->chunkRefIndexV2Flag();
    if (!flag.m_bEnabled) {
        return applyResult(false, "invalid_state", "索引 schema v2 未启用", Json::object());
    }
    if (u64Generation != flag.m_u64Generation) {
        return applyResult(false, "invalid_state", "预期回填代次与当前代次不一致", Json::object());
    }
    if (!m_meta->setChunkRefIndexV2Flag(true, u64Generation, /*bBackfillComplete=*/true)) {
        return applyStorageFailureResult("索引 schema v2 完成标记落盘失败");
    }
    return dumpJson(
        {{"enabled", true}, {"generation", u64Generation}, {"backfill_complete", true}});
}
std::string DistributedEngine::applyAllocVersion(const Json &jsCmd) {
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一幂等键的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const int nExpectedParent = jsCmd.value("expected_parent_version", 0);
    // 归属校验进状态机：跨项目请求在 apply 内拒绝，存在性同样用 404 语义，不泄露差异。
    // 读出的记录里 package_id 必须等于本次 package_id（项目记录会解出空串）。
    const auto optRaw = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optRaw.has_value()) {
        return applyResult(false, "not_found", "数据包不存在", Json::object());
    }
    PackageStore packageEntry = packageFromJson(*optRaw);
    if (packageEntry.m_strProjectId != strProjectId) {
        return applyResult(false, "not_found", "数据包不存在", Json::object());
    }
    if (nExpectedParent != 0 &&
        packageEntry.m_u64LatestVersion != static_cast<uint64_t>(nExpectedParent)) {
        return applyResult(false, "version_conflict", "父版本不一致", Json::object());
    }
    VersionStore version = versionFromJson(jsCmd.value("version_json", "{}"));
    // 版本号以状态机读取的 next_version 为准，忽略命令里可能陈旧的编号。
    //
    // 并发分配在此串行化，16 并发也不会出现重复版本号。
    version.m_u64Version = packageEntry.m_u64NextVersion;
    version.m_u64ExpectedParent = static_cast<uint64_t>(nExpectedParent);
    packageEntry.m_u64NextVersion = version.m_u64Version + 1;
    const std::string strVersionJson =
        dumpJson(versionToJson(version, packageEntry.m_u64LatestVersion));
    Json jsResponse = {{"package_id", strPackageId},
                       {"version", version.m_u64Version},
                       {"state", "DRAFT"},
                       {"expected_parent_version", version.m_u64ExpectedParent}};
    // 业务结果与幂等记录写进同一个 WriteBatch：apply 成功即一起落盘，失败则都不落。
    //
    // - 分两步（本地先写幂等、再提交命令）会在崩溃时分叉：缓存有结果但日志无记录，重放
    //   回旧错；或日志已提交但缓存缺失，浪费一次版本号。
    // - 响应里的幂等记录也由本 apply 写，不在 apply 外另起事务。
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        keyPackageVersion(strPackageId, version.m_u64Version),
                                        strVersionJson));
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyPackageMeta(strPackageId),
                                        packageToJson(packageEntry)));
    const std::string strIdempotencyKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (!strIdempotencyKey.empty()) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfIdempotency(), keyIdempotency(strProjectId, strIdempotencyKey),
dumpJson({{"status", 201},
                      {"response", dumpJson(jsResponse)},
                      {"fingerprint", stringOrEmpty(jsCmd, "idempotency_fingerprint")},
                      {"created_at_ms", jsCmd.value("idempotency_created_at_ms", int64_t{0})},
                      {"tenant", strProjectId},
                      {"key", strIdempotencyKey}})));
    }
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("版本分配落盘失败");
    }
    return applyResult(true, "ok", "", jsResponse);
}

// ---------------------------------------------------------------------------
// 线上反馈 FULL raw 的复制预留（cv=25）
// ---------------------------------------------------------------------------

namespace feedback_reservation {

namespace {

std::string responseForReservation(const Reservation &reservation,
                                   const VersionStore *pVersion, bool bClaimed) {
    Json jsOut = {{"episode_id", reservation.m_strEpisodeId},
                  {"state", reservation.m_strState},
                  {"package_id", reservation.m_strPackageId},
                  {"version", reservation.m_u64Version},
                  {"raw_path", reservation.m_strRawPath},
                  {"raw_sha256", reservation.m_strRawSha256},
                  {"size_bytes", reservation.m_u64SizeBytes},
                  {"transfer_id", reservation.m_strTransferId},
                  {"tags", reservation.m_jsTags},
                  {"manifest_digest", reservation.m_strManifestDigest.empty()
                                          ? Json(nullptr)
                                          : Json(reservation.m_strManifestDigest)},
                  {"manifest_set", false},
                  {"version_state", reservation.m_strState},
                  {"claimed", bClaimed},
                  {"created_at", reservation.m_strCreatedAt},
                  {"published_at", reservation.m_strPublishedAt.empty()
                                       ? Json(nullptr)
                                       : Json(reservation.m_strPublishedAt)}};
    if (pVersion != nullptr) {
        jsOut["version_state"] = pVersion->m_strState;
        jsOut["manifest_set"] = pVersion->m_optManifest.has_value();
        if (!pVersion->m_strManifestDigest.empty()) {
            jsOut["manifest_digest"] = pVersion->m_strManifestDigest;
        }
        // 已发布版本是只读的权威 pin：即使预留记录仍是 reserved（例如旧状态恢复），
        // 也以已发布版本为准，绝不另建第二个包。
        if (pVersion->m_strState == "PUBLISHED") {
            jsOut["state"] = "published";
        }
    }
    return dumpJson(jsOut);
}

/** @brief 反向索引值；checkPublication 必须顺着 episode_key 读权威记录。 */
std::string reversePointerJson(const std::string &strProjectId,
                               const Reservation &reservation) {
    return dumpJson(Json{{"project_id", strProjectId},
                         {"package_id", reservation.m_strPackageId},
                         {"version", reservation.m_u64Version},
                         {"episode_key", episodeKey(strProjectId, reservation.m_strRobotId,
                                                    reservation.m_strCollectionBatchId,
                                                    reservation.m_i64AttemptIndex)}});
}

/** @brief 基础 tags 必须完全一致；可选侧车标签单独按实际条目校验。 */
bool manifestTagsMatch(const Json &jsTags, const Reservation &reservation,
                       std::string &strError) {
    for (const char *szKey : {"kind", "online_feedback_episode_id",
                              "online_feedback_raw_sha256", "transfer_id"}) {
        if (!jsTags.contains(szKey) || !jsTags[szKey].is_string() ||
            jsTags[szKey].get<std::string>() !=
                reservation.m_jsTags.value(szKey, std::string())) {
            strError = std::string("Manifest tags 与预留发布意图不一致: ") + szKey;
            return false;
        }
    }
    for (auto iter = jsTags.begin(); iter != jsTags.end(); ++iter) {
        if (!isAllowedFeedbackTagKey(iter.key())) {
            strError = "Manifest tags 含未知键: " + iter.key();
            return false;
        }
        if (!iter.value().is_string()) {
            strError = "Manifest tags 的值必须是字符串: " + iter.key();
            return false;
        }
    }
    if (jsTags.contains("online_feedback_source_schema") &&
        jsTags.value("online_feedback_source_schema", std::string()) != "1") {
        strError = "Manifest tags.online_feedback_source_schema 只接受 \"1\"";
        return false;
    }
    return true;
}

}  // namespace

bool manifestMatchesReservationIntent(MetaState &meta, const std::string &strProjectId,
                                      const Json &jsManifest,
                                      const Reservation &reservation,
                                      std::string &strError) {
    strError.clear();
    if (!jsManifest.is_object()) {
        strError = "预留目标的 Manifest 必须是对象";
        return false;
    }
    const Json jsMetadata = jsManifest.value("metadata", Json::object());
    if (!jsMetadata.is_object()) {
        strError = "预留目标的 metadata 必须是对象";
        return false;
    }
    const Json jsTags = jsMetadata.value("tags", Json::object());
    if (!jsTags.is_object()) {
        strError = "预留目标的 tags 必须是对象";
        return false;
    }
    // 发布意图以首个预留的四个基础标签为唯一权威；来源侧车标签是发布时可选内容，
    // 不进入不可变意图，但一旦出现就必须与唯一辅助条目同时存在。
    if (!manifestTagsMatch(jsTags, reservation, strError)) {
        return false;
    }
    const auto iterEntries = jsManifest.find("entries");
    if (iterEntries == jsManifest.end() || !iterEntries->is_array()) {
        strError = "预留目标的 Manifest 缺少 entries 数组";
        return false;
    }
    size_t nRaw = 0;
    size_t nAuxiliary = 0;
    std::string strAuxPath;
    for (const Json &jsEntry : *iterEntries) {
        if (!jsEntry.is_object()) {
            strError = "预留目标的 Manifest 条目必须是对象";
            return false;
        }
        const std::string strRole = stringOrEmpty(jsEntry, "role");
        if (strRole == "raw") {
            ++nRaw;
            if (nRaw > 1) {
                strError = "预留目标必须恰好有一个 role=raw 文件";
                return false;
            }
            if (stringOrEmpty(jsEntry, "path") != reservation.m_strRawPath) {
                strError = "raw 路径与预留的首个原始路径不一致";
                return false;
            }
            const std::string strEntrySha = stringOrEmpty(jsEntry, "sha256");
            if (!strEntrySha.empty() && strEntrySha != reservation.m_strRawSha256) {
                strError = "raw 条目摘要与预留摘要不一致";
                return false;
            }
            const std::string strBlobId = stringOrEmpty(jsEntry, "blob_id");
            const auto optObject = meta.getObject(strBlobId);
            if (strBlobId.empty() || !optObject.has_value()) {
                strError = "预留 raw 引用的 Blob 不存在";
                return false;
            }
            if (optObject->m_strTenant != strProjectId) {
                strError = "预留 raw 引用的 Blob 不属于本项目";
                return false;
            }
            if (optObject->m_eState != ObjectState::kCommitted) {
                strError = "预留 raw 引用的 Blob 未提交";
                return false;
            }
            if (optObject->m_strSha256 != reservation.m_strRawSha256) {
                strError = "预留 raw 的 Blob 实际摘要与预留不一致";
                return false;
            }
            if (optObject->m_u64Size != reservation.m_u64SizeBytes) {
                strError = "预留 raw 的 Blob 实际字节数与预留不一致";
                return false;
            }
            continue;
        }
        if (strRole != "auxiliary") {
            strError = "预留目标只允许 raw 与可选 auxiliary 条目";
            return false;
        }
        ++nAuxiliary;
        strAuxPath = stringOrEmpty(jsEntry, "path");
        if (nAuxiliary > 1 || strAuxPath != "online-feedback/source.json") {
            strError = "预留目标只允许唯一的辅助路径 online-feedback/source.json";
            return false;
        }
        const std::string strBlobId = stringOrEmpty(jsEntry, "blob_id");
        const auto optObject = meta.getObject(strBlobId);
        if (strBlobId.empty() || !optObject.has_value() ||
            optObject->m_strTenant != strProjectId ||
            optObject->m_eState != ObjectState::kCommitted) {
            strError = "预留目标的辅助 Blob 缺失、未提交或不属于本项目";
            return false;
        }
    }
    if (nRaw != 1) {
        strError = "预留目标必须恰好有一个 role=raw 文件";
        return false;
    }
    const bool bManifestSidecar = jsTags.contains("online_feedback_source_schema");
    if (bManifestSidecar != (nAuxiliary == 1)) {
        strError = "来源侧车标签必须与唯一辅助条目同时出现";
        return false;
    }
    return true;
}

/**
 * @brief 从既有 DRAFT/PUBLISHED Manifest 证明首个发布意图。
 *
 * 只接受与请求规范身份、raw 摘要/字节数一致且恰好一个 raw HDF5 的清单；tags 必须
 * 自洽（episode/raw/transfer_id），可选来源侧车按实际辅助条目核对。输出以清单为准的
 * 规范路径与基础 tags，避免新 transfer 改写既有发布意图。
 */
bool deriveIntentFromManifest(MetaState &meta, const std::string &strProjectId,
                              const Json &jsManifest, const Reservation &request,
                              Reservation &out, std::string &strError) {
    out = request;
    const Json jsTags = jsManifest.value("metadata", Json::object())
                            .value("tags", Json::object());
    if (!jsTags.is_object()) {
        strError = "既有清单缺少 tags，无法证明发布意图";
        return false;
    }
    const std::string strEpisode = jsTags.value("online_feedback_episode_id", "");
    std::string strRobot;
    std::string strBatch;
    int64_t i64Attempt = -1;
    if (!detail::parseEpisodeId(strEpisode, strRobot, strBatch, i64Attempt) ||
        strRobot != request.m_strRobotId || strBatch != request.m_strCollectionBatchId ||
        i64Attempt != request.m_i64AttemptIndex) {
        strError = "既有清单的 episode 身份与请求不一致";
        return false;
    }
    if (jsTags.value("online_feedback_raw_sha256", "") != request.m_strRawSha256) {
        strError = "既有清单的 raw 摘要与请求不一致";
        return false;
    }
    out.m_strEpisodeId = strEpisode;
    out.m_strTransferId = jsTags.value("transfer_id", "");
    out.m_jsTags = detail::baseTags(jsTags);
    const auto iterEntries = jsManifest.find("entries");
    if (iterEntries == jsManifest.end() || !iterEntries->is_array()) {
        strError = "既有清单缺少 entries";
        return false;
    }
    const Json *pRaw = nullptr;
    size_t nRaw = 0;
    for (const Json &jsEntry : *iterEntries) {
        if (jsEntry.is_object() && stringOrEmpty(jsEntry, "role") == "raw") {
            ++nRaw;
            pRaw = &jsEntry;
        }
    }
    if (nRaw != 1 || pRaw == nullptr) {
        strError = "既有清单必须恰好有一个 raw 文件";
        return false;
    }
    const std::string strPath = stringOrEmpty(*pRaw, "path");
    const std::string strBlobId = stringOrEmpty(*pRaw, "blob_id");
    const auto optObject = meta.getObject(strBlobId);
    if (strPath.empty() || strBlobId.empty() || !optObject.has_value() ||
        optObject->m_strTenant != strProjectId ||
        optObject->m_eState != ObjectState::kCommitted ||
        optObject->m_strSha256 != request.m_strRawSha256 ||
        optObject->m_u64Size != request.m_u64SizeBytes) {
        strError = "既有清单 raw 的路径/Blob/摘要/字节数与请求不一致";
        return false;
    }
    out.m_strRawPath = strPath;
    out.m_strRawSha256 = optObject->m_strSha256;
    out.m_u64SizeBytes = optObject->m_u64Size;
    return manifestMatchesReservationIntent(meta, strProjectId, jsManifest, out, strError);
}

PublicationCheck checkPublication(MetaState &meta, const std::string &strProjectId,
                                  const std::string &strPackageId, uint64_t u64Version,
                                  const VersionStore &version) {
    PublicationCheck check;
    const auto optReverse =
        meta.getGeneric(MetaState::cfMeta(), packageKey(strProjectId, strPackageId, u64Version));
    if (!optReverse.has_value()) {
        return check;  // 普通包：保持既有发布语义
    }
    check.m_bPresent = true;
    Json jsReverse;
    std::string strError;
    try {
        jsReverse = parseJsonStrict(*optReverse, "反馈预留反向索引");
    } catch (const std::exception &) {
        check.m_bOk = false;
        check.m_strCode = "invalid_state";
        check.m_strMessage = "反馈预留反向索引不可解析，拒绝发布";
        return check;
    }
    if (!jsReverse.is_object() ||
        stringOrEmpty(jsReverse, "project_id") != strProjectId ||
        stringOrEmpty(jsReverse, "package_id") != strPackageId ||
        jsReverse.value("version", uint64_t{0}) != u64Version) {
        check.m_bOk = false;
        check.m_strCode = "invalid_state";
        check.m_strMessage = "反馈预留反向索引与包/版本/项目不一致";
        return check;
    }
    const std::string strEpisodeKey = stringOrEmpty(jsReverse, "episode_key");
    if (strEpisodeKey.empty()) {
        check.m_bOk = false;
        check.m_strCode = "invalid_state";
        check.m_strMessage = "反馈预留反向索引缺少 episode_key";
        return check;
    }
    // 单一权威状态：包/版本只指向 episode 索引；记录正文只从 episode 索引读取。
    const auto optRecord = meta.getGeneric(MetaState::cfMeta(), strEpisodeKey);
    if (!optRecord.has_value()) {
        check.m_bOk = false;
        check.m_strCode = "invalid_state";
        check.m_strMessage = "反馈预留指向的 episode 记录不存在";
        return check;
    }
    if (!reservationFromJson(*optRecord, check.m_reservation, strError)) {
        check.m_bOk = false;
        check.m_strCode = "invalid_state";
        check.m_strMessage = "反馈预留记录不可解析，拒绝发布";
        return check;
    }
    if (check.m_reservation.m_strProjectId != strProjectId ||
        check.m_reservation.m_strPackageId != strPackageId ||
        check.m_reservation.m_u64Version != u64Version) {
        check.m_bOk = false;
        check.m_strCode = "invalid_state";
        check.m_strMessage = "反馈预留记录与包/版本/项目不一致";
        return check;
    }
    const std::string strExpectedKey = episodeKey(
        strProjectId, check.m_reservation.m_strRobotId,
        check.m_reservation.m_strCollectionBatchId,
        check.m_reservation.m_i64AttemptIndex);
    if (strExpectedKey != strEpisodeKey) {
        check.m_bOk = false;
        check.m_strCode = "invalid_state";
        check.m_strMessage = "反馈预留反向索引与规范 episode 身份不一致";
        return check;
    }
    if (check.m_reservation.m_strState != "reserved") {
        check.m_bOk = false;
        check.m_strCode = "invalid_state";
        check.m_strMessage = "反馈预留已发布或状态无效";
        return check;
    }
    if (!version.m_optManifest.has_value()) {
        check.m_bOk = false;
        check.m_strCode = "invalid_state";
        check.m_strMessage = "预留目标缺少清单";
        return check;
    }
    if (!manifestMatchesReservationIntent(meta, strProjectId, *version.m_optManifest,
                                          check.m_reservation, strError)) {
        check.m_bOk = false;
        check.m_strCode = "invalid_manifest";
        check.m_strMessage = strError;
        return check;
    }
    return check;
}

bool buildPublishedReservationWrites(MetaState &meta, const std::string &strProjectId,
                                     const Reservation &reservation,
                                     const std::string &strManifestDigest,
                                     const std::string &strPublishedAt,
                                     std::vector<MetaState::RawWrite> &vWrites,
                                     Json &jsPin) {
    const std::string strKey = episodeKey(
        strProjectId, reservation.m_strRobotId, reservation.m_strCollectionBatchId,
        reservation.m_i64AttemptIndex);
    const auto optExisting = meta.getGeneric(MetaState::cfMeta(), strKey);
    if (!optExisting.has_value()) {
        return false;
    }
    Reservation stored;
    std::string strError;
    if (!reservationFromJson(*optExisting, stored, strError) ||
        stored.m_strProjectId != strProjectId ||
        stored.m_strPackageId != reservation.m_strPackageId ||
        stored.m_u64Version != reservation.m_u64Version ||
        stored.m_strRawSha256 != reservation.m_strRawSha256 ||
        stored.m_u64SizeBytes != reservation.m_u64SizeBytes) {
        return false;
    }
    if (stored.m_strState == "published") {
        if (stored.m_strManifestDigest != strManifestDigest) {
            return false;
        }
    } else if (stored.m_strState != "reserved") {
        return false;
    }
    Reservation published = stored;
    published.m_strState = "published";
    published.m_strManifestDigest = strManifestDigest;
    published.m_strPublishedAt = strPublishedAt;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), strKey,
                                        dumpJson(reservationToJson(published))));
    jsPin = {{"episode_id", published.m_strEpisodeId},
             {"package_id", published.m_strPackageId},
             {"version", published.m_u64Version},
             {"manifest_digest", published.m_strManifestDigest},
             {"package_path", published.m_strRawPath},
             {"sha256", published.m_strRawSha256},
             {"size_bytes", published.m_u64SizeBytes},
             {"transfer_id", published.m_strTransferId},
             {"published_at", published.m_strPublishedAt}};
    return true;
}

std::string applyReserveCommand(MetaState &meta, const Json &jsCmd,
                                const AuthorizeFn &fnAuthorize,
                                bool *pbLegacyNarrowRejection) {
    if (pbLegacyNarrowRejection != nullptr) {
        *pbLegacyNarrowRejection = false;
    }
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    // 授权在 apply 内复核：项目/用户/会话由适配层填入，不信任请求正文的自报身份。
    // - 未携带授权（旧 bearer 或直接构造命令）一律拒绝；不会因可选 workflow 开关未启用
    //   而放宽。
    // - 权限声明必须为空或 data.manage；其余值不允许借用本路由。
    const Json jsAuth = jsCmd.value("request_authorization", Json());
    if (!jsAuth.is_object() ||
        stringOrEmpty(jsAuth, "project_id") != strProjectId ||
        stringOrEmpty(jsAuth, "user_id").empty() ||
        stringOrEmpty(jsAuth, "session_digest").empty()) {
        return applyResult(false, "forbidden", "缺少可复核的项目会话授权",
                           Json::object());
    }
    const std::string strPermission = stringOrEmpty(jsAuth, "permission");
    if (!strPermission.empty() && strPermission != "data.manage") {
        return applyResult(false, "forbidden", "反馈预留只接受 data.manage 权限",
                           Json::object());
    }
    if (!fnAuthorize || !fnAuthorize(strProjectId, stringOrEmpty(jsAuth, "user_id"),
                                     stringOrEmpty(jsAuth, "session_digest"), "data.manage",
                                     jsAuth.value("now_ms", int64_t{0}))) {
        return applyResult(false, "forbidden", "项目写权限或会话在操作生效前已失效",
                           Json::object());
    }
    Reservation request;
    std::string strError;
    if (strProjectId.empty() || !jsCmd.contains("reservation") ||
        !parseReservation(jsCmd["reservation"], request, strError)) {
        return applyResult(false, "invalid_request",
                           strError.empty() ? "缺少项目或预留载荷" : strError,
                           Json::object());
    }
    request.m_strProjectId = strProjectId;
    const std::string strKey = episodeKey(strProjectId, request.m_strRobotId,
                                          request.m_strCollectionBatchId,
                                          request.m_i64AttemptIndex);
    const auto optExisting = meta.getGeneric(MetaState::cfMeta(), strKey);
    // 同一份不抛异常解析器在提交前与 apply 复用：cv26 校验完整接管载荷，cv25 历史日志
    // 只把旧实现会抛异常的窄类确定性转为 invalid_request。窄类标志只服务于解释水位，
    // 公开响应保持普通 invalid_request。
    const bool bStrictAdopt = commandVersionOf(jsCmd) >= kCommandVersion;
    AdoptRequest adopt;
    bool bLegacyNarrowRejection = false;
    const AdoptParse eAdopt =
        parseAdopt(jsCmd, bStrictAdopt, adopt, strError, &bLegacyNarrowRejection);
    if (eAdopt == AdoptParse::kInvalid) {
        if (pbLegacyNarrowRejection != nullptr && !bStrictAdopt && bLegacyNarrowRejection) {
            *pbLegacyNarrowRejection = true;
        }
        return applyResult(false, "invalid_request", strError, Json::object());
    }

    // 读取既有预留并核对权威版本状态；重放/接管共用。
    const auto fnReadExisting = [&](Reservation &existing) -> std::string {
        if (!reservationFromJson(*optExisting, existing, strError)) {
            return applyResult(false, "invalid_state", "反馈预留记录不可解析",
                               Json::object());
        }
        if (!sameReservationIdentity(existing, request)) {
            return applyResult(false, "feedback_episode_conflict",
                               "同一 episode 身份已预留不同的原始字节",
                               Json{{"episode_id", existing.m_strEpisodeId},
                                    {"raw_sha256", existing.m_strRawSha256},
                                    {"size_bytes", existing.m_u64SizeBytes}});
        }
        return std::string();
    };
    const auto fnResponseExisting = [&](const Reservation &existing,
                                        const AdoptRequest *pStrictAdopt) -> std::string {
        const auto optVersion = meta.getPackageVersion(existing.m_strPackageId,
                                                       existing.m_u64Version);
        if (!optVersion.has_value()) {
            return applyResult(false, "invalid_state", "反馈预留引用的版本不存在",
                               Json::object());
        }
        const VersionStore version = versionFromJson(*optVersion);
        if (existing.m_strState == "published") {
            if (version.m_strState != "PUBLISHED" ||
                version.m_strManifestDigest != existing.m_strManifestDigest) {
                return applyResult(false, "invalid_state",
                                   "反馈预留记录与已发布版本不一致", Json::object());
            }
        } else if (existing.m_strState == "reserved") {
            if (version.m_strState != "DRAFT") {
                return applyResult(false, "invalid_state",
                                   "反馈预留记录与草稿版本状态不一致", Json::object());
            }
        } else {
            return applyResult(false, "invalid_state", "反馈预留状态无效", Json::object());
        }
        // cv26：普通预留的登记记录在 Version 写入固定 Manifest 后摘要仍为空（响应本来就
        // 从 Version 派生 manifest_set/digest）。因此必须用同一份已读取的 Version 核实固定
        // 摘要：DRAFT 已写清单/摘要同样合法，摘要不符或缺少固定清单则拒绝。
        if (pStrictAdopt != nullptr) {
            if (!version.m_optManifest.has_value() ||
                !isLowerHex(version.m_strManifestDigest, 64) ||
                version.m_strManifestDigest != pStrictAdopt->m_strManifestDigest) {
                return applyResult(false, "invalid_state",
                                   "接管摘要与既有版本固定清单不一致", Json::object());
            }
        }
        return applyResult(true, "ok", "",
                           parseJsonStrict(responseForReservation(existing, &version, true),
                                           "预留响应"));
    };

    if (eAdopt == AdoptParse::kValid) {
        // P1 旧包接管：必须有可验证的固定清单与摘要（PUBLISHED 或升级前已写清单的
        // DRAFT）。裸 DRAFT 不接管，另建 cv25/26 预留后保持旧草稿未发布。
        const std::string &strAdoptPkg = adopt.m_strPackageId;
        const uint64_t u64AdoptVersion = adopt.m_u64Version;
        const std::string &strAdoptDigest = adopt.m_strManifestDigest;
        if (optExisting.has_value()) {
            Reservation existing;
            const std::string strReplay = fnReadExisting(existing);
            if (!strReplay.empty()) return strReplay;
            if (existing.m_strPackageId != strAdoptPkg ||
                existing.m_u64Version != u64AdoptVersion) {
                return applyResult(false, "feedback_episode_conflict",
                                   "同一 episode 身份已由其他包接管",
                                   Json{{"episode_id", request.m_strEpisodeId}});
            }
            // cv26：在 fnResponseExisting 读取的同一份 Version 上核实固定摘要；
            // cv25 历史 replay 保持原样（不额外比较摘要）。
            return fnResponseExisting(existing, bStrictAdopt ? &adopt : nullptr);
        }
        const auto optPackage = readPackageMetaStrict(meta, strAdoptPkg);
        if (!optPackage.has_value() ||
            packageFromJson(*optPackage).m_strProjectId != strProjectId) {
            return applyResult(false, "not_found", "接管包不存在", Json::object());
        }
        const auto optVersion = meta.getPackageVersion(strAdoptPkg, u64AdoptVersion);
        if (!optVersion.has_value()) {
            return applyResult(false, "not_found", "接管版本不存在", Json::object());
        }
        const VersionStore version = versionFromJson(*optVersion);
        if (version.m_strState != "PUBLISHED" && version.m_strState != "DRAFT") {
            return applyResult(false, "invalid_state", "接管版本状态不可接管",
                               Json::object());
        }
        // 必须同时具备固定清单与 64 位摘要；PUBLISHED/DRAFT 都一样，否则无法证明身份/字节。
        if (!version.m_optManifest.has_value() ||
            !isLowerHex(version.m_strManifestDigest, 64)) {
            return applyResult(false, "invalid_state",
                               "接管版本缺少可验证的固定清单/摘要", Json::object());
        }
        if (strAdoptDigest.empty() || version.m_strManifestDigest != strAdoptDigest) {
            return applyResult(false, "invalid_state", "接管固定摘要不一致", Json::object());
        }
        // 反向索引必须缺失或指向本 episode；被别的 episode 占用时拒绝，避免歧义接管。
        const auto optReverse = meta.getGeneric(
            MetaState::cfMeta(), packageKey(strProjectId, strAdoptPkg, u64AdoptVersion));
        if (optReverse.has_value()) {
            Json jsReverse;
            try {
                jsReverse = parseJsonStrict(*optReverse, "反馈预留反向索引");
            } catch (const std::exception &) {
                return applyResult(false, "invalid_state", "反向索引不可解析", Json::object());
            }
            if (stringOrEmpty(jsReverse, "episode_key") != strKey) {
                return applyResult(false, "feedback_episode_conflict",
                                   "接管包已被其他 episode 占用", Json::object());
            }
        }
        Reservation adopted = request;
        if (!deriveIntentFromManifest(meta, strProjectId, *version.m_optManifest,
                                      request, adopted, strError)) {
            return applyResult(false, "invalid_manifest", strError, Json::object());
        }
        adopted.m_strPackageId = strAdoptPkg;
        adopted.m_u64Version = u64AdoptVersion;
        adopted.m_strState = version.m_strState == "PUBLISHED" ? "published" : "reserved";
        adopted.m_strManifestDigest = version.m_strManifestDigest;
        adopted.m_strCreatedAt = version.m_strCreatedAt;
        if (adopted.m_strState == "published") {
            adopted.m_strPublishedAt = version.m_strPublishedAt.value_or(std::string());
        }
        std::vector<MetaState::RawWrite> vWrites;
        vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), strKey,
                                            dumpJson(reservationToJson(adopted))));
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), packageKey(strProjectId, strAdoptPkg, u64AdoptVersion),
            reversePointerJson(strProjectId, adopted)));
        // 接管也要保证 canonical package 项目索引存在（P1 包通常已有；空值幂等）。
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), keyPkgIndex(strProjectId, strAdoptPkg), std::string()));
        if (!meta.applyBatch(vWrites)) {
            return applyStorageFailureResult("反馈旧包接管落盘失败");
        }
        // 接管的是既有包/版本，不是本次新分配：回执 claimed=true，HTTP 200。
        return applyResult(true, "ok", "",
                           parseJsonStrict(responseForReservation(adopted, &version, true),
                                           "预留响应"));
    }

    if (optExisting.has_value()) {
        Reservation existing;
        const std::string strReplay = fnReadExisting(existing);
        if (!strReplay.empty()) return strReplay;
        return fnResponseExisting(existing, nullptr);
    }

    // 新预留：包、草稿版本、episode 索引与反向索引必须同一批落盘。
    PackageStore packageEntry = packageFromJson(stringOrEmpty(jsCmd, "package_json"));
    VersionStore version = versionFromJson(stringOrEmpty(jsCmd, "version_json"));
    if (packageEntry.m_strPackageId.empty() || packageEntry.m_strProjectId != strProjectId ||
        version.m_strPackageId != packageEntry.m_strPackageId ||
        version.m_u64Version != 1 || version.m_strState != "DRAFT" ||
        version.m_u64ExpectedParent != 0 || version.m_optManifest.has_value() ||
        packageEntry.m_u64NextVersion != 2 || packageEntry.m_u64LatestVersion != 0) {
        return applyResult(false, "invalid_request", "预留的命令包/版本形状非法",
                           Json::object());
    }
    if (meta.getPackageMeta(packageEntry.m_strPackageId).has_value()) {
        return applyResult(false, "invalid_state", "预留包已存在", Json::object());
    }
    Reservation reserved = request;
    reserved.m_strPackageId = packageEntry.m_strPackageId;
    reserved.m_u64Version = version.m_u64Version;
    reserved.m_strState = "reserved";
    reserved.m_strCreatedAt = packageEntry.m_strCreatedAt;
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        keyPackageMeta(packageEntry.m_strPackageId),
                                        packageToJson(packageEntry)));
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        keyPackageVersion(packageEntry.m_strPackageId,
                                                          version.m_u64Version),
                                        dumpJson(versionToJson(version, 0))));
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), strKey,
                                        dumpJson(reservationToJson(reserved))));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        packageKey(strProjectId, reserved.m_strPackageId, reserved.m_u64Version),
        reversePointerJson(strProjectId, reserved)));
    // 与 canonical create_package 同批维护 pkgidx/<project>/<package>；否则
    // GET /v1/packages 的索引分页看不到预留包，即使 raw 已发布可读。
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyPkgIndex(strProjectId, reserved.m_strPackageId),
        std::string()));
    if (!meta.applyBatch(vWrites)) {
        return applyStorageFailureResult("反馈预留落盘失败");
    }
    return applyResult(true, "ok", "",
                       parseJsonStrict(responseForReservation(reserved, &version, false),
                                       "预留响应"));
}
}  // namespace feedback_reservation

std::string DistributedEngine::applyPublishVersion(const Json &jsCmd) {
    // 历史 op（cv=1），不含工作区冻结检查。
    //
    // 升级前写下的日志重放时维持当时语义（§5.1 历史命令语义保留），新发布走 cv=6 的
    // publish_version_v3。
    return applyPublishVersionChecked(jsCmd, false);
}

std::string DistributedEngine::applyPublishVersionV2(const Json &jsCmd) {
    return applyPublishVersionChecked(jsCmd, true);
}

std::string DistributedEngine::applyPublishVersionChecked(const Json &jsCmd,
                                                          bool bCheckWorkspaceFreeze) {
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一幂等键的请求内容不同",
                           Json::object());
    }
    // cv45：先证明 marker 再允许回放；无 marker 的 CV45 发布不能借旧回执伪装成功。
    // 低 CV 历史回执仍先回放，随后再按 marker 决定是否拒绝。
    lineage::AtomicOutboxGateState lineageGate;
    std::string strLineageGateError;
    const bool bCv45Command = commandVersionOf(jsCmd) >= cmd::kAtomicOutboxCommandVersion;
    if (bCv45Command) {
        if (!lineage::readAtomicOutboxGate(*m_meta, lineageGate, strLineageGateError)) {
            return applyStorageFailureResult(strLineageGateError);
        }
        if (!lineageGate.m_bMarker) {
            return applyResult(false, lineage::kAtomicOutboxRequiredCode,
                               "原子 outbox 尚未激活，拒绝 cv45 发布", Json::object());
        }
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    if (!bCv45Command) {
        if (!lineage::readAtomicOutboxGate(*m_meta, lineageGate, strLineageGateError)) {
            return applyStorageFailureResult(strLineageGateError);
        }
        if (lineageGate.m_bMarker) {
            return applyResult(false, lineage::kAtomicOutboxRequiredCode,
                               "原子 outbox 已激活，发布必须使用精确 cv45", Json::object());
        }
    }
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const int nVersion = jsCmd.value("version", 0);
    // package_id 必须与记录里的一致（项目记录解出空串）。
    const auto optPkgRaw = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPkgRaw.has_value()) {
        return applyResult(false, "not_found", "数据包不存在", Json::object());
    }
    PackageStore packageEntry = packageFromJson(*optPkgRaw);
    if (packageEntry.m_strProjectId != strProjectId) {
        return applyResult(false, "not_found", "数据包不存在", Json::object());
    }
    const auto optRaw =
        m_meta->getPackageVersion(strPackageId, static_cast<uint64_t>(nVersion));
    if (!optRaw.has_value()) {
        return applyResult(false, "not_found", "版本不存在", Json::object());
    }
    VersionStore version = versionFromJson(*optRaw);
    if (version.m_strState != "DRAFT") {
        // 同幂等键的并发或重放：第一个请求已把版本推进为 PUBLISHED。
        //
        // - 后续请求在状态机入口被拒会误报 409。
        // - 只要幂等记录已存在（同键同内容）就直接返回原结果：幂等语义要求重放返回首次
        //   的响应。
        const std::string strIdemKey = stringOrEmpty(jsCmd, "idempotency_key");
        if (!strIdemKey.empty()) {
            if (const auto optCached = m_meta->getIdempotency(strProjectId, strIdemKey);
                optCached.has_value()) {
                Json jsReplay;
                try {
                    jsReplay = parseJsonStrict(optCached->second, "replay");
                } catch (const std::exception &) {
                    jsReplay = Json::object();
                }
                return applyResult(true, "ok", "", jsReplay);
            }
        }
        return applyResult(false, "invalid_state", "非草稿不可发布", Json::object());
    }
    // 发布头竞争在状态机内裁决：expected_parent 必须等于当前 latest。
    if (version.m_u64ExpectedParent != packageEntry.m_u64LatestVersion) {
        return applyResult(false, "version_conflict", "发布头已变化", Json::object());
    }
    // 摘要在 apply 内按状态机当前版本校验（Raft §5 条件更新）。
    //
    // 调用方看到的 manifest_digest 可能已陈旧（setManifest 并发改写了清单）；不校验会把
    // 命令里的旧版本体写回，覆盖新 Manifest。
    const std::string strExpectedDigest = stringOrEmpty(jsCmd, "manifest_digest");
    if (strExpectedDigest.empty() ||
        strExpectedDigest != version.m_strManifestDigest) {
        logWarn("diag.publish_digest_mismatch",
                {{"pkg", strPackageId}, {"v", nVersion},
                 {"expected", strExpectedDigest}, {"stored", version.m_strManifestDigest},
                 {"state", version.m_strState}});
        return applyResult(false, "version_conflict", "manifest_digest 不一致",
                           Json::object());
    }
    // §4.2：发布 apply 再复核同样的 Blob 条件（存在、属本项目、状态 COMMITTED）。
    //
    // - 错误路径在任何写入之前返回：不写 PUBLISHED、latest_version 与幂等成功缓存。
    // - 与 Manifest 写入一样只在 safe_blob_gc 启用后生效；启用前重放旧日志维持历史语义。
    if (m_meta->safeBlobGcEnabled() && version.m_optManifest.has_value()) {
        const std::string strBad = validateManifestBlobs(strProjectId, *version.m_optManifest);
        if (!strBad.empty()) {
            return applyResult(false, "invalid_manifest", strBad, Json::object());
        }
    }
    // 线上反馈预留目标：普通发布路径必须先核对首个发布意图。
    //
    // - 只有写入过 `reserve_feedback_raw_v1`（cv=25）的目标才有预留记录；旧日志与普通包
    //   不经过该分支，既有发布语义不变。
    // - 预留目标的 raw 路径/摘要/大小/tags 与当前 Manifest、Blob 实际字节不一致时
    //   在任何写入之前拒绝，不能借普通发布把预留目标换成别的原始文件。
    feedback_reservation::PublicationCheck feedbackCheck;
    if (version.m_optManifest.has_value()) {
        feedbackCheck = feedback_reservation::checkPublication(
            *m_meta, strProjectId, strPackageId, version.m_u64Version, version);
        if (feedbackCheck.m_bPresent && !feedbackCheck.m_bOk) {
            return applyResult(false, feedbackCheck.m_strCode, feedbackCheck.m_strMessage,
                               Json::object());
        }
    }
    // 标注工作区的源包 raw 冻结（cv=3）。
    //
    // - 工作区存在时，候选版本的 raw 映射摘要必须等于工作区首次准备时冻结的值。工作区先
    //   建立，则改变 raw 的新发布被拒。
    // - 只改 annotation、auxiliary 与元数据（raw 映射不变）仍可发布。
    // - 没有工作区的普通包保持原发布规则，不扩大为首次发布后永久禁止更换 raw。
    // - 工作区记录不可解析时 fail-closed（503 database_unavailable）：在任何写入之前返回，
    //   不当成没有工作区继续发布，否则会用坏工作区把原始映射换掉。
    if (bCheckWorkspaceFreeze) {
        const auto optWorkspaceRaw = m_meta->getGeneric(
            MetaState::cfMeta(), keyAnnotationWorkspace(strProjectId, strPackageId));
        if (optWorkspaceRaw.has_value()) {
            const auto optWorkspace = decodeAnnotationWorkspace(*optWorkspaceRaw);
            if (!optWorkspace.has_value()) {
                // fail-closed 同时保持确定性：坏工作区是业务条件，重放同样失败。
                //
                // - 必须让 lastApplied 正常前进；报成 storage_failure 会让 Raft 认为状态机
                //   未落盘，停在同一条日志上永久重试，整个节点无法再提交写入。
                // - Leader 把该 code 映射成 503（工作区不可判定），既不放行发布，也不把
                //   节点卡住。
                return applyResult(false, "workspace_unreadable", "标注工作区记录不可解析",
                                   Json::object());
            }
            if (!version.m_optManifest.has_value()) {
                return applyResult(false, "invalid_state", "候选版本缺少清单", Json::object());
            }
            const std::string strCandidateRaw =
                rawMappingDigest((*version.m_optManifest)["entries"]);
            if (optWorkspace->m_strRawDigest.empty() ||
                strCandidateRaw != optWorkspace->m_strRawDigest) {
                return applyResult(false, "invalid_state",
                                   "源包原始映射指纹与标注工作区不一致", Json::object());
            }
        }
    }
    // PUBLISHED 状态与 published_at 由命令携带，apply 不读时钟。
    //
    // 清单内容以状态机当前版本为准，不信任命令里的版本体：命令里的版本体只提供确定性的
    // published_at。旧发布请求拿陈旧摘要重放已被上面的校验拒绝，走到这里说明命令与当前
    // Manifest 一致。
    VersionStore published = version;
    const std::string strVersionJsonForApply = stringOrEmpty(jsCmd, "version_json");
    const VersionStore publishedHint =
        versionFromJson(strVersionJsonForApply.empty() ? "{}" : strVersionJsonForApply);
    published.m_strPublishedAt = publishedHint.m_strPublishedAt;
    published.m_strState = "PUBLISHED";
    if (published.m_strPublishedAt.has_value() != true || published.m_strPublishedAt->empty()) {
        return applyResult(false, "invalid_request", "缺少发布时间", Json::object());
    }
    const std::string strPackageJsonForApply = stringOrEmpty(jsCmd, "package_json");
    PackageStore updated =
        packageFromJson(strPackageJsonForApply.empty() ? "{}" : strPackageJsonForApply);
    updated.m_strPackageId = packageEntry.m_strPackageId;
    updated.m_strProjectId = packageEntry.m_strProjectId;
    updated.m_u64NextVersion = packageEntry.m_u64NextVersion;
    updated.m_u64LatestVersion = version.m_u64Version;
    const std::string strVersionJson =
        dumpJson(versionToJson(published, updated.m_u64LatestVersion));
    Json jsResponse = {{"package_id", strPackageId},
                       {"version", static_cast<uint64_t>(nVersion)},
                       {"state", "PUBLISHED"},
                       {"latest_version", updated.m_u64LatestVersion},
                       {"published_at", *published.m_strPublishedAt}};
    // Blob 唯一归属：发布即并入，同一对象只能属于一个数据包，同包的后续版本可继续引用。
    //
    // - 冲突在任何写入之前以业务失败返回，不部分落盘。
    // - 归属记录与 PUBLISHED 状态、幂等记录同一 WriteBatch，崩溃不会出现已发布但文件仍
    //   可被别的包占用的状态。
    std::vector<MetaState::RawWrite> vOwnerWrites;
    const bool bSourceManifest = stringOrEmpty(jsCmd, "op") == cmd::kPublishVersionV3;
    const auto setSourceBlobs = bSourceManifest ? sourceBlobIds(*m_meta, version, strProjectId)
                                              : std::set<std::string>();
    if (version.m_optManifest.has_value()) {
        const Json &jsManifest = *version.m_optManifest;
        if (jsManifest.contains("entries") && jsManifest["entries"].is_array()) {
            for (const auto &jsEntry : jsManifest["entries"]) {
                const std::string strBlobId = stringOrEmpty(jsEntry, "blob_id");
                if (strBlobId.empty()) {
                    continue;
                }
                const auto optOwnerRaw =
                    m_meta->getGeneric(MetaState::cfMeta(), MetaState::keyBlobOwner(strBlobId));
                if (optOwnerRaw.has_value()) {
                    Json jsOwner;
                    try {
                        jsOwner = parseJsonStrict(*optOwnerRaw, "BlobOwner");
                    } catch (const std::exception &) {
                        return applyResult(false, "invalid_state",
                                           "Blob 归属记录不可解析，拒绝发布", Json::object());
                    }
                    const std::string strOwnerPackage = stringOrEmpty(jsOwner, "package_id");
                    bool bAllowed = strOwnerPackage.empty() || strOwnerPackage == strPackageId;
                    if (!bAllowed && bSourceManifest) {
                        bAllowed = setSourceBlobs.contains(strBlobId);
                    } else if (!bAllowed && version.m_optSource.has_value() &&
                        (*version.m_optSource).is_object()) {
                        bAllowed = (*version.m_optSource).value("package_id", std::string()) ==
                                   strOwnerPackage;
                    }
                    if (!bAllowed) {
                        return applyResult(false, "blob_owned",
                                           "Blob 已被其他数据包占用: " + strBlobId,
                                           Json{{"blob_id", strBlobId},
                                                {"package_id", strOwnerPackage}});
                    }
                    continue;  // 同包/派生携带：归属不变
                }
                vOwnerWrites.push_back(MetaState::rawPut(
                    MetaState::cfMeta(), MetaState::keyBlobOwner(strBlobId),
                    dumpJson(Json{{"blob_id", strBlobId},
                                  {"project_id", strProjectId},
                                  {"package_id", strPackageId},
                                  {"version", static_cast<uint64_t>(nVersion)},
                                  {"owned_at", *published.m_strPublishedAt}})));
            }
        }
    }
    // cv45：发布是 native producer。marker 激活后只接受精确 cv45；enabled=false 时
    // 不写 outbox（§11.1），enabled=true 时必须携带固定到本次包/版本的 platform_package。
    // 低 CV 且 marker=false 时保持历史 outbox 行为；CV45/激活后仅在 enabled=true 时
    // 要求事实并写 outbox。enabled=false 不累积 outbox（§11.1）。
    const bool bWriteOutbox = !lineageGate.m_bMarker || lineageGate.m_bEnabled;
    if (lineageGate.m_bMarker && lineageGate.m_bEnabled) {
        if (!version.m_optManifest.has_value()) {
            return applyResult(false, "lineage_projection_required",
                               "cv45 发布缺少不可变 Manifest，不能证明平台包事实",
                               Json::object());
        }
        std::string strFactError;
        if (!validatePlatformPackageFact(
                jsCmd, strPackageId, static_cast<uint64_t>(nVersion),
                *version.m_optManifest, version.m_strManifestDigest, strFactError)) {
            return applyResult(false, "lineage_projection_required", strFactError,
                               Json::object());
        }
    }
    // 同 alloc：业务结果与幂等记录同一 WriteBatch，崩溃不分叉。
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        keyPackageVersion(strPackageId, version.m_u64Version),
                                        strVersionJson));
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyPackageMeta(strPackageId),
                                        packageToJson(updated)));
    vWrites.insert(vWrites.end(), vOwnerWrites.begin(), vOwnerWrites.end());
    // 预留 pin 与 PUBLISHED、Blob 归属、幂等记录同一批落盘：不存在"已发布但索引仍是
    // reserved"的持久窗口。预留记录本身不可改写原始路径/摘要/tags，这里只推进状态。
    if (feedbackCheck.m_bPresent) {
        Json jsPin;
        if (!feedback_reservation::buildPublishedReservationWrites(
                *m_meta, strProjectId, feedbackCheck.m_reservation, strExpectedDigest,
                *published.m_strPublishedAt, vWrites, jsPin)) {
            return applyResult(false, "invalid_state", "反馈预留记录不可解析，拒绝发布",
                               Json::object());
        }
        jsResponse["feedback"] = jsPin;
    }
    const std::string strIdempotencyKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (!strIdempotencyKey.empty()) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfIdempotency(), keyIdempotency(strProjectId, strIdempotencyKey),
            dumpJson({{"status", 200},
                      {"response", dumpJson(jsResponse)},
                      {"fingerprint", stringOrEmpty(jsCmd, "idempotency_fingerprint")},
                      {"created_at_ms", jsCmd.value("idempotency_created_at_ms", int64_t{0})},
                      {"tenant", strProjectId},
                      {"key", strIdempotencyKey}})));
    }
    if (bWriteOutbox) {
        const Json vOutbox = jsCmd.value("lineage_outbox", Json::array());
        const bool bStrictOutbox = lineageGate.m_bMarker && lineageGate.m_bEnabled;
        if (bStrictOutbox && vOutbox.size() != 1) {
            return applyResult(false, "lineage_projection_required",
                               "cv45 发布 outbox 数量与校验结果不一致", Json::object());
        }
        for (const Json &jsEntry : vOutbox) {
            const std::string strOutboxId = stringOrEmpty(jsEntry, "outbox_id");
            const bool bValidEntry =
                jsEntry.is_object() && strOutboxId.size() == 32 &&
                jsEntry.contains("fact") && jsEntry["fact"].is_object() &&
                (!bStrictOutbox ||
                 strOutboxId ==
                     sha256Hex(canonicalJson(jsEntry["fact"])).substr(0, 32));
            if (!bValidEntry) {
                if (bStrictOutbox) {
                    return applyResult(false, "lineage_projection_required",
                                       "cv45 发布 outbox 条目在批次前校验失败",
                                       Json::object());
                }
                // 激活前的历史语义保持：畸形 outbox 条目仍按旧行为跳过。
                continue;
            }
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(),
                "lineage/outbox/" + encodeSegment(strProjectId) + "/" + strOutboxId,
                dumpJson(jsEntry)));
        }
    }
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("发布落盘失败");
    }
    logWarn("diag.publish_ok", {{"pkg", strPackageId}, {"v", nVersion}});
    return applyResult(true, "ok", "", jsResponse);
}

std::string DistributedEngine::applyDeletePackageVersion(const Json &jsCmd) {
    // 字段级版本墓碑（cv=3）。命令只带定位与 Leader 决定的 deleted_at，不接收整份旧版本
    // JSON。
    //
    // - 旧的 put_package_version 路径把 Leader 预读的整份记录（含旧 Manifest 与旧
    //   latest_version）写回，与 setManifest、publish 交错时会用旧清单覆盖刚写入的新清单。
    // - 这里以状态机当前记录为底，只改 state 与 deleted_at，其余字段（Manifest、摘要、
    //   发布头快照）原样保留。
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const uint64_t u64Version = jsCmd.value("version", 0ULL);
    const std::string strDeletedAt = stringOrEmpty(jsCmd, "deleted_at");
    if (workflow::versionPinned(*m_meta, strPackageId, u64Version))
        return applyResult(false, "referenced_by_training_snapshot", "版本被固定交付清单引用，不能删除", Json::object());
    // 归属先于版本存在性：跨项目请求一律 404（与 setManifest/publish/getVersion 同口径）。
    const auto optPkg = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPkg.has_value() || packageFromJson(*optPkg).m_strProjectId != strProjectId) {
        return applyResult(false, "not_found", "数据包不存在", Json::object());
    }
    const auto optRaw = m_meta->getPackageVersion(strPackageId, u64Version);
    if (!optRaw.has_value()) {
        return applyResult(false, "not_found", "版本不存在", Json::object());
    }
    VersionStore version = versionFromJson(*optRaw);
    if (version.m_strState == "DELETED" || version.m_strState == "PURGED") {
        // 已是墓碑：保持幂等，也不重设删除时间（重设会让"何时删除"随重试漂移）。
        return applyResult(true, "ok", "",
                           Json{{"state", version.m_strState},
                                {"deleted", false},
                                {"deleted_at", version.m_strDeletedAt.value_or(std::string())}});
    }
    // 证据与源数据保护：活动质检流转引用的版本不能删除。
    // - 放在墓碑幂等分支之后：已删除版本的重试仍按幂等成功返回，不因后到的流转改判。
    // - 训练 pin 先判，固定交付清单仍优先报告 referenced_by_training_snapshot。
    std::string strHolder;
    if (workflow::versionReferencedByActiveQualityFlow(*m_meta, strProjectId, strPackageId,
                                                       u64Version, strHolder))
        return applyResult(false, "referenced_by_quality_flow",
                           "版本被进行中的质检流转引用（" + strHolder + "），不能删除",
                           Json::object());
    // AI 任务 pin 与训练/质检引用同级：只检查当前 (project,package,version)，
    // 不扫描无关 Blob；读取/解析失败 fail-closed，绝不把存储错误当成未引用。
    const ai::AiVersionPinResult aiPin =
        ai::checkAiVersionPinned(*m_meta, strProjectId, strPackageId, u64Version);
    if (aiPin.m_eStatus == ai::AiVersionPinStatus::kStorageFailure) {
        return applyStorageFailureResult("AI pin 检查失败，拒绝删除版本");
    }
    if (aiPin.m_eStatus == ai::AiVersionPinStatus::kPinned) {
        return applyResult(false, "referenced_by_ai_task",
                           "版本被 AI 任务引用（" + aiPin.m_strHolder + "），不能删除",
                           Json::object());
    }
    version.m_strState = "DELETED";
    version.m_strDeletedAt = strDeletedAt;
    const uint64_t u64Latest = packageFromJson(*optPkg).m_u64LatestVersion;
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        keyPackageVersion(strPackageId, u64Version),
                                        dumpJson(versionToJson(version, u64Latest))));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("版本墓碑落盘失败");
    }
    return applyResult(true, "ok", "",
                       Json{{"state", "DELETED"}, {"deleted", true}, {"deleted_at", strDeletedAt}});
}

std::string DistributedEngine::applyClaimConversion(const Json &jsCmd) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strTaskId = stringOrEmpty(jsCmd, "task_id");
    const std::string strWorkerId = stringOrEmpty(jsCmd, "worker_id");
    const auto optRaw = m_meta->getConversion(strTaskId);
    if (!optRaw.has_value()) {
        return applyResult(false, "not_found", "转换任务不存在", Json::object());
    }
    Json js;
    try {
        js = parseJsonStrict(*optRaw, "task");
    } catch (const std::exception &) {
        return applyResult(false, "not_found", "转换任务不存在", Json::object());
    }
    if (stringOrEmpty(js, "project_id") != strProjectId) {
        return applyResult(false, "not_found", "转换任务不存在", Json::object());
    }
    // 能力复核（cv=10）：任务冻结了 required_capabilities 时，只有 claim_conversion_v2
    // 携带的声明覆盖它们才允许领取。复核先于状态机分支，因此重放同一命令得到同一判定；
    // 不匹配时不写 task_json、不写幂等记录，任务保持原状（QUEUED 时 attempts 不变）。
    if (js.contains("required_capabilities") &&
        (stringOrEmpty(jsCmd, "op") != cmd::kClaimConversionV2 ||
         !conversionCapabilitiesMatch(js["required_capabilities"],
                                      jsCmd.value("capabilities", Json())))) {
        return applyResult(false, "capability_mismatch", "Worker 能力与任务要求不匹配",
                           Json::object());
    }
    // 条件领取：只有 QUEUED 能被领取。
    //
    // - 已被领取的重放返回已领取结果，同一 worker 重复 claim 幂等。
    // - 其他 worker 收到 conflict。
    if (stringOrEmpty(js, "state") == "RUNNING") {
        if (stringOrEmpty(js, "worker_id") == strWorkerId) {
            return applyResult(true, "ok", "", js);
        }
        return applyResult(false, "version_conflict", "任务已被其他 Worker 领取",
                           Json::object());
    }
    if (stringOrEmpty(js, "state") != "QUEUED") {
        return applyResult(false, "invalid_state", "任务不在可领取状态", Json::object());
    }
    Json jsNext = parseJsonStrict(jsCmd.value("task_json", "{}"), "task");
    // 归属与状态以状态机内读取为准；命令里的时间戳与 attempts 采用 Leader 预填值。
    jsNext["project_id"] = stringOrEmpty(js, "project_id");
    jsNext["task_id"] = strTaskId;
    jsNext["state"] = "RUNNING";
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), keyConversion(strTaskId), dumpJson(jsNext)));
    workflow::appendTaskState(*m_meta, jsNext, vWrites);
    // 领取的幂等记录写进同一 WriteBatch。
    //
    // Worker 重试 claim 时由 apply 直接返回已领取结果，不依赖 apply 之外的本地写，那一步在
    // 崩溃时会丢失。
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strProjectId, "claim/" + strTaskId),
        dumpJson({{"status", 200}, {"response", dumpJson(jsNext)}})));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("领取落盘失败");
    }
    return applyResult(true, "ok", "", jsNext);
}

std::string DistributedEngine::applyTransitionConversion(const Json &jsCmd) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strTaskId = stringOrEmpty(jsCmd, "task_id");
    const auto optRaw = m_meta->getConversion(strTaskId);
    if (!optRaw.has_value()) {
        return applyResult(false, "not_found", "转换任务不存在", Json::object());
    }
    Json js;
    try {
        js = parseJsonStrict(*optRaw, "task");
    } catch (const std::exception &) {
        return applyResult(false, "not_found", "转换任务不存在", Json::object());
    }
    if (stringOrEmpty(js, "project_id") != strProjectId) {
        return applyResult(false, "not_found", "转换任务不存在", Json::object());
    }
    // 流转目标状态由命令携带；状态机只校验当前是否允许流转。
    Json jsNext;
    try {
        jsNext = parseJsonStrict(jsCmd.value("task_json", "{}"), "task");
    } catch (const std::exception &) {
        return applyResult(false, "invalid_request", "任务记录不合法", Json::object());
    }
    const std::string strFrom = stringOrEmpty(js, "state");
    const std::string strTo = stringOrEmpty(jsNext, "state");
    const uint64_t u64CommandVersion = commandVersionOf(jsCmd);
    const bool bStateConsistent =
        u64CommandVersion >= cmd::kStateConsistencyCommandVersion;
    const bool bRecovery = jsCmd.value("recovery", false);
    // 回收命令基于扫描时的快照（整份任务状态、当时的租约与持有者），必须在状态机内做 CAS。
    //
    // - 扫描到 apply 之间，原持有者可能已心跳续租，任务可能已被重新领取。
    // - 直接按快照落盘会用陈旧状态覆盖新状态：在跑任务被重排或误判为 FAILED。
    // - 因此回收命令携带 expected_lease_expires_ms 与 expected_worker_id。
    // - 字段缺省表示升级前写入的旧格式命令，保持原有放行语义：跨版本节点重放同一条日志
    //   必须得到相同状态（先例见 testLegacySubmitCommandAccepted）。
    if (bRecovery && jsCmd.contains("expected_lease_expires_ms")) {
        const int64_t i64ExpectedLease = jsCmd.value("expected_lease_expires_ms", int64_t{-1});
        const std::string strExpectedWorker = stringOrEmpty(jsCmd, "expected_worker_id");
        if (js.value("lease_expires_ms", int64_t{0}) != i64ExpectedLease ||
            stringOrEmpty(js, "worker_id") != strExpectedWorker) {
            return applyResult(false, "stale_recovery",
                               "租约已被持有者续期，回收命令基于过期快照", Json::object());
        }
    }
    // 回收命令必须携带 Leader 取得的 now_ms，且状态机记录的租约确已到期
    // （lease_expires_ms <= now_ms）才允许回收。
    //
    // - 只比较租约值与 worker、不比较时间的话，某节点墙钟比 Leader 快几分钟就能回收仍有
    //   效的租约：任务被重排给另一个 Worker，原 Worker 的心跳与完成全部 409。
    // - 缺 now_ms 的旧格式命令跳过校验，保持重放兼容。
    if (bRecovery && jsCmd.contains("now_ms")) {
        const int64_t i64RecoveryNow = jsCmd.value("now_ms", int64_t{0});
        const int64_t i64Lease = js.value("lease_expires_ms", int64_t{0});
        if (i64Lease > i64RecoveryNow) {
            return applyResult(false, "lease_still_valid", "租约尚未到期，回收命令基于本机时钟提前",
                               Json::object());
        }
    }
    // 幂等：取消对已 CANCELED 的任务重复调用返回 200（api.md：cancel 幂等）。
    const bool bNoopCancel = strFrom == "CANCELED" && strTo == "CANCELED";
    bool bAllowed = bNoopCancel;
    if (strFrom == "RUNNING" &&
        (strTo == "RUNNING" || strTo == "SUCCEEDED" || strTo == "FAILED" ||
         strTo == "CANCELED")) {
        bAllowed = true;
    } else if (strFrom == "QUEUED" && strTo == "CANCELED") {
        bAllowed = true;
    } else if (bRecovery && strFrom == "RUNNING" &&
               (strTo == "QUEUED" || strTo == "FAILED")) {
        // 维护循环的租约回收：原持有者已失联，允许重排或判失败。
        bAllowed = true;
    }
    if (!bAllowed) {
        return applyResult(false, "invalid_state", "任务状态不允许该流转", Json::object());
    }
    // worker 归属以状态机内记录为准：心跳、完成与失败必须由持有者发起。
    //
    // 租约回收由维护循环发起，不校验归属。
    if (!bRecovery &&
        (strTo == "RUNNING" || strTo == "SUCCEEDED" || strTo == "FAILED") &&
        stringOrEmpty(jsNext, "worker_id") != stringOrEmpty(js, "worker_id")) {
        return applyResult(false, "invalid_state", "任务由其他 Worker 持有", Json::object());
    }
    // cv45：成功转换是 native producer。marker 激活后只接受精确 cv45；失败/心跳/回收
    // 不是生产者，保持历史 cv 与语义。enabled=false 时下游不要求事实/不写 outbox。
    if (strTo == "SUCCEEDED") {
        lineage::AtomicOutboxGateState lineageGate;
        std::string strLineageGateError;
        if (!lineage::readAtomicOutboxGate(*m_meta, lineageGate, strLineageGateError)) {
            return applyStorageFailureResult(strLineageGateError);
        }
        const bool bCv45 = commandVersionOf(jsCmd) >= cmd::kAtomicOutboxCommandVersion;
        if (lineageGate.m_bMarker && !bCv45) {
            return applyResult(false, lineage::kAtomicOutboxRequiredCode,
                               "原子 outbox 已激活，成功转换必须使用精确 cv45",
                               Json::object());
        }
        if (!lineageGate.m_bMarker && bCv45) {
            return applyResult(false, lineage::kAtomicOutboxRequiredCode,
                               "原子 outbox 尚未激活，拒绝 cv45 成功转换",
                               Json::object());
        }
    }
    // 完成回报：结果包必须存在、属本项目、已发布且未删除（api.md）。
    //
    // 归属校验必须在同一状态机事务内完成：只信 Leader 预读会让并发发布与跨项目请求把别的
    // 项目的包记成这次任务的结果。
    if (strTo == "SUCCEEDED") {
        const std::string strResultPackage = stringOrEmpty(jsNext, "result_package_id");
        const uint64_t u64ResultVersion = jsNext.value("result_version", uint64_t{0});
        const auto optPkg = readPackageMetaStrict(*m_meta, strResultPackage);
        if (!optPkg.has_value() ||
            packageFromJson(*optPkg).m_strProjectId != strProjectId) {
            return applyResult(false, "invalid_state", "结果版本不存在、未发布或已删除",
                               Json::object());
        }
        const auto optVer = m_meta->getPackageVersion(strResultPackage, u64ResultVersion);
        if (!optVer.has_value() || versionFromJson(*optVer).m_strState != "PUBLISHED") {
            return applyResult(false, "invalid_state", "结果版本不存在、未发布或已删除",
                               Json::object());
        }
    }
    jsNext["project_id"] = stringOrEmpty(js, "project_id");
    jsNext["task_id"] = strTaskId;
    // 字段级合并：以状态机当前记录为底，只覆盖该流转真正负责的字段。
    //
    // 整份写入 Leader 用旧快照拼好的 JSON 会有两个后果：
    // - 取消已提交 cancel_requested=true 后，一条基于更早快照的心跳会把它写回 false，任务
    //   被记成 FAILED 而不是 CANCELED。
    // - 取消也会把刚续过的 lease_expires_ms 写回旧值，维护线程提前回收仍在运行的任务。
    Json jsMerged = js;
    // cancel_requested 只能单调置真（cur || next），任何流转都不得把它清回 false。
    const bool bCancelRequested = js.value("cancel_requested", false) ||
                                  jsNext.value("cancel_requested", false);
    jsMerged["cancel_requested"] = bCancelRequested;
    const bool bTerminal = strTo == "SUCCEEDED" || strTo == "FAILED" || strTo == "CANCELED";
    if (strTo == "RUNNING") {
        // 心跳与取消：只更新进度与租约相关字段，不整份覆盖。
        //
        // 租约与进度取较大值（单调）：基于更早快照的取消不会把刚续过的 lease_expires_ms
        // 写回旧值，心跳的续期照常生效。
        jsMerged["progress"] = std::max(js.value("progress", 0), jsNext.value("progress", 0));
        jsMerged["lease_expires_ms"] =
            std::max(js.value("lease_expires_ms", int64_t{0}),
                     jsNext.value("lease_expires_ms", int64_t{0}));
        jsMerged["server_now_ms"] = std::max(js.value("server_now_ms", int64_t{0}),
                                             jsNext.value("server_now_ms", int64_t{0}));
    } else if (bRecovery && strTo == "QUEUED") {
        // 租约回收重排：清空持有者与租约，等待下一个 Worker 领取。
        jsMerged["state"] = "QUEUED";
        jsMerged["worker_id"] = "";
        jsMerged["progress"] = 0;
        jsMerged["lease_expires_ms"] = int64_t{0};
        jsMerged["started_at"] = nullptr;
    } else if (bTerminal) {
        // 终态：只更新状态、结果、错误与完成时间（以及终态进度），其余字段保持当前值。
        jsMerged["state"] = strTo;
        jsMerged["lease_expires_ms"] = jsNext.value("lease_expires_ms", int64_t{0});
        for (const char *pszField :
             {"error", "completed_at", "result_package_id", "result_version",
              "converter_version", "progress"}) {
            if (jsNext.contains(pszField)) {
                jsMerged[pszField] = jsNext[pszField];
            }
        }
    }
    // ---- 按当前记录的取消标记裁决失败终态（§9） ----
    // 标记启用后，终态不再由命令携带的 state（Leader 快照的结论）决定。
    //
    // - 凡要写成失败或回收重排的流转，只要当前记录已请求取消，就实际推进 CANCELED。
    // - 顺序：本裁决放在 worker 归属、租约 CAS、时间检查与结果包复核全部之后，只改已验证
    //   过的记录，不会成为绕过鉴权的通道（错误 worker 的 fail 命令在归属校验处就被拒）。
    // - 只在 FAILED 与回收重排两个目标上生效：完成成功与既有终态不受影响，本项不把已发布
    //   的成功结果改成取消；终态记录也不再被任何流转覆盖（见上方 bAllowed）。
    const bool bCancelResolution =
        m_meta->conversionCancelResolutionEnabled() && bCancelRequested &&
        (strTo == "FAILED" || (bRecovery && strTo == "QUEUED"));
    if (bCancelResolution) {
        jsMerged["state"] = "CANCELED";
        // 取消终态不带失败原因：客户端据此区分失败与被停止。
        jsMerged["error"] = nullptr;
        // 终态不再持有租约。回收判定只看 RUNNING，置 0 与 Leader 快照已见取消的路径同形。
        jsMerged["lease_expires_ms"] = int64_t{0};
        if (strTo == "QUEUED") {
            // 回收重排分支已清空持有者、进度与开始时间；取消终态保留当前记录的值。
            //
            // 否则同一语义（已请求取消的租约回收）会出现两种记录形状。
            for (const char *pszField : {"worker_id", "progress", "started_at"}) {
                if (js.contains(pszField)) {
                    jsMerged[pszField] = js[pszField];
                } else {
                    jsMerged.erase(pszField);
                }
            }
        }
        // 完成时间：命令快照自带时沿用，否则用命令携带的 now_ms 推导。
        //
        // apply 不读时钟，同一命令在所有节点得到同一文本。旧格式回收命令两者皆无时保持原值。
        if (!jsMerged.contains("completed_at") || jsMerged["completed_at"].is_null()) {
            const int64_t i64CompletedAtMs = jsCmd.value("now_ms", int64_t{-1});
            if (i64CompletedAtMs >= 0) {
                jsMerged["completed_at"] =
                    formatRfc3339(TimePoint(std::chrono::milliseconds(i64CompletedAtMs)));
            }
        }
    }
    if (jsNext.contains("quality_result") && strTo == "SUCCEEDED") jsMerged["quality_result"] = jsNext["quality_result"];
    // 超限结论的窄补偿：把已核验的精确错误码补进**真正落盘**的任务记录。
    //
    // - 终态合并白名单（上方 bTerminal 分支）只复制 error/completed_at/result_* 等字段，
    //   不含 error_code：不补这一步，下游读 jsMerged["error_code"] 永远拿不到值，
    //   appendTaskState 也就永远不判 NEEDS_CONFIRMATION。
    // - 判定全部来自已核验的输入：命令显式标记（JSON 布尔 true）、合并后终态确为 FAILED、
    //   且任务 JSON（jsNext）的 error_code 精确等于 quality_issues_exceed_review_limit。
    // - 只复制这一个字段（值就是同一个精确码）：不改 state/取消裁决/归属/租约/结果包校验/
    //   响应形状，也不据此泛化 error_code 白名单，其它错误码仍不复制。
    // - 取消裁决命中时 jsMerged 已是 CANCELED，条件自然不成立，取消优先级不变。
    // - 字段缺省或非 true（旧日志、旧构建写出的命令）完全跳过，旧命令重放逐字节不变。
    // - 位置必须在任务序列化进同一写批之前，同批任务正文才带得上精确码。
    //
    // 标记用 find 与 Json(true) 比较：不经过会抛异常的类型转换，非布尔值一律视为未设；
    // apply 是确定性状态机，畸形标记只能当旧命令处理，不能抛异常致停。
    {
        const auto iterMarker = jsCmd.find("quality_issue_set_exceeded_review_limit");
        const bool bMarkerSet = iterMarker != jsCmd.end() && *iterMarker == Json(true);
        if (bMarkerSet && stringOrEmpty(jsMerged, "state") == "FAILED" &&
            stringOrEmpty(jsNext, "error_code") == "quality_issues_exceed_review_limit") {
            jsMerged["error_code"] = std::string("quality_issues_exceed_review_limit");
        }
    }
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), keyConversion(strTaskId), dumpJson(jsMerged)));
    // cv26 成功转换：命令携带至多两条已物化事实（conversion/QC），apply 只读 MetaState
    // 复核任务/项目/固定来源/结果/Manifest 与事实类型，然后把 outbox 条目并入同一写批。
    // 旧 cv（<26）命令完全没有该字段，逐字节保持历史流转。
    if (strTo == "SUCCEEDED" && bStateConsistent) {
        std::vector<Json> vLineageFacts;
        if (const auto iterFacts = jsCmd.find("lineage_facts");
            iterFacts != jsCmd.end() && !iterFacts->is_null()) {
            if (!iterFacts->is_array()) {
                return applyResult(false, "invalid_request", "lineage_facts 必须是数组",
                                   Json::object());
            }
            if (iterFacts->size() > 2) {
                return applyResult(false, "invalid_request",
                                   "lineage_facts 不得超过 2 条", Json::object());
            }
            for (const Json &jsFact : *iterFacts) {
                vLineageFacts.push_back(jsFact);
            }
        }
        std::string strLineageError;
        bool bLineageRetryable = false;
        bool bLineageStorageFailure = false;
        if (!applyLineageConversionOutbox(strProjectId, jsMerged,
                                          stringOrEmpty(jsNext, "result_package_id"),
                                          jsNext.value("result_version", uint64_t{0}),
                                          vLineageFacts, vWrites, bLineageRetryable,
                                          bLineageStorageFailure, strLineageError)) {
            if (bLineageStorageFailure) {
                // 本地读取失败不是业务拒绝：与其它 apply 写失败同形，不推进 lastApplied。
                return applyStorageFailureResult(strLineageError);
            }
            return applyResult(false,
                               bLineageRetryable ? "lineage_projection_required"
                                                 : "invalid_state",
                               strLineageError, Json::object());
        }
    }
    // 新语义只在命令显式声明时生效（不靠 cv 判定，cv=10 只说明版本能力）：旧日志重放
    // 必须得到与当初相同的流转，不能因为新节点上线就悄悄清掉历史失败事实。字段缺失即
    // 旧命令，保持原行为。
    const bool bClearStaleFailure =
        jsCmd.value("clear_stale_failure", false) == true;
    // 任务记录已带上精确错误码（标记命中时），流转投影由 appendTaskState 的既有分支据此
    // 得到 NEEDS_CONFIRMATION 与不可重试标记；这里不再传额外参数。
    //
    // appendTaskState 只有四参（include/engine/workflow.h:162-164），它读 jsTask（= jsMerged）
    // 里的精确 error_code 自行投影，声明与定义都没有第五个参数。
    const bool bLateResult =
        workflow::appendTaskState(*m_meta, jsMerged, vWrites, bClearStaleFailure);
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("任务流转落盘失败");
    }
    // 迟到结果标记只出现在 apply 外层 envelope：由 Leader 完成回报路径计一次指标，
    // 重放不计数。写进 `response` 会随任务正文回给发起方，并让同一任务在不同路径上
    // 得到不同形状。
    return applyResult(true, "ok", "", jsMerged, std::nullopt,
                       std::nullopt /* 复检标记不适用 */,
                       bLateResult ? std::optional<bool>(true) : std::nullopt);
}
}  // namespace engine
}  // namespace sp
