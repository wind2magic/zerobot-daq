/**
 * @file engine_training.cpp
 * @brief 训练交付清单的 apply 实现：历史回填、创建、修改、冻结、停用与清除。
 *
 * 约束：
 *   - 一次 apply 只产生一个 WriteBatch；资格判定失败时整次冻结取消，草稿保留。
 *   - 清单不可变：只有 DRAFT 可修改；FROZEN 的记录只能停用或按保留期清除。
 *   - 键布局：`training/snapshot/<project>/<id>`、`training/snapshot-evidence/...`、
 *     `training/snapshot-id/...`、`training/pin/<package>/<version>`、
 *     `training/split/...`、`training/source-split/...`。
 *   - `training/split` 与 `training/source-split` 永不删除：跨清单的分组归属必须稳定，
 *     否则同源数据可能落进不同集合。
 *   - 命令版本 `>= kQualityWorkflowSafetyCommandVersion`（cv=9）走身份记录与保留期判定；
 *     更旧的日志保留原执行路径，重放等价。
 */
#include "engine/distributed_engine.h"
#include <algorithm>
#include <array>
#include <map>
#include <set>
#include "common/annotation.h"
#include "common/crypto.h"
#include "common/log.h"
#include "common/metrics.h"
#include "engine/annotationrec.h"
#include "engine/lineage.h"
#include "engine/lineage_adapters.h"
#include "engine/lineage_store.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/workflow.h"

