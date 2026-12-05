/**
 * @file engine_annotation.cpp
 * @brief 时间标注相关命令的 apply 实现。
 *
 * 约束：
 *   - apply 不读时钟与配置：时间戳、租约与期限一律由命令携带。
 *   - 条件更新一律以状态机当前记录为底，只覆盖本命令负责的字段。
 *   - 幂等重放要求请求指纹一致；指纹不同返回 409 idempotency_conflict。
 *   - 工作区、任务与分片索引必须在同一批内落盘，否则列表与领取看不到记录。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "common/annotation.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/timeutil.h"
#include "engine/annotationrec.h"
#include "engine/workflow.h"
#include "common/permissions.h"
#include "engine/webrecord.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"

namespace sp {
namespace engine {

// ---- 时间标注：apply 实现（确定性；时间戳由命令携带）----

// 工作区准备状态的单调序：同一 prep_revision 内只允许前进。
//
// - FAILED 排在 RUNNING 之后：同一次尝试可以从 RUNNING 落到 FAILED。
// - READY 最高；未知或空状态按最低处理，把已知的较新状态写回未知状态会被拒绝。
static int prepStateRank(const std::string &strState) {
    if (strState == "READY") {
        return 4;
    }
    if (strState == "FAILED") {
        return 3;
    }
    if (strState == "RUNNING") {
        return 2;
    }
    if (strState == "QUEUED") {
        return 1;
    }
    return 0;
}

std::string DistributedEngine::applyPutAnnotationWorkspace(const Json &jsCmd) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const std::string strWorkspaceJson = jsCmd.value("workspace_json", "{}");
    const std::string strExpectedRawDigest = stringOrEmpty(jsCmd, "expected_raw_digest");
    const uint64_t u64ExpectedPrepRevision = jsCmd.value("expected_prep_revision", 0ULL);
    const auto optExisting =
        m_meta->getGeneric(MetaState::cfMeta(), keyAnnotationWorkspace(strProjectId, strPackageId));
    if (optExisting.has_value()) {
        const auto optRecord = decodeAnnotationWorkspace(*optExisting);
        if (optRecord.has_value()) {
// 首次准备后来源版本与 raw 指纹固定，指纹不一致时拒绝覆盖。
            if (!strExpectedRawDigest.empty() && !optRecord->m_strRawDigest.empty() &&
                optRecord->m_strRawDigest != strExpectedRawDigest) {
                return applyResult(false, "invalid_state", "原始映射指纹不一致", Json::object());
            }
            // 条件更新：写入必须基于读到的 prep_revision。更旧的快照直接拒绝；
            // 同一 revision 内状态只能前进，否则并发 GET 触发的懒推进会把已 READY 的工作区
            // 写回 RUNNING 或 QUEUED，用户看到预览退回未就绪。
            if (u64ExpectedPrepRevision < optRecord->m_u64PrepRevision) {
                return applyResult(false, "invalid_state", "工作区快照已过期", Json::object());
            }
            if (u64ExpectedPrepRevision == optRecord->m_u64PrepRevision) {
                const auto optIncoming = decodeAnnotationWorkspace(strWorkspaceJson);
                if (optIncoming.has_value() &&
                    prepStateRank(optIncoming->m_strPrepState) <
                        prepStateRank(optRecord->m_strPrepState)) {
                    return applyResult(false, "invalid_state", "工作区准备状态不允许回退",
                                       Json::object());
                }
            }
        }
    }
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        keyAnnotationWorkspace(strProjectId, strPackageId),
                                        strWorkspaceJson));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("工作区落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

// 历史 op（cv=1）的准备工作区，不核验来源 raw 摘要与当前发布头是否一致。
//
// - 重放升级前的日志维持当时语义；建立新工作区一律走 prepare_annotation_v2。
std::string DistributedEngine::applyPrepareAnnotation(const Json &jsCmd) {
    return applyPrepareAnnotationChecked(jsCmd, false);
}

// 带来源核验的准备工作区。
std::string DistributedEngine::applyPrepareAnnotationV2(const Json &jsCmd) {
    return applyPrepareAnnotationChecked(jsCmd, true);
}

std::string DistributedEngine::applyPrepareAnnotationChecked(const Json &jsCmd,
                                                             bool bVerifySourceHead) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const std::string strTaskId = stringOrEmpty(jsCmd, "task_id");
    const std::string strTaskJson = jsCmd.value("task_json", "{}");
    const std::string strWorkspaceJson = jsCmd.value("workspace_json", "{}");
    const std::string strIdempotencyKey = stringOrEmpty(jsCmd, "idempotency_key");
    const std::string strFingerprint = stringOrEmpty(jsCmd, "idempotency_fingerprint");
    // 幂等重放：同键已存在且请求指纹一致时返回缓存；指纹不同返回 409 idempotency_conflict。
    // 只按键回放会让同键异内容静默返回旧结果。
    if (!strIdempotencyKey.empty()) {
        const auto optCached = m_meta->getIdempotencyRecord(strProjectId, strIdempotencyKey);
        if (optCached.has_value()) {
            const std::string strStored = optCached->value("fingerprint", std::string());
            if (!strStored.empty() && !strFingerprint.empty() && strStored != strFingerprint) {
                return applyResult(false, "idempotency_conflict", "同一幂等键的请求内容不同",
                                   Json::object());
            }
            Json jsCached;
            try {
                jsCached = parseJsonStrict(optCached->value("response", std::string("{}")),
                                           "idempotency replay");
            } catch (const std::exception &) {
                jsCached = Json::object();
            }
            return applyResult(true, "ok", "", jsCached);
        }
    }
    // 已 READY、QUEUED 或 RUNNING 的工作区不重复创建任务。
    const auto optExisting =
        m_meta->getGeneric(MetaState::cfMeta(), keyAnnotationWorkspace(strProjectId, strPackageId));
    if (optExisting.has_value()) {
        const auto optRecord = decodeAnnotationWorkspace(*optExisting);
        if (optRecord.has_value()) {
            const std::string strState = optRecord->m_strPrepState;
            if (strState == "READY" || strState == "QUEUED" || strState == "RUNNING") {
                Json jsOut = {{"state", strState}, {"task_id", optRecord->m_strTaskId}};
                return applyResult(true, "ok", "", jsOut);
            }
        }
    }
    // 建立工作区前核验来源 raw 摘要等于当前发布头的 raw 摘要。
    // 交错场景：准备预读了 v1 的 raw=H1，另一个发布把发布头换成 raw=H2 的 v2；
    // 陈旧准备若照旧建立工作区，会冻结一个已不存在的来源映射，后续提交与发布的判据都建在
    // 坏前提上。
    // 该核验放在幂等重放与已有工作区早退之后：同键重放必须返回原结果，已有工作区不改固定
    // 来源，重复或并发准备仍按原语义返回 202。
    if (bVerifySourceHead) {
        const std::string strRawDigest = stringOrEmpty(jsCmd, "raw_digest");
        const auto optPkgHead = readPackageMetaStrict(*m_meta, strPackageId);
        if (!optPkgHead.has_value() ||
            packageFromJson(*optPkgHead).m_strProjectId != strProjectId) {
            return applyResult(false, "not_found", "数据包不存在", Json::object());
        }
        const uint64_t u64HeadVersion = packageFromJson(*optPkgHead).m_u64LatestVersion;
        const auto optHeadRaw = m_meta->getPackageVersion(strPackageId, u64HeadVersion);
        if (u64HeadVersion == 0 || !optHeadRaw.has_value()) {
            return applyResult(false, "invalid_state", "当前发布头不可读", Json::object());
        }
        const VersionStore headVersion = versionFromJson(*optHeadRaw);
        if (headVersion.m_strState != "PUBLISHED" || !headVersion.m_optManifest.has_value()) {
            return applyResult(false, "invalid_state", "当前发布头不是已发布的版本", Json::object());
        }
        const Json &jsStoredManifest = *headVersion.m_optManifest;
        std::string strManifestError;
        if (!jsStoredManifest.is_object() || !jsStoredManifest.contains("entries") ||
            !validateAnnotationManifestEntries(jsStoredManifest["entries"], strManifestError)) {
            return applyResult(false, "invalid_manifest",
                               strManifestError.empty() ? "已发布 Manifest 缺少 entries" : strManifestError,
                               Json::object());
        }
        // 只比较 raw 映射：发布只改 annotation、auxiliary 与元数据时 raw 映射不变，
        // 陈旧准备因此仍可建立工作区，与发布侧“相同 raw 可改其它条目”同一判据。
        if (strRawDigest.empty() ||
            rawMappingDigest((*headVersion.m_optManifest)["entries"]) != strRawDigest) {
            return applyResult(false, "invalid_state",
                               "工作区来源的原始映射已不是当前发布头", Json::object());
        }
    }
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyConversion(strTaskId), strTaskJson));
    // 标注工作台准备也写 keyConversion，必须同批写 convidx 索引。
    // 漏写会让标注任务从 listConversions 与 claimConversion 消失，两者按本项目索引枚举。
    if (!strProjectId.empty() && !strTaskId.empty()) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), keyConvIndex(strProjectId, strTaskId), std::string()));
    }
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        keyAnnotationWorkspace(strProjectId, strPackageId),
                                        strWorkspaceJson));
    if (!strIdempotencyKey.empty()) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfIdempotency(), keyIdempotency(strProjectId, strIdempotencyKey),
dumpJson({{"status", 202},
                      {"response", jsCmd.value("idempotency_response", "{}")},
                      {"fingerprint", strFingerprint},
                      {"created_at_ms", jsCmd.value("idempotency_created_at_ms", int64_t{0})},
                      {"tenant", strProjectId},
                      {"key", strIdempotencyKey}})));
    }
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("准备任务落盘失败");
    }
    Json jsResponse;
    try {
        jsResponse = parseJsonStrict(jsCmd.value("idempotency_response", "{}"), "prepare");
    } catch (const std::exception &) {
        jsResponse = Json::object();
    }
    return applyResult(true, "ok", "", jsResponse);
}

std::string DistributedEngine::applyPutAnnotationLabels(const Json &jsCmd) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const uint64_t u64ExpectedRevision = jsCmd.value("expected_revision", 0ULL);
    const auto optExisting =
        m_meta->getGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProjectId));
    uint64_t u64CurrentRevision = 0;
    if (optExisting.has_value()) {
        const auto optRecord = decodeAnnotationLabels(*optExisting);
        if (optRecord.has_value()) {
            u64CurrentRevision = optRecord->m_u64Revision;
        }
    }
    if (u64ExpectedRevision != u64CurrentRevision) {
        return applyResult(false, "label_conflict", "标签修订号冲突", Json::object());
    }
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyAnnotationLabels(strProjectId),
                                        jsCmd.value("labels_json", "{}")));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("标签落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

namespace {

// 标注租约到期的确定性上界：配置上限 3600 s 加 60 s 时钟余量。
//
// - apply 不读本机配置，故写成常量，让各节点与重放得到同一裁决。
constexpr int64_t kAnnotationLeaseMaxMs = 3600LL * 1000 + 60LL * 1000;

}  // namespace

std::string DistributedEngine::applyClaimAnnotationEpisode(const Json &jsCmd) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const uint64_t u64EpisodeIndex = jsCmd.value("episode_index", 0ULL);
    const std::string strUserId = stringOrEmpty(jsCmd, "user_id");
    const std::string strLeaseDigest = stringOrEmpty(jsCmd, "lease_digest");
    const int64_t i64Expires = jsCmd.value("lease_expires_ms", int64_t{0});
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    const Json jsActor = jsCmd.value("request_authorization", Json::object());
    const std::string strPurpose = jsActor.value("purpose", "annotation");
    if (workflow::enabled(*m_meta)) {
        if (jsActor.empty()) return applyResult(false, "workflow_upgrade_required", "请使用已升级的领取界面", Json::object());
        const Json jsFlow = workflow::read(*m_meta, workflow::key(strProjectId, strPackageId, u64EpisodeIndex));
        const std::string strState = jsFlow.value("state", "UNSUBMITTED");
        if (strPurpose == "review") {
            if (strState != "AWAITING_REVIEW" && strState != "NEEDS_CONFIRMATION" && strState != "APPROVED") return applyResult(false, "invalid_state", "当前阶段不能领取人工审核", Json::object());
        } else {
            if (strState != "UNSUBMITTED" && strState != "RETURNED" && strState != "APPROVED") return applyResult(false, "invalid_state", "自动检查及待审核期间标注只读", Json::object());
            const std::string strAssignee = jsFlow.value("assignee_id", "");
            if (strState == "RETURNED" && !strAssignee.empty() && strAssignee != strUserId) {
                const auto optUser = loadUserById(strAssignee);
                const auto optGrantRaw = m_meta->getGeneric(MetaState::cfMeta(), keyUserProject(strAssignee, strProjectId));
                const auto optGrant = optGrantRaw.has_value() ? decodeUserProject(*optGrantRaw) : std::optional<WebUserProjectRecord>();
                if (optUser.has_value() && !optUser->m_bDisabled && (optUser->m_bAdmin || (optGrant.has_value() && hasProjectPermission(projectPermissions(optGrant->m_jsPermissions, optGrant->m_bCanWrite), "annotation.edit"))))
                    return applyResult(false, "assigned_to_other", "任务已退给其他标注人，请由质检人员转交", Json::object());
            }
        }
    }
    const auto optExisting = m_meta->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex));
    AnnotationEpisodeRecord current;
    if (optExisting.has_value()) {
        current = decodeAnnotationEpisode(*optExisting).value_or(AnnotationEpisodeRecord());
    }
    // 排他领取：其他用户在租约有效时收到 lease_conflict；同一用户重新领取会轮换令牌，
    // 写入新摘要，旧标签页随之只读；租约过期则可接管。
    if (!current.m_strLeaseTokenDigest.empty() && current.i64LeaseExpiresMs > i64Now &&
        current.m_strLeaseUserId != strUserId &&
        current.m_strLeaseTokenDigest != strLeaseDigest) {
        return applyResult(false, "lease_conflict", "该 episode 已被其他用户领取",
                           Json::object());
    }
    // 条件更新：一律以状态机当前记录为底，只覆盖租约相关字段；仅当记录不存在时才采用
    // 命令携带的初始值。
    // 旧实现按快照新鲜（draft_revision 与 published_version 一致）决定整份采纳命令里的
    // episode_json，但 review 提交只推进 review_seq，快照因此被误判新鲜，next 取命令值会把
    // review_seq 写回旧值：下一次 review 重复分配同一序号，覆盖已有审核记录。
    // 去掉快照新鲜判断后，草稿、发布版本与 review_seq 都由当前记录保证单调。
    AnnotationEpisodeRecord next = current;
    if (!optExisting.has_value()) {
        next = decodeAnnotationEpisode(jsCmd.value("episode_json", "{}"))
                   .value_or(AnnotationEpisodeRecord());
    }
    // 租约到期上界：命令本可携带任意远期到期时间，一条领取就能把 episode 永久锁给别人。
    // 上限是配置上限 3600 s 加 1 分钟时钟余量，apply 不读配置。
    if (i64Now > 0 && i64Expires > i64Now + kAnnotationLeaseMaxMs) {
        return applyResult(false, "invalid_request", "租约到期时间超出上限", Json::object());
    }
    next.m_strProjectId = strProjectId;
    next.m_strPackageId = strPackageId;
    next.m_u64EpisodeIndex = u64EpisodeIndex;
    next.m_strLeasePurpose = strPurpose;
    next.m_strLeaseUserId = strUserId;
    next.m_strLeaseTokenDigest = strLeaseDigest;
    next.i64LeaseExpiresMs = i64Expires;
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex),
        encodeAnnotationEpisode(next)));
    if (workflow::enabled(*m_meta) && strPurpose == "annotation") {
        const std::string strFlowKey = workflow::key(strProjectId, strPackageId, u64EpisodeIndex);
        Json jsFlow = workflow::read(*m_meta, strFlowKey);
        if (jsFlow.value("state", "") == "RETURNED" && jsFlow.value("assignee_id", "") != strUserId) {
            jsFlow["assignee_id"] = strUserId;
            jsFlow["revision"] = jsFlow.value("revision", uint64_t{0}) + 1;
            workflow::put(vWrites, strFlowKey, jsFlow);
        }
    }
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("领取落盘失败");
    }
    return applyResult(true, "ok", "", {{"episode_json", encodeAnnotationEpisode(next)}});
}

// 标注续租的 apply。
//
// - 令牌不匹配返回 lease_conflict；租约已过期也拒绝续租。
// - 命令缺 now_ms 时无法判定过期，跳过该检查。
// - 续租同样受确定性上界约束，否则一次续租就能把别人的 episode 锁到任意远期。
std::string DistributedEngine::applyRenewAnnotationLease(const Json &jsCmd) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const uint64_t u64EpisodeIndex = jsCmd.value("episode_index", 0ULL);
    const std::string strLeaseDigest = stringOrEmpty(jsCmd, "lease_digest");
    const auto optExisting = m_meta->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex));
    if (!optExisting.has_value()) {
        return applyResult(false, "lease_conflict", "尚未领取该 episode", Json::object());
    }
    AnnotationEpisodeRecord current =
        decodeAnnotationEpisode(*optExisting).value_or(AnnotationEpisodeRecord());
    if (current.m_strLeaseTokenDigest != strLeaseDigest) {
        return applyResult(false, "lease_conflict", "租约令牌不匹配", Json::object());
    }
    // 租约过期后拒绝续租。
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    if (i64Now > 0 && current.i64LeaseExpiresMs > 0 && current.i64LeaseExpiresMs <= i64Now) {
        return applyResult(false, "lease_conflict", "租约已过期", Json::object());
    }
    // 续租同样受确定性上界约束：否则一次续租就能把别人的 episode 锁到任意远期。
    const int64_t i64Expires = jsCmd.value("lease_expires_ms", int64_t{0});
    if (i64Now > 0 && i64Expires > i64Now + kAnnotationLeaseMaxMs) {
        return applyResult(false, "invalid_request", "租约到期时间超出上限", Json::object());
    }
    current.i64LeaseExpiresMs = i64Expires;
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex),
        encodeAnnotationEpisode(current)));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("续租落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

// 释放标注租约的 apply。
//
// - 记录不存在时幂等成功：已过期的同令牌释放不报错。
// - 令牌不匹配返回 lease_conflict。
std::string DistributedEngine::applyReleaseAnnotationLease(const Json &jsCmd) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const uint64_t u64EpisodeIndex = jsCmd.value("episode_index", 0ULL);
    const std::string strLeaseDigest = stringOrEmpty(jsCmd, "lease_digest");
    const auto optExisting = m_meta->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex));
    if (!optExisting.has_value()) {
        // 已过期的同令牌释放仍幂等。
        return applyResult(true, "ok", "", Json::object());
    }
    AnnotationEpisodeRecord current =
        decodeAnnotationEpisode(*optExisting).value_or(AnnotationEpisodeRecord());
    if (current.m_strLeaseTokenDigest != strLeaseDigest) {
        return applyResult(false, "lease_conflict", "租约令牌不匹配", Json::object());
    }
    current.m_strLeaseUserId.clear();
    current.m_strLeaseTokenDigest.clear();
    current.i64LeaseExpiresMs = 0;
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex),
        encodeAnnotationEpisode(current)));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("释放落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

// 保存标注草稿的 apply。
//
// - 当前阶段不是 UNSUBMITTED、RETURNED 或 APPROVED 时拒绝修改。
// - 租约令牌不符或已过期返回 lease_conflict；草稿修订号不一致返回 draft_conflict。
// - 保存后草稿修订号加 1。
std::string DistributedEngine::applyPutAnnotationDraft(const Json &jsCmd) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const uint64_t u64EpisodeIndex = jsCmd.value("episode_index", 0ULL);
    const std::string strLeaseDigest = stringOrEmpty(jsCmd, "lease_digest");
    const uint64_t u64ExpectedRevision = jsCmd.value("expected_revision", 0ULL);
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    if (workflow::enabled(*m_meta)) {
        const Json jsFlow = workflow::read(*m_meta, workflow::key(strProjectId, strPackageId, u64EpisodeIndex));
        const std::string strState = jsFlow.value("state", "UNSUBMITTED");
        if (strState != "UNSUBMITTED" && strState != "RETURNED" && strState != "APPROVED") return applyResult(false, "invalid_state", "当前阶段不能修改标注", Json::object());
    }
    const auto optExisting = m_meta->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex));
    if (!optExisting.has_value()) {
        return applyResult(false, "lease_conflict", "尚未领取该 episode", Json::object());
    }
    AnnotationEpisodeRecord current =
        decodeAnnotationEpisode(*optExisting).value_or(AnnotationEpisodeRecord());
    // 租约过期或令牌不符。
    if (current.m_strLeaseTokenDigest != strLeaseDigest || current.i64LeaseExpiresMs <= i64Now) {
        return applyResult(false, "lease_conflict", "租约已过期或被其他用户接管", Json::object());
    }
    if (current.m_u64DraftRevision != u64ExpectedRevision) {
        return applyResult(false, "draft_conflict", "草稿修订号不一致", Json::object());
    }
    current.m_strDraftJson = jsCmd.value("events_json", "[]");
    // 缺省为空串表示保持现有 episode 记录：PUT 的 episode 是可选字段。
    if (const std::string strEpisodeJson = jsCmd.value("episode_json", std::string());
        !strEpisodeJson.empty()) {
        current.m_strEpisodeJson = strEpisodeJson;
    }
    current.m_u64DraftRevision = current.m_u64DraftRevision + 1;
    current.i64DraftSavedAtMs = i64Now;
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex),
        encodeAnnotationEpisode(current)));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("草稿落盘失败");
    }
    return applyResult(true, "ok", "", {{"episode_json", encodeAnnotationEpisode(current)}});
}

// 取当前发布头中该 episode 的标注摘要。
//
// - 路径候选由命令携带，Leader 依配置算好后写入日志：apply 内不读 m_config，
// 路径差异不会让副本对同一命令得出不同摘要。
// - 先按 role=annotation 且路径完全相同的条目匹配。
// - 再按 basename 兜底，用于前缀不同但同名文件的迁移场景；要求唯一命中，歧义即返回空串，
// 不任意挑选，保证各副本确定一致。
// - 从未发布、记录缺失或项目不符时返回空串。
std::string DistributedEngine::currentPublishedAnnotationDigest(
    const std::string &strProjectId, const std::string &strPackageId, uint64_t u64EpisodeIndex,
    const std::string &strAnnotationPath, const std::string &strLegacyPath) {
    (void)u64EpisodeIndex;  // 路径已由命令携带，序号仅用于调用形状与可读性
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value()) {
        return std::string();
    }
    if (packageFromJson(*optPackage).m_strProjectId != strProjectId) {
        return std::string();
    }
    const uint64_t u64Latest = packageFromJson(*optPackage).m_u64LatestVersion;
    if (u64Latest == 0) {
        return std::string();  // 从未发布过：没有可作为基准的已发布内容
    }
    const auto optVersion = m_meta->getPackageVersion(strPackageId, u64Latest);
    if (!optVersion.has_value()) {
        return std::string();
    }
    const VersionStore version = versionFromJson(*optVersion);
    if (!version.m_optManifest.has_value()) {
        return std::string();
    }
    const Json jsEntries = (*version.m_optManifest).value("entries", Json::array());
    // 候选路径来自命令，去重后跳过空串。
    std::vector<std::string> vPaths;
    for (const std::string &strPath : {strAnnotationPath, strLegacyPath}) {
        if (strPath.empty() ||
            std::find(vPaths.begin(), vPaths.end(), strPath) != vPaths.end()) {
            continue;
        }
        vPaths.push_back(strPath);
    }
    // 精确路径命中：Manifest 中 role=annotation 且 path 完全相同的条目。
    for (const std::string &strPath : vPaths) {
        for (const Json &jsEntry : jsEntries) {
            if (stringOrEmpty(jsEntry, "path") != strPath ||
                stringOrEmpty(jsEntry, "role") != kAnnotationRole) {
                continue;
            }
            const auto optObject = m_meta->getObject(stringOrEmpty(jsEntry, "blob_id"));
            return optObject.has_value() ? optObject->m_strSha256 : std::string();
        }
    }
    // basename 兜底，用于前缀不同但同名文件的迁移场景。
    // 要求唯一命中，歧义即返回空串，不任意挑选，保证各副本确定一致。
    for (const std::string &strPath : vPaths) {
        const std::string strBase = basenameOf(strPath);
        if (strBase.empty()) {
            continue;
        }
        std::size_t nMatches = 0;
        std::string strBlobId;
        for (const Json &jsEntry : jsEntries) {
            if (stringOrEmpty(jsEntry, "role") != kAnnotationRole ||
                basenameOf(stringOrEmpty(jsEntry, "path")) != strBase) {
                continue;
            }
            ++nMatches;
            strBlobId = stringOrEmpty(jsEntry, "blob_id");
        }
        if (nMatches > 1) {
            return std::string();  // 歧义：多个同名标注条目，无法确定性挑选
        }
        if (nMatches == 1) {
            const auto optObject = m_meta->getObject(strBlobId);
            return optObject.has_value() ? optObject->m_strSha256 : std::string();
        }
    }
    return std::string();
}

// 独立审核记录的 apply
// - 不改事件的决策（ACCEPT、REJECT_DATA、ESCALATE）。
//
// - Leader 已填好正文（review_id、reviewer_id、annotator_id、created_at）。
// - apply 校验租约与 qc 新鲜度后分配 review_seq，取 episode.review_seq 加 1，单调递增。
// - 审核记录与 episode 记录在同一批内落盘。
std::string DistributedEngine::applyPutAnnotationReview(const Json &jsCmd) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const uint64_t u64EpisodeIndex = jsCmd.value("episode_index", 0ULL);
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一幂等键的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    const auto optRaw = m_meta->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex));
    if (!optRaw.has_value()) {
        return applyResult(false, "lease_conflict", "尚未领取该 episode", Json::object());
    }
    AnnotationEpisodeRecord episode =
        decodeAnnotationEpisode(*optRaw).value_or(AnnotationEpisodeRecord());
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    if (episode.m_strLeaseTokenDigest != stringOrEmpty(jsCmd, "lease_digest") ||
        (i64Now > 0 && episode.i64LeaseExpiresMs > 0 && episode.i64LeaseExpiresMs <= i64Now)) {
        return applyResult(false, "lease_conflict", "租约已过期或被其他用户接管", Json::object());
    }
    Json jsBody;
    try {
        jsBody = parseJsonStrict(jsCmd.value("review_json", "{}"), "审核记录");
    } catch (const std::exception &) {
        return applyResult(false, "invalid_review", "审核记录不合法", Json::object());
    }
    // qc_stale：qc_ref.annotation_digest 必须等于该 episode 当前已发布 JSONL 摘要。
    // 路径由命令携带，Leader 依配置算好；apply 内不读本机配置，避免副本间判定分叉。
    const std::string strAnnotationPath = stringOrEmpty(jsCmd, "annotation_path");
    const std::string strLegacyAnnotationPath = stringOrEmpty(jsCmd, "legacy_annotation_path");
    const std::string strCurrent = currentPublishedAnnotationDigest(
        strProjectId, strPackageId, u64EpisodeIndex, strAnnotationPath, strLegacyAnnotationPath);
    const std::string strQcDigest =
        stringOrEmpty(jsBody.value("qc_ref", Json::object()), "annotation_digest");
    if (!strQcDigest.empty() && strQcDigest != strCurrent) {
        return applyResult(false, "qc_stale", "QC 依据的标注已变化，请重新评估", Json::object());
    }
    AnnotationReviewRecord record;
    record.m_strProjectId = strProjectId;
    record.m_strPackageId = strPackageId;
    record.m_u64EpisodeIndex = u64EpisodeIndex;
    record.m_u64ReviewSeq = episode.m_u64ReviewSeq + 1;
    record.m_jsBody = jsBody;
    record.m_jsBody["old_annotation_digest"] = strCurrent;
    record.m_jsBody["new_annotation_digest"] = strCurrent;  // 不改事件：前后一致
    Json jsResponse = {{"review_id", stringOrEmpty(jsBody, "review_id")},
                       {"review_seq", record.m_u64ReviewSeq},
                       {"recorded_at", stringOrEmpty(jsBody, "created_at")}};
    episode.m_u64ReviewSeq = record.m_u64ReviewSeq;
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        keyAnnotationReview(strProjectId, strPackageId, u64EpisodeIndex, record.m_u64ReviewSeq),
        encodeAnnotationReview(record)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex),
        encodeAnnotationEpisode(episode)));
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(jsResponse));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("审核记录落盘失败");
    }
    return applyResult(true, "ok", "", jsResponse);
}

std::string DistributedEngine::applySubmitAnnotationEpisode(const Json &jsCmd) {
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const uint64_t u64EpisodeIndex = jsCmd.value("episode_index", 0ULL);
    const std::string strLeaseDigest = stringOrEmpty(jsCmd, "lease_digest");
    const uint64_t u64DraftRevision = jsCmd.value("draft_revision", 0ULL);
    const uint64_t u64BasePublished = jsCmd.value("base_published_version", 0ULL);
    const uint64_t u64ExpectedLatest = jsCmd.value("expected_latest_version", 0ULL);
    const std::string strIdempotencyKey = stringOrEmpty(jsCmd, "idempotency_key");
    const std::string strFingerprint = stringOrEmpty(jsCmd, "idempotency_fingerprint");
    const bool bQualityMode =
        jsCmd.value("quality_mode", std::string()) == workflow::kQualityModeAnnotatedMultimodalV1;
    if (workflow::enabled(*m_meta) || bQualityMode) {
        if (!workflowActorAllowed(strProjectId, jsCmd.value("actor_id", ""), jsCmd.value("session_digest", ""), "annotation.edit", jsCmd.value("now_ms", int64_t{0})))
            return applyResult(false, "forbidden", "标注权限或登录已改变", Json::object());
    }
    // 幂等重放：同键已存在且请求指纹一致时返回；指纹不同返回 409。
    if (!strIdempotencyKey.empty()) {
        const auto optCached = m_meta->getIdempotencyRecord(strProjectId, strIdempotencyKey);
        if (optCached.has_value()) {
            const std::string strStored = optCached->value("fingerprint", std::string());
            if (!strStored.empty() && !strFingerprint.empty() && strStored != strFingerprint) {
                return applyResult(false, "idempotency_conflict", "同一幂等键的请求内容不同",
                                   Json::object());
            }
            Json jsCached;
            try {
                jsCached = parseJsonStrict(optCached->value("response", std::string("{}")),
                                           "idempotency replay");
            } catch (const std::exception &) {
                jsCached = Json::object();
            }
            return applyResult(true, "ok", "", jsCached);
        }
    }
    if (const std::string strWorkflowError = workflow::submitError(*m_meta, jsCmd); !strWorkflowError.empty())
        return applyResult(false, "workflow_conflict", strWorkflowError, Json::object());
    // 确定性：时间戳、提交 ID 与 Manifest 条目上限一律由 Leader 放进命令。
    // apply 内不读本机时钟、不取随机数、不读本机配置，否则同一日志在各副本落盘不同，
    // 多节点状态分叉，failover 后同键重放拿到的 submission_id 与首次响应也不一致。
    //
    // 兼容旧格式在途条目（跨版本升级窗口）：修复前的命令不带这三个字段。若已入日志、
    // 尚未 apply 即崩溃的旧条目在升级后被重放，直接拒绝会让不同版本的节点对同一日志产生
    // 不同状态。这里按可从命令与状态推导的确定性值补齐：
    // - created_at：取命令的 published_at，旧格式已有。
    // - submission_id：取项目、包、episode、基准发布版本与标注 Blob 摘要的 SHA-256 前 32 位。
    // - 条目上限：视为不限。旧节点当时用的是本机配置，无法在这里复现；
    // 新命令一律携带该字段，容量判定不受影响。
    std::string strCreatedAt = stringOrEmpty(jsCmd, "created_at");
    std::string strSubmissionId = stringOrEmpty(jsCmd, "submission_id");
    uint64_t u64MaxManifestEntries = jsCmd.value("max_manifest_entries", 0ULL);
    if (strCreatedAt.empty()) {
        strCreatedAt = stringOrEmpty(jsCmd, "published_at");
    }
    if (strCreatedAt.empty()) {
        return applyResult(false, "invalid_request", "缺少创建时间", Json::object());
    }
    if (strSubmissionId.empty()) {
        strSubmissionId = sha256Hex(strProjectId + "|" + strPackageId + "|" +
                                    std::to_string(u64EpisodeIndex) + "|" +
                                    std::to_string(u64BasePublished) + "|" +
                                    stringOrEmpty(jsCmd, "blob_sha256"))
                              .substr(0, 32);
    }
    if (u64MaxManifestEntries == 0) {
        u64MaxManifestEntries = std::numeric_limits<uint64_t>::max();
    }
    const auto optPkgRaw = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPkgRaw.has_value()) {
        return applyResult(false, "not_found", "数据包不存在", Json::object());
    }
    PackageStore packageEntry = packageFromJson(*optPkgRaw);
    if (packageEntry.m_strProjectId != strProjectId) {
        return applyResult(false, "not_found", "数据包不存在", Json::object());
    }
    const auto optEpRaw = m_meta->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex));
    if (!optEpRaw.has_value()) {
        return applyResult(false, "lease_conflict", "尚未领取该 episode", Json::object());
    }
    AnnotationEpisodeRecord episode =
        decodeAnnotationEpisode(*optEpRaw).value_or(AnnotationEpisodeRecord());
    // 领取令牌与草稿修订号在 apply 内二次校验。
    if (episode.m_strLeaseTokenDigest != strLeaseDigest) {
        return applyResult(false, "lease_conflict", "租约令牌不匹配", Json::object());
    }
    // 租约过期后拒绝提交；旧格式命令缺 now_ms 时无法判定，跳过该检查。
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    if (i64Now > 0 && episode.i64LeaseExpiresMs > 0 && episode.i64LeaseExpiresMs <= i64Now) {
        return applyResult(false, "lease_conflict", "租约已过期", Json::object());
    }
    // 最新版本被删除或回收后不得再提交，以 apply 内的当前状态为准。
    // 发布头为 0 表示从未发布过版本，无从判定，不做拒绝。
    const auto optPkgNow = readPackageMetaStrict(*m_meta, strPackageId);
    if (optPkgNow.has_value() && packageFromJson(*optPkgNow).m_u64LatestVersion > 0) {
        const auto optLatestNow =
            m_meta->getPackageVersion(strPackageId, packageFromJson(*optPkgNow).m_u64LatestVersion);
        if (!optLatestNow.has_value() ||
            versionFromJson(*optLatestNow).m_strState != "PUBLISHED") {
            return applyResult(false, "version_deleted", "最新版本已删除", Json::object());
        }
    }
    if (episode.m_u64DraftRevision != u64DraftRevision) {
        return applyResult(false, "draft_conflict", "草稿修订号不一致", Json::object());
    }
    // 发布头串行：读最新 Manifest；同 episode 自领取后若已有提交，基准发布版本已变化则
    // 返回 episode_conflict。
    const uint64_t u64Latest = packageEntry.m_u64LatestVersion;
    if (episode.m_u64PublishedVersion != u64BasePublished) {
        Json jsCurrent = {{"package_id", strPackageId},
                          {"latest_version", u64Latest},
                          {"episode_published_version", episode.m_u64PublishedVersion}};
        return applyResult(false, "episode_conflict", "该 episode 的发布版本已变化", jsCurrent);
    }
    // 先检查存量 Manifest 形状，避免审核摘要读取先泄漏 JSON 类型异常。
    Json jsManifest;
    if (u64Latest > 0) {
        const auto optLatestVer = m_meta->getPackageVersion(strPackageId, u64Latest);
        if (!optLatestVer.has_value()) {
            return applyResult(false, "invalid_state", "最新发布版本缺失", Json::object());
        }
        VersionStore latestVersion = versionFromJson(*optLatestVer);
        if (!latestVersion.m_optManifest.has_value()) {
            return applyResult(false, "invalid_state", "最新发布版本缺少 Manifest", Json::object());
        }
        const Json &jsStoredManifest = *latestVersion.m_optManifest;
        std::string strManifestError;
        if (!jsStoredManifest.is_object() || !jsStoredManifest.contains("entries") ||
            !validateAnnotationManifestEntries(jsStoredManifest["entries"], strManifestError)) {
            return applyResult(false, "invalid_manifest",
                               strManifestError.empty() ? "已发布 Manifest 缺少 entries" : strManifestError,
                               Json::object());
        }
        jsManifest = *latestVersion.m_optManifest;
    } else {
        jsManifest = Json::object();
    }
    // review 上下文，校验顺序为 episode 发布版本、QC 新鲜度、原始映射。
    // old 摘要取自当前发布版本，新版本尚未落盘；内容摘要相同时拒绝并返回 invalid_review。
    const std::string strReviewJson = stringOrEmpty(jsCmd, "review_json");
    const std::string strAnnotatorId = stringOrEmpty(jsCmd, "annotator_id");
    const std::string strNewDigest = stringOrEmpty(jsCmd, "blob_sha256");
    // 标注路径由命令携带，Leader 依配置算好；QC 新鲜度判定与下方 Manifest 合并共用。
    // apply 内不读本机配置，保证确定性。
    const std::string strPath = stringOrEmpty(jsCmd, "annotation_path");
    const std::string strLegacyPath = stringOrEmpty(jsCmd, "legacy_annotation_path");
    AnnotationReviewRecord reviewRecord;
    bool bHasReview = !strReviewJson.empty();
    std::string strOldDigest;
    if (bHasReview) {
        Json jsReviewBody;
        try {
            jsReviewBody = parseJsonStrict(strReviewJson, "审核记录");
        } catch (const std::exception &) {
            return applyResult(false, "invalid_review", "审核记录不合法", Json::object());
        }
        strOldDigest = currentPublishedAnnotationDigest(strProjectId, strPackageId, u64EpisodeIndex,
                                                       strPath, strLegacyPath);
        if (!strOldDigest.empty() && strOldDigest == strNewDigest) {
            return applyResult(false, "invalid_review", "提交内容与基准已发布内容相同",
                               Json::object());
        }
        const std::string strQcDigest =
            stringOrEmpty(jsReviewBody.value("qc_ref", Json::object()), "annotation_digest");
        if (!strQcDigest.empty() && strQcDigest != strOldDigest) {
            return applyResult(false, "qc_stale", "QC 依据的标注已变化，请重新评估",
                               Json::object());
        }
        reviewRecord.m_strProjectId = strProjectId;
        reviewRecord.m_strPackageId = strPackageId;
        reviewRecord.m_u64EpisodeIndex = u64EpisodeIndex;
        reviewRecord.m_u64ReviewSeq = episode.m_u64ReviewSeq + 1;
        reviewRecord.m_jsBody = jsReviewBody;
        reviewRecord.m_jsBody["old_annotation_digest"] = strOldDigest;
        reviewRecord.m_jsBody["new_annotation_digest"] = strNewDigest;
        reviewRecord.m_jsBody["submission_id"] = strSubmissionId;
    }
    // 期间其他 episode 已提交时发布头已在状态机内推进：以 apply 读到的最新发布头合并，
    // 不同 episode 的提交自动合并，不需要也不应拒绝。
    (void)u64ExpectedLatest;
    // QC 新鲜度之后再复核原始映射（保持正常输入的错误判定顺序）。
    if (u64Latest > 0) {
        const std::string strExpectedRawDigest = stringOrEmpty(jsCmd, "expected_raw_digest");
        if (!strExpectedRawDigest.empty() &&
            rawMappingDigest(jsManifest["entries"]) != strExpectedRawDigest) {
            return applyResult(false, "invalid_state", "源包原始映射指纹不一致", Json::object());
        }
    }
    // 复制最新 Manifest 并替换该 episode 条目。strPath 与 strLegacyPath 已在 review 上下文
    // 之前从命令读出，QC 判定与 Manifest 合并共用。
    const std::string strBlobId = stringOrEmpty(jsCmd, "blob_id");
    const uint64_t u64BlobSize = jsCmd.value("blob_size", 0ULL);
    const std::string strBlobSha256 = stringOrEmpty(jsCmd, "blob_sha256");
    // 标注 Blob 必须已在状态机内 COMMITTED，且长度与摘要与命令一致，
    // 否则不能发布引用它的新版本。
    const auto optBlob = m_meta->getObject(strBlobId);
    if (!optBlob.has_value() || optBlob->m_strTenant != strProjectId ||
        optBlob->m_eState != ObjectState::kCommitted || optBlob->m_u64Size != u64BlobSize ||
        (!strBlobSha256.empty() && optBlob->m_strSha256 != strBlobSha256)) {
        return applyResult(false, "invalid_state", "标注 Blob 未就绪", Json::object());
    }
    Json jsMetadata = jsManifest.contains("metadata") ? jsManifest["metadata"] : Json::object();
    Json jsEntries = jsManifest.contains("entries") ? jsManifest["entries"] : Json::array();
    Json jsNewEntries = Json::array();
    bool bReplaced = false;
    for (const Json &jsEntry : jsEntries) {
        if (!strLegacyPath.empty() && strLegacyPath != strPath &&
            stringOrEmpty(jsEntry, "path") == strLegacyPath &&
            stringOrEmpty(jsEntry, "role") == kAnnotationRole) {
            continue;  // 惰性迁移：v1 条目由 v2 提交取代
        }
        if (stringOrEmpty(jsEntry, "path") == strPath) {
            if (stringOrEmpty(jsEntry, "role") != kAnnotationRole) {
                return applyResult(false, "invalid_annotation", "标注路径被非标注条目占用",
                                   Json::object());
            }
            jsNewEntries.push_back(
                {{"path", strPath}, {"role", kAnnotationRole}, {"blob_id", strBlobId}});
            bReplaced = true;
        } else {
            jsNewEntries.push_back(jsEntry);
        }
    }
    if (!bReplaced) {
        jsNewEntries.push_back(
            {{"path", strPath}, {"role", kAnnotationRole}, {"blob_id", strBlobId}});
    }
    // 条目上限由命令携带：各节点 MAX_MANIFEST_ENTRIES 配置不同时，apply 内读本机配置会让
    // 同一条日志一边接受、一边拒绝。
    if (jsNewEntries.size() > u64MaxManifestEntries) {
        // current_entries 是合并前的条目数：要么新增 1 条、要么替换 1 条。
        const size_t nCurrentEntries = jsNewEntries.size() - (bReplaced ? 0 : 1);
        return applyResult(false, "manifest_capacity_exceeded", "Manifest 条目数超过上限",
                           Json{{"current_entries", nCurrentEntries},
                                {"required_entries", jsNewEntries.size()},
                                {"limit", u64MaxManifestEntries}});
    }
    const Json jsNewManifest = {{"metadata", jsMetadata}, {"entries", jsNewEntries}};
    // 分配新版本并发布：next_version 单调递增，PUBLISHED 与包头 latest 联动。
    VersionStore version;
    version.m_strPackageId = strPackageId;
    version.m_u64Version = packageEntry.m_u64NextVersion;
    version.m_u64ExpectedParent = u64Latest;
    // 新版本的 source 指向提交前的发布头，版本谱系因此可追溯。
    version.m_optSource = Json{{"package_id", strPackageId}, {"version", u64Latest}};
    version.m_strState = "PUBLISHED";
    version.m_strNote = "annotation submit";
    version.m_optManifest = jsNewManifest;
    version.m_strManifestDigest = sha256Hex(canonicalJson(jsNewManifest));
    version.m_strCreatedAt = strCreatedAt;
    version.m_strPublishedAt = stringOrEmpty(jsCmd, "published_at");
    if (version.m_strPublishedAt->empty()) {
        return applyResult(false, "invalid_request", "缺少发布时间", Json::object());
    }
    packageEntry.m_u64NextVersion = version.m_u64Version + 1;
    packageEntry.m_u64LatestVersion = version.m_u64Version;
    const std::string strVersionJson =
        dumpJson(versionToJson(version, packageEntry.m_u64LatestVersion));
    // episode 更新：发布版本推进，草稿与租约清空，已提交的草稿不再保留。
    episode.m_u64PublishedVersion = version.m_u64Version;
    episode.m_u64DraftRevision = episode.m_u64DraftRevision + 1;
    episode.m_strDraftJson.clear();
    episode.m_strLeaseUserId.clear();
    episode.m_strLeaseTokenDigest.clear();
    episode.i64LeaseExpiresMs = 0;
    // 记录提交的标注者，审核记录的“上一次提交者”取它。
    episode.m_strAnnotatorId = strAnnotatorId;
    if (bHasReview) {
        episode.m_u64ReviewSeq = reviewRecord.m_u64ReviewSeq;
    }
    // 提交 ID 取自命令（上面已校验非空）：apply 内取随机数会让各副本写下的幂等
    // 记录与返回给客户端的结果各不相同。
    Json jsResponse = {{"package_id", strPackageId},
                       {"version", version.m_u64Version},
                       {"manifest_digest", version.m_strManifestDigest},
                       {"submission_id", strSubmissionId},
                       {"published_at", *version.m_strPublishedAt}};
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyPackageVersion(strPackageId, version.m_u64Version),
        strVersionJson));
    // 推进包发布头（next_version 与 latest_version）。
    // 缺这条写回时版本记录虽已落盘，发布头仍停在旧值，后续提交会复用同一个版本号并读到
    // 陈旧的当前发布内容。
    vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), keyPackageMeta(strPackageId),
                          packageToJson(packageEntry)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex),
        encodeAnnotationEpisode(episode)));
    if (bHasReview) {
        // 审核记录与源包新版本在同一次 apply 内原子写入，不会出现事件已改而记录缺失。
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            keyAnnotationReview(strProjectId, strPackageId, u64EpisodeIndex,
                                reviewRecord.m_u64ReviewSeq),
            encodeAnnotationReview(reviewRecord)));
    }
    Json jsWorkflowCommand = jsCmd;
    jsWorkflowCommand["source_manifest_digest"] = version.m_strManifestDigest;
    // 派生输入摘要：新版本记录尚未落盘（同一批写入），由 Leader 在这里显式带给提交逻辑。
    jsWorkflowCommand["derived_digest"] = version.m_strManifestDigest;
    jsWorkflowCommand["raw_digest"] = jsCmd.value("expected_raw_digest", "");
    jsWorkflowCommand["submitted_episode"] = parseJsonStrict(episode.m_strEpisodeJson.empty() ? "{}" : episode.m_strEpisodeJson, "submitted episode");
    const std::string strWorkflowError =
        workflow::appendSubmission(*m_meta, jsWorkflowCommand, version.m_u64Version, vWrites,
                                   jsResponse);
    if (!strWorkflowError.empty()) {
        // 新版命令的激活依据在命令组装后发生变化：拒绝整次提交，不落盘已累积的写集合。
        return applyResult(false, "invalid_state", strWorkflowError, Json::object());
    }
    if (!strIdempotencyKey.empty()) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfIdempotency(), keyIdempotency(strProjectId, strIdempotencyKey),
dumpJson({{"status", 201},
                      {"response", dumpJson(jsResponse)},
                      {"fingerprint", strFingerprint},
                      {"created_at_ms", jsCmd.value("idempotency_created_at_ms", int64_t{0})},
                      {"tenant", strProjectId},
                      {"key", strIdempotencyKey}})));
    }
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("提交落盘失败");
    }
    return applyResult(true, "ok", "", jsResponse);
}
}  // namespace engine
}  // namespace sp