namespace sp::engine {
namespace {
std::string snapshotKey(const std::string &strProject, const std::string &strId) {
    return "training/snapshot/" + encodeSegment(strProject) + encodeSegment(strId);
}
std::string pinKey(const std::string &strPackage, uint64_t u64Version) {
    return "training/pin/" + encodeSegment(strPackage) + encodeSegment(std::to_string(u64Version));
}
// 生成证据正文的键。
//
// - 正文单独成键，不塞进清单主记录；purge 时与主记录、身份记录同批删除。
std::string evidenceKey(const std::string &strProject, const std::string &strId) {
    return "training/snapshot-evidence/" + encodeSegment(strProject) + encodeSegment(strId);
}

}
// 按 operation 分派训练交付清单的写操作。
//
// - 每次调用只提交一个 WriteBatch，末尾统一写幂等记录；批失败返回存储失败码。
// - 资格判定与证据复检都在这里做，请求侧的预检不作为唯一防线。
std::string DistributedEngine::applyTrainingWorkflow(const Json &jsCmd) {
    const std::string strProject = jsCmd.value("project_id", "");
    const std::string strUser = jsCmd.value("actor_id", "");
    const std::string strOperation = jsCmd.value("operation", "");
    const Json jsInput = jsCmd.value("input", Json::object());
    const std::string strCreated = jsCmd.value("created_at", "");
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    std::vector<MetaState::RawWrite> vWrites;
    Json jsResponse;
    auto fnFail = [](const std::string &strCode, const std::string &strMessage, const Json &jsDetails = Json::object()) { return applyResult(false, strCode, strMessage, jsDetails); };
    // 训练冻结因准入事实失败：与其它业务失败分开累计（§12.2 冻结失败）。
    auto fnFreezeFail = [&](const std::string &strMessage, const Json &jsDetails = Json::object()) {
        Metrics::instance().increment("sp_quality_freeze_failed_total");
        return fnFail("training_ineligible", strMessage, jsDetails);
    };
    if (strOperation == "backfill") {
        int nAdded = 0;
        bool bMore = false;
        for (const std::string &strRaw : m_meta->scanGeneric(MetaState::cfMeta(), keyAnnotationEpisodePrefix(strProject))) {
            const auto optEpisode = decodeAnnotationEpisode(strRaw);
            if (!optEpisode.has_value() || optEpisode->m_u64PublishedVersion == 0) continue;
            const std::string strFlowKey = workflow::key(strProject, optEpisode->m_strPackageId, optEpisode->m_u64EpisodeIndex);
            if (!workflow::read(*m_meta, strFlowKey).empty()) continue;
            if (nAdded >= 100) { bMore = true; break; }
            const std::string strPath = annotationJsonlPath(jsCmd.value("annotation_prefix", "annotations/lerobot_events"), optEpisode->m_u64EpisodeIndex);
            const std::string strLegacyPath = annotationJsonlPath(jsCmd.value("legacy_annotation_prefix", "annotations/events"), optEpisode->m_u64EpisodeIndex);
            const std::string strDigest = currentPublishedAnnotationDigest(strProject, optEpisode->m_strPackageId, optEpisode->m_u64EpisodeIndex, strPath, strLegacyPath);
            if (strDigest.empty()) continue;
            Json jsSynthetic = {{"cv", 7}, {"project_id", strProject}, {"package_id", optEpisode->m_strPackageId},
                {"episode_index", optEpisode->m_u64EpisodeIndex}, {"submission_id", sha256Hex(strFlowKey + strDigest).substr(0,32)},
                {"annotator_id", optEpisode->m_strAnnotatorId}, {"blob_sha256", strDigest}, {"created_at", strCreated},
                {"annotation_path", strPath}, {"legacy_annotation_path", strLegacyPath},
                {"submitted_episode", parseJsonStrict(optEpisode->m_strEpisodeJson.empty() ? "{}" : optEpisode->m_strEpisodeJson, "legacy episode")}};
            Json jsPublished;
            workflow::appendSubmission(*m_meta, jsSynthetic, optEpisode->m_u64PublishedVersion, vWrites, jsPublished);
            // 历史 REJECT_DATA 也用于标注内容错误，按隔离重解会误判，统一转人工确认。
            if (optEpisode->m_u64ReviewSeq > 0) {
                const Json jsReview = workflow::read(*m_meta, keyAnnotationReview(strProject, optEpisode->m_strPackageId, optEpisode->m_u64EpisodeIndex, optEpisode->m_u64ReviewSeq));
                const Json jsBody = jsReview;
                if (jsBody.value("decision", "") == "REJECT_DATA") {
                    Json jsFlow = jsPublished["workflow"];
                    jsFlow["state"] = "NEEDS_CONFIRMATION";
                    jsFlow["migration_hold"] = true;
                    jsFlow["migration_note"] = "历史不通过可能表示标注需修改，请人工确认";
                    workflow::put(vWrites, strFlowKey, jsFlow);
                    workflow::put(vWrites, "quality/round/" + encodeSegment(strProject) + encodeSegment(optEpisode->m_strPackageId) + encodeSegment(std::to_string(optEpisode->m_u64EpisodeIndex)) + encodeSegment("1"), jsFlow);
                }
            }
            ++nAdded;
        }
        jsResponse = {{"added", nAdded}, {"has_more", bMore}};
    } else if (strOperation == "snapshot-purge") {
        // 彻底清除已停用且过保留期的清单。
        //
        // - 由管理员显式触发，维护循环不会自动清除。
        // - 停用时间缺失时按未到期处理，不允许把 0 当作早已到期。
        // - split/source-split 键不删除：跨清单的分组归属是防评估泄漏的不变量。
        const std::string strPurgeId = jsInput.value("snapshot_id", "");
        Json jsSnapshot = workflow::read(*m_meta, snapshotKey(strProject, strPurgeId));
        if (jsSnapshot.empty()) return fnFail("not_found", "交付清单不存在");
        const bool bSafetySemantics = commandVersionOf(jsCmd) >= cmd::kQualityWorkflowSafetyCommandVersion;
        if (bSafetySemantics) {
            // 保留期裁决先要求停用时间存在且 now >= withdrawn。
            //
            // - 比较的是经过范围检查的毫秒数，不做有符号减法。
            // - 时间缺失直接拒绝 purge，不能把 0 当作早已到期。
            const int64_t i64RetentionDays = workflow::config(*m_meta).value("purge_retention_days", int64_t{30});
            const auto retention = workflow::checkPurgeRetention(jsSnapshot, i64Now, i64RetentionDays);
            if (!retention.m_bAllowed) return fnFail("invalid_state", retention.m_strError);
        } else {
            if (jsSnapshot.value("state", "") != "FROZEN" || jsSnapshot.value("delivery_status", "") != "WITHDRAWN")
                return fnFail("invalid_state", "只有已停用的冻结清单才能彻底清除");
            const int64_t i64Withdrawn = jsSnapshot.value("withdrawn_at_ms", int64_t{0});
            const int64_t i64RetentionDays = workflow::config(*m_meta).value("purge_retention_days", int64_t{30});
            if (i64Withdrawn <= 0 || i64Now - i64Withdrawn < i64RetentionDays * 86400LL * 1000LL)
                return fnFail("invalid_state", "停用未满保留期（withdrawn_at_ms 缺失按未到期处理）");
        }
        if (bSafetySemantics) {
            // 身份记录与主记录、证据、pin、幂等结果写在同一个 WriteBatch。
            //
            // - 身份记录不参与普通幂等结果回收，TTL 过期后同键重发仍能看到已清除状态。
            const std::string strIdentityKey = workflow::snapshotIdentityKey(strProject, strPurgeId);
            Json jsIdentity = workflow::read(*m_meta, strIdentityKey);
            if (jsIdentity.empty()) {
                // 旧清单首次以当前命令版本 purge：补写 PURGED 身份，未知创建指纹置 null。
                jsIdentity = {{"schema_version", 1}, {"project_id", strProject}, {"snapshot_id", strPurgeId},
                    {"create_key_sha256", nullptr}, {"create_fingerprint", nullptr},
                    {"created_by", jsSnapshot.value("created_by", Json())},
                    {"created_at", jsSnapshot.value("created_at", Json())},
                    {"lifecycle", "PURGED"}, {"purged_at_ms", i64Now}, {"purged_by", strUser}};
            } else {
                jsIdentity["lifecycle"] = "PURGED";
                jsIdentity["purged_at_ms"] = i64Now;
                jsIdentity["purged_by"] = strUser;
            }
            workflow::put(vWrites, strIdentityKey, jsIdentity);
        }
        vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(), snapshotKey(strProject, strPurgeId)));
        vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(), evidenceKey(strProject, strPurgeId)));
        size_t nReleased = 0;
        for (const Json &jsRef : jsSnapshot.value("references", Json::array())) {
            const std::string strPin = pinKey(jsRef.value("package_id", ""), jsRef.value("version", uint64_t{0}));
            const Json jsPin = workflow::read(*m_meta, strPin);
            if (!jsPin.contains("referenced_by")) continue;  // 旧布尔形态：引用者未知，保守永不释放
            Json jsNextRefs = Json::array();
            for (const Json &jsEntry : jsPin["referenced_by"]) if (jsEntry != Json(strPurgeId)) jsNextRefs.push_back(jsEntry);
            if (jsNextRefs.empty()) {
                vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(), strPin));
                ++nReleased;
            } else if (jsNextRefs != jsPin["referenced_by"]) {
                workflow::put(vWrites, strPin, {{"referenced_by", jsNextRefs}});
            }
        }
        jsResponse = {{"purged", true}, {"snapshot_id", strPurgeId}, {"released_pins", nReleased}};
    } else if (strOperation.rfind("snapshot-", 0) == 0) {
        const std::string strId = strOperation == "snapshot-create" ? sha256Hex(jsCmd.value("idempotency_key", "")).substr(0,32) : jsInput.value("snapshot_id", "");
        const std::string strKey = snapshotKey(strProject, strId);
        Json jsSnapshot = workflow::read(*m_meta, strKey);
        if (strOperation == "snapshot-create") {
            // 清单身份保护独立于幂等 TTL：缓存回收后同键重发不得覆盖已有清单。
            if (commandVersionOf(jsCmd) >= cmd::kQualityWorkflowSafetyCommandVersion) {
                const std::string strIdentityKey = workflow::snapshotIdentityKey(strProject, strId);
                const Json jsIdentity = workflow::read(*m_meta, strIdentityKey);
                const bool bMainExists = !jsSnapshot.empty();
                const std::string strLifecycle = jsIdentity.value("lifecycle", "");
                if (bMainExists || !jsIdentity.empty()) {
                    // 身份与主记录矛盾优先裁决，保留现场，禁止用创建覆盖修复。
                    if ((!bMainExists && strLifecycle == "RESERVED") || (bMainExists && strLifecycle == "PURGED"))
                        return fnFail("snapshot_identity_inconsistent", "清单身份与主记录不一致，已保留现场，禁止用创建覆盖修复", Json::object());
                    if (!strLifecycle.empty() && strLifecycle != "RESERVED" && strLifecycle != "PURGED")
                        return fnFail("snapshot_identity_inconsistent", "清单身份记录损坏（未知生命周期）", Json::object());
                    if (jsIdentity.contains("create_fingerprint") && jsIdentity["create_fingerprint"].is_string() &&
                        !jsIdentity["create_fingerprint"].get<std::string>().empty() &&
                        jsIdentity["create_fingerprint"].get<std::string>() != jsCmd.value("idempotency_fingerprint", ""))
                        return fnFail("idempotency_conflict", "同一创建编号的内容不同", Json::object());
                    if (bMainExists)
                        return fnFail("snapshot_exists", "清单已存在，请查询当前状态", {{"snapshot_id", strId}});
                    if (strLifecycle == "PURGED")
                        return fnFail("snapshot_purged", "该创建编号对应的清单已彻底清除，创建新清单必须使用新键", {{"snapshot_id", strId}});
                }
                // 两者都不存在时按正常创建处理：身份记录、DRAFT 主记录与幂等结果同批写入。
                workflow::put(vWrites, strIdentityKey,
                    {{"schema_version", 1}, {"project_id", strProject}, {"snapshot_id", strId},
                     {"create_key_sha256", sha256Hex(jsCmd.value("idempotency_key", ""))},
                     {"create_fingerprint", jsCmd.value("idempotency_fingerprint", "")},
                     {"created_by", strUser}, {"created_at", strCreated}, {"lifecycle", "RESERVED"}});
            }
            jsSnapshot = {{"schema_version", 1}, {"snapshot_id", strId}, {"project_id", strProject}, {"state", "DRAFT"},
                {"revision", 1}, {"created_by", strUser}, {"created_at", strCreated}, {"name", jsInput.value("name", "训练交付清单")},
                {"members", jsInput.value("members", Json::array())}, {"selection", jsInput.value("selection", Json::object())},
                {"admission_policy", "successful_pure_teleop_v1"}, {"replay_required", false}};
        } else {
            if (jsSnapshot.empty()) return fnFail("not_found", "交付清单不存在");
            if (!jsInput.contains("expected_revision") || jsInput["expected_revision"] != jsSnapshot["revision"]) return fnFail("snapshot_conflict", "清单已改变，请刷新后重试");
            if (strOperation == "snapshot-withdraw") {
                if (jsSnapshot.value("state", "") != "FROZEN" || jsInput.value("reason", "").empty()) return fnFail("invalid_request", "仅已冻结清单可停用，且必须填写原因");
                if (commandVersionOf(jsCmd) >= cmd::kQualityWorkflowSafetyCommandVersion) {
                    // 停用时间只写一次，保留期从它起算。
                    //
                    // - 首次停用写本次命令时间。
                    // - 已 WITHDRAWN 且原时间有效时沿用原值，重复停用不重置保留期。
                    // - 原时间缺失或非法时按本次命令时间补录，并标记重新起算。
                    const auto withdrawTime = workflow::resolveWithdrawTime(jsSnapshot, i64Now);
                    if (!withdrawTime.m_bOk) return fnFail("invalid_state", withdrawTime.m_strError);
                    jsSnapshot["delivery_status"] = "WITHDRAWN";
                    jsSnapshot["withdrawn_at_ms"] = withdrawTime.m_i64WithdrawnAtMs;
                    Json jsWithdrawal = {{"reason", jsInput["reason"]}, {"created_by", strUser},
                        {"created_at", strCreated}, {"retention_restarted", withdrawTime.m_bRestartedRetention}};
                    if (withdrawTime.m_bRestartedRetention)
                        jsWithdrawal["retention_note"] = "停用时间缺失或非法，按本次命令时间重新起算保留期";
                    jsSnapshot["withdrawal"] = jsWithdrawal;
                    if (!jsSnapshot.contains("withdrawals")) jsSnapshot["withdrawals"] = Json::array();
                    jsSnapshot["withdrawals"].push_back(jsWithdrawal);
                } else {
                    // 旧日志保留原执行路径（首次/重复撤回都写当前命令时间），保证重放等价。
                    jsSnapshot["delivery_status"] = "WITHDRAWN";
                    jsSnapshot["withdrawn_at_ms"] = i64Now;  // purge 保留期的确定性起点
                    jsSnapshot["withdrawal"] = {{"reason", jsInput["reason"]}, {"created_by", strUser}, {"created_at", strCreated}};
                    if (!jsSnapshot.contains("withdrawals")) jsSnapshot["withdrawals"] = Json::array();
                    jsSnapshot["withdrawals"].push_back(jsSnapshot["withdrawal"]);
                }
            } else {
                if (jsSnapshot.value("state", "") != "DRAFT") return fnFail("invalid_state", "冻结清单不可修改，请复制为新草稿");
                if (strOperation == "snapshot-update") {
                    if (jsInput.contains("members")) jsSnapshot["members"] = jsInput["members"];
                    if (jsInput.contains("name")) jsSnapshot["name"] = jsInput["name"];
                    if (jsInput.contains("selection")) jsSnapshot["selection"] = jsInput["selection"];
                } else if (strOperation == "snapshot-freeze") {
                    const Json jsMembers = jsSnapshot.value("members", Json::array());
                    if (!jsMembers.is_array() || jsMembers.empty() || jsMembers.size() > 1000) return fnFail("invalid_request", "正式清单须包含1至1000集数据");
                    Json jsBlockers = Json::array();
                    for (const Json &jsMember : jsMembers) {
                        const std::string strPackage = jsMember.value("package_id", "");
                        const uint64_t u64Episode = jsMember.value("episode_index", uint64_t{0});
                        const Json jsFlow = workflow::read(*m_meta, workflow::key(strProject, strPackage, u64Episode));
                        Json jsReasons = workflow::admission(jsFlow)["reasons"];
                        const auto optEpisode = loadAnnotationEpisode(strProject, strPackage, u64Episode);
                        if (!optEpisode.has_value() || optEpisode->m_u64PublishedVersion != jsFlow.value("annotation_version", uint64_t{0})) jsReasons.push_back("标注版本已变化或不存在");
                        if (!jsReasons.empty()) jsBlockers.push_back({{"package_id", strPackage}, {"episode_index", u64Episode}, {"reasons", jsReasons}});
                    }
                    if (!jsBlockers.empty()) return fnFreezeFail("选中数据的训练条件已变化，整次冻结取消，草稿已保留", {{"blockers", jsBlockers}});
                    Json jsEpisodes = Json::array();
                    Json jsFiles = Json::object();
                    Json jsInstructions = Json::array();
                    Json jsFrozenFlows = Json::array();
                    Json jsReferences = Json::array();
                    std::set<std::string> setMembers;
                    std::map<std::string, std::string> mapParent;
                    std::map<std::string, std::string> mapSourceBatch;
                    std::map<std::string, int> mapBatchCounts;
                    std::map<std::string, std::string> mapEpisodeBatch;
                    auto fnRoot = [&](std::string strBatch) {
                        while (mapParent.at(strBatch) != strBatch) strBatch = mapParent.at(strBatch);
                        return strBatch;
                    };
                    auto fnVersion = [&](const std::string &strPackage, uint64_t u64Version) -> Json {
                        const auto optPackage = readPackageMetaStrict(*m_meta, strPackage);
                        const auto optVersion = m_meta->getPackageVersion(strPackage, u64Version);
                        if (!optPackage.has_value() || packageFromJson(*optPackage).m_strProjectId != strProject || !optVersion.has_value()) return Json::object();
                        VersionStore version = versionFromJson(*optVersion);
                        if (version.m_strState != "PUBLISHED" || !version.m_optManifest.has_value()) return Json::object();
                        Json jsVersion = versionToJson(version, packageFromJson(*optPackage).m_u64LatestVersion);
                        for (Json &jsEntry : jsVersion["manifest"]["entries"]) {
                            const auto optObject = m_meta->getObject(jsEntry.value("blob_id", ""));
                            if (!optObject.has_value() || optObject->m_eState != ObjectState::kCommitted || optObject->m_strTenant != strProject) return Json::object();
                        jsEntry["size"] = optObject->m_u64Size; jsEntry["sha256"] = optObject->m_strSha256;
                        jsEntry["chunks"] = Json::array();
                        for (const ChunkRef &ref : optObject->m_vChunks) jsEntry["chunks"].push_back({{"index", ref.m_u32Index}, {"chunk_id", ref.m_strChunkId}, {"length", ref.m_u64Length}});
                    }
                    const std::string strFile = "manifests/" + strPackage + "-v" + std::to_string(u64Version) + ".json";
                    jsFiles[strFile] = dumpJson(jsVersion) + "\n";
                    jsReferences.push_back({{"package_id", strPackage}, {"version", u64Version}});
                    // pin 存引用集合，purge 把引用删空才释放。
                    //
                    // - 旧布尔形态不动：引用者未知，保守永不释放，versionPinned 语义不变。
                    {
                        const std::string strPin = pinKey(strPackage, u64Version);
                        const Json jsPin = workflow::read(*m_meta, strPin);
                        if (jsPin.empty()) {
                            workflow::put(vWrites, strPin, {{"referenced_by", Json::array({strId})}});
                        } else if (jsPin.contains("referenced_by")) {
                            Json jsRefs = jsPin["referenced_by"];
                            if (std::find(jsRefs.begin(), jsRefs.end(), Json(strId)) == jsRefs.end()) jsRefs.push_back(strId);
                            if (jsRefs != jsPin["referenced_by"]) workflow::put(vWrites, strPin, {{"referenced_by", jsRefs}});
                        }
                    }
                    return jsVersion;
                    };
                    const Json jsBlobs = jsCmd.value("evidence_blobs", Json::object());
                    // apply 侧按同一配置复检证据总量：请求侧预检不能作为唯一防线。
                    {
                        Json jsFreezeConfig;
                        std::string strConfigError;
                        if (!workflow::loadConfig(*m_meta, jsFreezeConfig, strConfigError))
                            return fnFail("config_unavailable", strConfigError);
                        const uint64_t u64MaxTotal = jsFreezeConfig.value("evidence_max_total_bytes", uint64_t{16} << 20);
                        uint64_t u64EvidenceBytes = 0;
                        for (auto iterBlob = jsBlobs.begin(); iterBlob != jsBlobs.end(); ++iterBlob) {
                            const std::string &strBlob = iterBlob.value().get<std::string>();
                            // 先比较剩余额度再累加，避免加法溢出。
                            if (strBlob.size() > u64MaxTotal - u64EvidenceBytes)
                                return fnFail("request_too_large", "交付证据超过配置上限，整次冻结取消，草稿已保留");
                            u64EvidenceBytes += strBlob.size();
                        }
                    }
                    for (const Json &jsMember : jsMembers) {
                        if (!jsMember.is_object() || !jsMember.contains("package_id") || !jsMember.contains("episode_index")) return fnFail("invalid_request", "清单成员格式不正确");
                        const std::string strPackage = jsMember.value("package_id", "");
                        const uint64_t u64Episode = jsMember.value("episode_index", uint64_t{0});
                        const std::string strEpisodeId = strPackage + "/" + std::to_string(u64Episode);
                        if (!setMembers.insert(strEpisodeId).second) return fnFail("invalid_request", "清单不能包含重复成员");
                        const Json jsFlow = workflow::read(*m_meta, workflow::key(strProject, strPackage, u64Episode));
                        const Json jsAdmission = workflow::admission(jsFlow);
                        if (!jsAdmission.value("eligible", false)) return fnFreezeFail(strEpisodeId + "：" + dumpJson(jsAdmission["reasons"]));
                        const auto optEpisode = loadAnnotationEpisode(strProject, strPackage, u64Episode);
                        const auto optWorkspace = loadAnnotationWorkspace(strProject, strPackage);
                        if (!optEpisode.has_value() || !optWorkspace.has_value() || optEpisode->m_u64PublishedVersion != jsFlow.value("annotation_version", uint64_t{0})) return fnFail("qc_stale", strEpisodeId + "：标注版本已变化");
                        const Json jsAnnotationEpisode = jsFlow.value("submitted_episode", Json::object());
                        if (jsAnnotationEpisode.value("outcome", Json()) != "success") return fnFreezeFail(strEpisodeId + "：标注未确认任务成功");
                        const Json jsVersion = fnVersion(strPackage, jsFlow.value("annotation_version", uint64_t{0}));
                        const Json jsBase = fnVersion(strPackage, optWorkspace->m_u64SourceVersion);
                        if (jsVersion.empty() || jsBase.empty()) return fnFail("source_unavailable", "来源版本不可读取");
                        const Json jsRawRef = jsBase.value("source", Json::object());
                        const Json jsRaw = fnVersion(jsRawRef.value("package_id", ""), jsRawRef.value("version", uint64_t{0}));
                        const Json jsQcRef = jsFlow["qc_ref"];
                        const Json jsQc = fnVersion(jsQcRef.value("package_id", ""), jsQcRef.value("version", uint64_t{0}));
                        if (jsRaw.empty() || jsQc.empty()) return fnFail("source_unavailable", "原始或质检来源不完整");
                        Json jsConversion;
                        for (const Json &jsEntry : jsVersion["manifest"]["entries"]) if (jsEntry.value("path", "") == "conversion/report.json") {
                            const std::string strBlob = jsEntry.value("blob_id", "");
                            if (!jsBlobs.contains(strBlob) || sha256Hex(jsBlobs[strBlob].get<std::string>()) != jsEntry.value("sha256", "")) return fnFail("source_unavailable", "转换来源证据缺失或摘要不符");
                            jsConversion = parseJsonStrict(jsBlobs[strBlob].get<std::string>(), "conversion report");
                        }
                        if (jsConversion.is_null() || !jsConversion.value("provenance", Json::object()).value("lerobot_digest", Json()).is_string()) return fnFreezeFail("缺少完整的转换来源及数据摘要");
                        std::string strMappedPath;
                        const Json jsMapping = jsConversion.value("provenance", Json::object()).value("episode_map", jsConversion.value("episode_map", Json::array()));
                        // 版本边界：历史上对象形式是"后者覆盖前者"，直接改写会让旧日志的
                        // 重放结果变化。生产写请求从 kTrainingFreezeUniqueSourceCommandVersion
                        // 起才统一按唯一匹配裁决；更旧日志保留原执行路径。
                        if (commandVersionOf(jsCmd) >= cmd::kTrainingFreezeUniqueSourceCommandVersion) {
                            bool bMappingSeen = false;
                            // 数组与对象两种 episode_map 形式共用同一条唯一性规则：同一集
                            // 出现第二个来源就是有歧义，不能按遍历顺序让最后一个覆盖前面。
                            const auto fnRecordMapping = [&](const std::string &strPath) {
                                if (bMappingSeen) return false;
                                bMappingSeen = true;
                                strMappedPath = strPath;
                                return true;
                            };
                            if (jsMapping.is_array()) {
                                for (const Json &jsMap : jsMapping) {
                                    if (jsMap.is_object() && jsMap.value("episode_index", ~uint64_t{0}) == u64Episode &&
                                        !fnRecordMapping(jsMap.value("path", ""))) {
                                        return fnFreezeFail("同一集存在多个原始来源映射");
                                    }
                                }
                            } else if (jsMapping.is_object()) {
                                for (auto iter = jsMapping.begin(); iter != jsMapping.end(); ++iter) {
                                    if (iter.value() == u64Episode && !fnRecordMapping(iter.key())) {
                                        return fnFreezeFail("同一集存在多个原始来源映射");
                                    }
                                }
                            }
                        } else {
                            // 旧日志原样重放：数组形式保留历史"首个路径"判定，对象形式保留
                            // 历史"逐次覆盖"语义。
                            if (jsMapping.is_array()) for (const Json &jsMap : jsMapping) if (jsMap.is_object() && jsMap.value("episode_index", ~uint64_t{0}) == u64Episode) {
                                if (!strMappedPath.empty()) return fnFreezeFail("同一集存在多个原始来源映射");
                                strMappedPath = jsMap.value("path", "");
                            }
                            if (jsMapping.is_object()) for (auto iter = jsMapping.begin(); iter != jsMapping.end(); ++iter) if (iter.value() == u64Episode) strMappedPath = iter.key();
                        }
                        std::string strHdf5;
                        std::string strHdf5Sha;
                        for (const Json &jsEntry : jsRaw["manifest"]["entries"]) {
                            const std::string strPath = jsEntry.value("path", "");
                            if ((strPath.ends_with(".hdf5") || strPath.ends_with(".h5")) && (strMappedPath.empty() || strMappedPath == strPath)) {
                                if (!strHdf5.empty()) return fnFreezeFail("原始包含多个HDF5，转换报告缺少明确逐集来源映射");
                                strHdf5 = strPath; strHdf5Sha = jsEntry.value("sha256", "");
                            }
                        }
                        if (strHdf5.empty()) return fnFreezeFail("缺少可追溯的HDF5来源");
                        const Json jsEvidence = jsFlow["training_evidence"];
                        const std::string strBatch = jsEvidence.value("collection_batch_id", "");
                        mapParent.try_emplace(strBatch, strBatch);
                        if (mapSourceBatch.contains(strHdf5Sha)) {
                            const std::string strA = fnRoot(strBatch), strB = fnRoot(mapSourceBatch[strHdf5Sha]);
                            if (strA != strB) mapParent[std::max(strA, strB)] = std::min(strA, strB);
                        } else mapSourceBatch[strHdf5Sha] = strBatch;
                        mapEpisodeBatch[strEpisodeId] = strBatch;
                        ++mapBatchCounts[strBatch];
                        const std::string strEvidenceFile = "evidence/" + strPackage + "-" + std::to_string(u64Episode) + ".json";
                        const std::string strAnnFile = "evidence/" + strPackage + "-" + std::to_string(u64Episode) + "-annotation.jsonl";
                        const std::string strQcFile = "evidence/" + strPackage + "-" + std::to_string(u64Episode) + "-qc.json";
                        const std::string strInstructionId = sha256Hex(strEpisodeId + dumpJson(jsEvidence)).substr(0,32);
                        Json jsAnnSource;
                        for (const Json &jsEntry : jsVersion["manifest"]["entries"]) {
                            if (jsEntry.value("sha256", "") == jsFlow.value("annotation_digest", "") && jsEntry.value("role", "") == "annotation") jsAnnSource = jsEntry;
                        }
                        if (jsAnnSource.is_null() || !jsBlobs.contains(jsAnnSource.value("blob_id", ""))) return fnFail("source_unavailable", "标注证据没有完整读取，请重试");
                        const std::string strAnnBytes = jsBlobs[jsAnnSource["blob_id"]].get<std::string>();
                        if (sha256Hex(strAnnBytes) != jsFlow.value("annotation_digest", "")) return fnFail("qc_stale", "标注证据摘要不匹配");
                        jsFiles[strAnnFile] = strAnnBytes;
                        const std::string strReportBlob = jsQcRef.value("report_blob_id", "");
                        if (!jsBlobs.contains(strReportBlob)) return fnFail("source_unavailable", "质检证据没有完整读取");
                        if (sha256Hex(jsBlobs[strReportBlob].get<std::string>()) != jsQcRef.value("report_sha256", "")) return fnFail("qc_stale", "质检报告内容摘要已经变化");
                        jsFiles[strQcFile] = jsBlobs[strReportBlob];
                        Json jsControlRecords = Json::array();
                        for (const Json &jsProof : jsEvidence.value("control_evidence", Json::array())) {
                            if (!jsProof.is_object() || jsProof.value("coverage", "") != "whole_episode") return fnFreezeFail("控制证据须明确覆盖整集");
                            const Json jsProofVersion = fnVersion(jsProof.value("package_id", ""), jsProof.value("version", uint64_t{0}));
                            if (jsProofVersion.empty()) return fnFail("source_unavailable", "控制证据版本不可读");
                            Json jsProofEntry;
                            for (const Json &jsEntry : jsProofVersion["manifest"]["entries"]) if (jsEntry.value("path", "") == jsProof.value("path", "")) jsProofEntry = jsEntry;
                            if (jsProofEntry.is_null()) return fnFail("source_unavailable", "控制证据文件不存在");
                            jsControlRecords.push_back({{"package_id", jsProof["package_id"]}, {"version", jsProof["version"]}, {"path", jsProof["path"]}, {"sha256", jsProofEntry["sha256"]}, {"coverage", "whole_episode"}});
                        }
                        Json jsItemEvidence = {{"schema_version", 1}, {"episode_id", strEpisodeId}, {"collection_batch_id", strBatch},
                            {"source_group_id", strHdf5Sha}, {"instruction_id", strInstructionId},
                            {"raw", {{"package_id", jsRawRef["package_id"]}, {"version", jsRawRef["version"]}, {"hdf5_path", strHdf5}, {"hdf5_sha256", strHdf5Sha}, {"manifest_digest", jsRaw["manifest_digest"]}}},
                            {"lerobot", {{"package_id", strPackage}, {"version", jsFlow["annotation_version"]}, {"manifest_digest", jsVersion["manifest_digest"]}, {"data_digest", jsConversion["provenance"]["lerobot_digest"]}, {"episode_index", u64Episode}, {"payload_root", "packages/" + strPackage + "-v" + std::to_string(jsFlow["annotation_version"].get<uint64_t>()) + "/"}}},
                            {"annotation", {{"package_id", strPackage}, {"package_version", jsFlow["annotation_version"]}, {"file", strAnnFile}, {"digest", jsFlow["annotation_digest"]}}},
                            {"qc", {{"package_id", jsQcRef["package_id"]}, {"version", jsQcRef["version"]}, {"report_file", strQcFile}, {"annotation_digest", jsFlow["annotation_digest"]}, {"versions", jsQcRef.value("versions", Json::object())}}},
                            {"round", jsFlow["round"]}, {"conversion", jsConversion}, {"review", jsFlow["review"]}, {"control", {{"mode", "teleop_only"}, {"records", jsControlRecords}}},
                            {"training_evidence", jsEvidence}, {"replay", {{"status", jsEvidence.value("replay_status", "not_run")}}}};
                        jsFiles[strEvidenceFile] = dumpJson(jsItemEvidence) + "\n";
                        jsEpisodes.push_back({{"episode_id", strEpisodeId}, {"collection_batch_id", strBatch}, {"source_group_id", strHdf5Sha}, {"evidence_file", strEvidenceFile}, {"evidence_sha256", sha256Hex(jsFiles[strEvidenceFile].get<std::string>())}});
                        jsInstructions.push_back({{"instruction_id", strInstructionId}, {"original", jsEvidence["instruction"]}, {"english", jsEvidence["instruction_english"]}, {"source", jsEvidence["instruction_source"]}, {"verified_by", jsEvidence["verified_by"]}, {"verified_at", jsEvidence["verified_at"]}});
                        jsFrozenFlows.push_back(jsFlow);
                    }
                    // 一个采集批次与其原始来源的所有别名属于同一不可分组，组内归属必须整体一致。
                    std::map<std::string, int> mapGroupCounts;
                    for (const auto &[strBatch, nCount] : mapBatchCounts) mapGroupCounts[fnRoot(strBatch)] += nCount;
                    if (mapGroupCounts.size() < 3) return fnFail("insufficient_groups", "正式交付至少需要三个独立采集组，当前选数草稿已保留");
                    const std::array<std::string, 3> arrNames = {"train", "val", "test"};
                    const std::array<double, 3> arrRatios = {.8, .1, .1};
                    std::array<int, 3> arrCounts = {0,0,0};
                    std::map<std::string, size_t> mapAssignment;
                    std::vector<std::string> vNew;
                    for (const auto &[strGroup, nCount] : mapGroupCounts) {
                        std::set<size_t> setKnown;
                        for (const auto &[strBatch, strParent] : mapParent) {
                            (void)strParent;
                            if (fnRoot(strBatch) != strGroup) continue;
                            const Json jsOld = workflow::read(*m_meta, "training/split/" + encodeSegment(strProject) + encodeSegment(strBatch));
                            if (jsOld.contains("split")) for (size_t n = 0; n < 3; ++n) if (jsOld["split"] == arrNames[n]) setKnown.insert(n);
                        }
                        for (const auto &[strSource, strBatch] : mapSourceBatch) {
                            if (fnRoot(strBatch) != strGroup) continue;
                            const Json jsOld = workflow::read(*m_meta, "training/source-split/" + encodeSegment(strProject) + encodeSegment(strSource));
                            if (jsOld.contains("split")) for (size_t n = 0; n < 3; ++n) if (jsOld["split"] == arrNames[n]) setKnown.insert(n);
                        }
                        if (setKnown.size() > 1) return fnFail("split_conflict", "同源或同批次数据已有不同训练集合归属，请先处理来源冲突");
                        if (!setKnown.empty()) { mapAssignment[strGroup] = *setKnown.begin(); arrCounts[*setKnown.begin()] += nCount; }
                        else vNew.push_back(strGroup);
                    }
                    std::sort(vNew.begin(), vNew.end(), [](const std::string &strA, const std::string &strB) { return sha256Hex("42\n" + strA) < sha256Hex("42\n" + strB); });
                    for (size_t nGroup = 0; nGroup < vNew.size(); ++nGroup) {
                        const auto nEmpty = static_cast<size_t>(std::count(arrCounts.begin(), arrCounts.end(), 0));
                        size_t nBest = 0; double dBest = -1e100;
                        for (size_t n = 0; n < 3; ++n) {
                            if (vNew.size() - nGroup == nEmpty && arrCounts[n] != 0) continue;
                            const double dDeficit = arrRatios[n] * static_cast<double>(jsMembers.size()) - arrCounts[n];
                            if (dDeficit > dBest) { dBest = dDeficit; nBest = n; }
                        }
                        mapAssignment[vNew[nGroup]] = nBest; arrCounts[nBest] += mapGroupCounts[vNew[nGroup]];
                    }
                    if (std::count(arrCounts.begin(), arrCounts.end(), 0) != 0) return fnFail("insufficient_groups", "所选历史分组不能形成三个非空集合，请补充独立数据");
                    Json jsSplits = {{"schema_version", 1}, {"snapshot_id", strId}, {"seed", 42}, {"split_algorithm", "batch_grouped_sha256_deficit_v1"},
                        {"grouping_policy", "collection_batch_and_source_union_v1"}, {"train", Json::array()}, {"val", Json::array()}, {"test", Json::array()}, {"batch_assignment", Json::object()}, {"formal_evaluation_allowed", true}};
                    for (const auto &[strEpisodeId, strBatch] : mapEpisodeBatch) jsSplits[arrNames[mapAssignment[fnRoot(strBatch)]]].push_back(strEpisodeId);
                    for (const auto &[strBatch, strParent] : mapParent) {
                        (void)strParent;
                        const std::string strSplit = arrNames[mapAssignment[fnRoot(strBatch)]];
                        jsSplits["batch_assignment"][strBatch] = strSplit;
                        workflow::put(vWrites, "training/split/" + encodeSegment(strProject) + encodeSegment(strBatch), {{"split", strSplit}});
                    }
                    for (const auto &[strSource, strBatch] : mapSourceBatch) workflow::put(vWrites, "training/source-split/" + encodeSegment(strProject) + encodeSegment(strSource), {{"split", arrNames[mapAssignment[fnRoot(strBatch)]]}});
                    jsFiles["splits.json"] = dumpJson(jsSplits) + "\n";
                    std::string strInstructions;
                    std::sort(jsInstructions.begin(), jsInstructions.end(), [](const Json &jsA, const Json &jsB) { return jsA["instruction_id"] < jsB["instruction_id"]; });
                    for (const Json &jsInstruction : jsInstructions) strInstructions += dumpJson(jsInstruction) + "\n";
                    jsFiles["instructions.jsonl"] = strInstructions;
                    Json jsManifest = {{"schema_version", 1}, {"snapshot_id", strId}, {"created_at", strCreated}, {"created_by", strUser},
                        {"immutable", true}, {"name", jsSnapshot.value("name", "")}, {"selection", jsSnapshot.value("selection", Json::object())},
                        {"split_algorithm", "batch_grouped_sha256_deficit_v1"}, {"target_ratios", {0.8, 0.1, 0.1}}, {"seed", 42},
                        {"admission_policy", "successful_pure_teleop_v1"}, {"replay_required", false}, {"episodes", jsEpisodes},
                        {"splits_file", "splits.json"}, {"splits_sha256", sha256Hex(jsFiles["splits.json"].get<std::string>())},
                        {"instruction_file", "instructions.jsonl"}, {"instruction_sha256", sha256Hex(strInstructions)}};
                    jsFiles["snapshot.json"] = dumpJson(jsManifest) + "\n";
                    jsFiles["transfer.json"] = dumpJson({{"schema_version", 1}, {"transfer_id", "transfer-" + strId}, {"created_by", strUser}, {"created_at", strCreated}, {"raw_hdf5_included", false}}) + "\n";
                    std::string strChecksums;
                    for (auto iter = jsFiles.begin(); iter != jsFiles.end(); ++iter) strChecksums += sha256Hex(iter.value().get<std::string>()) + "  " + iter.key() + "\n";
                    jsFiles["checksums.sha256"] = strChecksums;
                    jsSnapshot["manifest"] = jsManifest;
                    jsSnapshot["manifest_digest"] = sha256Hex(jsFiles["snapshot.json"].get<std::string>());
                    // 主记录只留逐文件摘要索引，证据正文独立成键，导出时校验后再交付。
                    Json jsFilesIndex = Json::object();
                    for (auto iterFile = jsFiles.begin(); iterFile != jsFiles.end(); ++iterFile)
                        jsFilesIndex[iterFile.key()] = {{"sha256", sha256Hex(iterFile.value().get<std::string>())},
                                                        {"size", iterFile.value().get<std::string>().size()}};
                    jsSnapshot["files_index"] = jsFilesIndex;
                    // 血缘 outbox：冻结成功后由后台投影 snapshot 事实（§10.2 platform_snapshot）。
                    // 与业务写入同批，etcd 重放确定性。cv45 marker 激活后，enabled=true 时
                    // 事实是冻结成功的必要条件；enabled=false 时不处理/不累积 outbox。
                    {
                        lineage::AtomicOutboxGateState lineageGate;
                        std::string strLineageGateError;
                        if (!lineage::readAtomicOutboxGate(*m_meta, lineageGate, strLineageGateError)) {
                            return applyStorageFailureResult(strLineageGateError);
                        }
                        const bool bCv45 =
                            commandVersionOf(jsCmd) >= cmd::kAtomicOutboxCommandVersion;
                        if (lineageGate.m_bMarker && !bCv45) {
                            return fnFail(lineage::kAtomicOutboxRequiredCode,
                                          "原子 outbox 已激活，snapshot-freeze 必须使用精确 cv45");
                        }
                        if (!lineageGate.m_bMarker && bCv45) {
                            return fnFail(lineage::kAtomicOutboxRequiredCode,
                                          "原子 outbox 尚未激活，拒绝 cv45 snapshot-freeze");
                        }
                        lineage::LineageStore lineageStore(*m_meta);
                        if (lineageGate.m_bEnabled) {
                            lineage::AdapterContext lineageCtx;
                            for (auto iterFile = jsFiles.begin(); iterFile != jsFiles.end();
                                 ++iterFile) {
                                lineageCtx.m_jsSourceSha256[iterFile.key()] =
                                    sha256Hex(iterFile.value().get<std::string>());
                            }
                            Json jsRefs = Json::object();
                            for (const Json &jsEpisode : jsEpisodes) {
                                const std::string strEvidenceFile =
                                    jsEpisode.value("evidence_file", "");
                                if (!jsFiles.contains(strEvidenceFile)) {
                                    continue;
                                }
                                Json jsEvidenceBody;
                                try {
                                    jsEvidenceBody = parseJsonStrict(
                                        jsFiles[strEvidenceFile].get<std::string>(),
                                        "snapshot evidence");
                                } catch (const std::exception &) {
                                    continue;
                                }
                                lineageCtx.m_jsSnapshotEvidence[strEvidenceFile] = jsEvidenceBody;
                                Json jsRefItem = Json::object();
                                const Json jsAnnotation =
                                    jsEvidenceBody.value("annotation", Json::object());
                                const uint64_t u64EpisodeIndex =
                                    jsEvidenceBody.value("lerobot", Json::object())
                                        .value("episode_index", uint64_t{0});
                                if (!jsAnnotation.empty()) {
                                    jsRefItem["annotation"] = {
                                        {"kind", "annotation"},
                                        {"id", jsAnnotation.value("package_id", "")},
                                        {"version", jsAnnotation.value("package_version", uint64_t{0})},
                                        {"episode_index", u64EpisodeIndex},
                                        {"digest", jsAnnotation.value("digest", "")}};
                                }
                                const Json jsQc = jsEvidenceBody.value("qc", Json::object());
                                if (!jsQc.empty()) {
                                    const std::string strReportFile =
                                        jsQc.value("report_file", "");
                                    if (jsFiles.contains(strReportFile)) {
                                        try {
                                            const Json jsReport = parseJsonStrict(
                                                jsFiles[strReportFile].get<std::string>(),
                                                "qc report");
                                            jsRefItem["qc"] = {
                                                {"kind", "qc"},
                                                {"id", jsQc.value("package_id", "")},
                                                {"version", jsQc.value("version", uint64_t{0})},
                                                {"episode_index", u64EpisodeIndex},
                                                {"digest", sha256Hex(canonicalJson(jsReport))}};
                                        } catch (const std::exception &) {
                                        }
                                    }
                                }
                                const Json jsReview = jsEvidenceBody.value("review", Json::object());
                                if (!jsReview.empty()) {
                                    jsRefItem["review"] = {
                                        {"kind", "review"},
                                        {"id", jsReview.value("review_id", "")}};
                                }
                                jsRefs[strEvidenceFile] = jsRefItem;
                            }
                            lineageCtx.m_jsEvidenceRefs = jsRefs;
                            Json jsFact;
                            std::string strAdapterError;
                            const bool bProjected =
                                lineage::projectPlatformSnapshot(jsManifest, jsSplits,
                                                                  lineageCtx, jsFact,
                                                                  strAdapterError);
                            std::string strFactError;
                            const bool bValid =
                                bProjected &&
                                lineage::validateNativeFact(jsFact, strFactError);
                            if (bValid) {
                                const std::string strOutboxId =
                                    sha256Hex(canonicalJson(jsFact)).substr(0, 32);
                                vWrites.push_back(MetaState::rawPut(
                                    MetaState::cfMeta(),
                                    "lineage/outbox/" + encodeSegment(strProject) + "/" +
                                        strOutboxId,
                                    dumpJson({{"outbox_id", strOutboxId},
                                              {"fact", jsFact},
                                              {"created_at", strCreated}})));
                            } else if (lineageGate.m_bMarker) {
                                return fnFail(
                                    "lineage_projection_required",
                                    "冻结成功但 platform_snapshot 事实生成失败: " +
                                        (bProjected ? strFactError : strAdapterError));
                            } else {
                                logWarn("engine.lineage_snapshot_projection_failed",
                                        {{"project_id", strProject},
                                         {"snapshot_id", strId},
                                         {"error", bProjected ? strFactError : strAdapterError}});
                            }
                        }
                    }
                    workflow::put(vWrites, evidenceKey(strProject, strId), jsFiles);
                    jsSnapshot["frozen_members"] = jsFrozenFlows;
                    jsSnapshot["references"] = jsReferences; jsSnapshot["state"] = "FROZEN"; jsSnapshot["delivery_status"] = "ACTIVE";
                    jsSnapshot["frozen_at"] = strCreated; jsSnapshot["frozen_by"] = strUser;
                } else return fnFail("invalid_request", "未知交付操作");
            }
            jsSnapshot["revision"] = jsSnapshot.value("revision", uint64_t{0}) + 1;
        }
        if (!jsSnapshot["members"].is_array() || jsSnapshot["members"].size() > 1000) return fnFail("invalid_request", "最多选择1000集");
        workflow::put(vWrites, strKey, jsSnapshot);
        jsResponse = jsSnapshot;
    } else return fnFail("invalid_request", "未知流转操作");
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(jsResponse));
    if (!m_meta->applyBatch(vWrites)) return applyStorageFailureResult("训练交付状态保存失败");
    return applyResult(true, "ok", "", jsResponse);
}
}  // namespace sp::engine
