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
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "common/annotation.h"
#include "common/crypto.h"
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
#include "engine/lineage.h"
#include "engine/lineage_adapters.h"
#include "engine/lineage_store.h"
#include "engine/ai_task_store.h"
#include "engine/ai_annotation_provenance.h"
#include "engine/ai_project_activation.h"

namespace sp {
namespace engine {

// engine_ai_tasks.cpp 内的窄包装：复用冻结任务上下文复核（配置/源版本/标注基准/标签
// revision），不新增或放宽共享判据。定义见 engine_ai_tasks.cpp。
bool verifyAiFrozenTaskContextForImport(MetaState &meta, const ai::AiTaskSnapshot &task,
                                        std::string &strCode, std::string &strMessage);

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

namespace {

// 命令只允许已知字段（防止未知字段混入）；必需字段在下面逐项读取并校验。
bool allowedCommandKeys(const Json &jsCmd, std::initializer_list<const char *> vAllowed) {
    if (!jsCmd.is_object()) {
        return false;
    }
    std::set<std::string> setAllowed;
    for (const char *szKey : vAllowed) {
        setAllowed.insert(szKey);
    }
    for (auto iter = jsCmd.begin(); iter != jsCmd.end(); ++iter) {
        if (setAllowed.find(iter.key()) == setAllowed.end()) {
            return false;
        }
    }
    return true;
}

bool readUint64Field(const Json &jsObject, const char *szKey, uint64_t &u64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_number_integer() || iter->is_number_float()) {
        return false;
    }
    if (iter->is_number_unsigned()) {
        u64Out = iter->get<uint64_t>();
        return true;
    }
    const int64_t i64Value = iter->get<int64_t>();
    if (i64Value < 0) {
        return false;
    }
    u64Out = static_cast<uint64_t>(i64Value);
    return true;
}

// 版本记录里的 `previews/index.json` 条目 Blob ID；缺失返回空串。
std::string previewIndexBlobIdOfVersion(const VersionStore &version) {
    if (!version.m_optManifest.has_value() || !version.m_optManifest->is_object()) {
        return std::string();
    }
    const auto iterEntries = version.m_optManifest->find("entries");
    if (iterEntries == version.m_optManifest->end() || !iterEntries->is_array()) {
        return std::string();
    }
    for (const Json &jsEntry : *iterEntries) {
        if (stringOrEmpty(jsEntry, "path") == "previews/index.json") {
            return stringOrEmpty(jsEntry, "blob_id");
        }
    }
    return std::string();
}

// apply 侧只按元数据复核对象身份/提交态/摘要，不读取 Blob 正文。
bool metadataObjectMatches(MetaState &meta, const std::string &strProjectId,
                           const std::string &strBlobId, const std::string &strExpectedSha,
                           std::string &strError) {
    if (strBlobId.empty()) {
        strError = "预览引用缺少 Blob ID";
        return false;
    }
    const auto optObject = meta.getObject(strBlobId);
    if (!optObject.has_value()) {
        strError = "预览引用的 Blob 不存在";
        return false;
    }
    if (optObject->m_strTenant != strProjectId) {
        strError = "预览引用的 Blob 不属于本项目";
        return false;
    }
    if (optObject->m_eState != ObjectState::kCommitted) {
        strError = "预览引用的 Blob 未提交";
        return false;
    }
    if (optObject->m_strSha256.empty() ||
        (!strExpectedSha.empty() && optObject->m_strSha256 != strExpectedSha)) {
        strError = "预览引用的 Blob 摘要不一致";
        return false;
    }
    return true;
}

}  // namespace

std::string DistributedEngine::applyAnnotationRebindPreviewV1(const Json &jsCmd) {
    if (!allowedCommandKeys(jsCmd,
                            {"op", "cv", "request_authorization", "project_id",
                             "package_id", "preview_package_id",
                             "expected_preview_version", "preview_version",
                             "expected_index_blob_id", "new_index_blob_id",
                             "expected_prep_revision", "expected_raw_digest",
                             "source_package_id", "source_version", "old_manifest_digest",
                             "new_manifest_digest", "old_index_sha256", "new_index_sha256",
                             "now_ms"})) {
        return applyResult(false, "invalid_request", "预览重绑命令字段非法", Json::object());
    }
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const std::string strPackageId = stringOrEmpty(jsCmd, "package_id");
    const std::string strPreviewPackageId = stringOrEmpty(jsCmd, "preview_package_id");
    const std::string strExpectedIndexBlobId = stringOrEmpty(jsCmd, "expected_index_blob_id");
    const std::string strNewIndexBlobId = stringOrEmpty(jsCmd, "new_index_blob_id");
    const std::string strExpectedRawDigest = stringOrEmpty(jsCmd, "expected_raw_digest");
    const std::string strSourcePackageId = stringOrEmpty(jsCmd, "source_package_id");
    const std::string strOldManifestDigest = stringOrEmpty(jsCmd, "old_manifest_digest");
    const std::string strNewManifestDigest = stringOrEmpty(jsCmd, "new_manifest_digest");
    const std::string strOldIndexSha256 = stringOrEmpty(jsCmd, "old_index_sha256");
    const std::string strNewIndexSha256 = stringOrEmpty(jsCmd, "new_index_sha256");
    uint64_t u64ExpectedPreviewVersion = 0;
    uint64_t u64PreviewVersion = 0;
    uint64_t u64ExpectedPrepRevision = 0;
    uint64_t u64SourceVersion = 0;
    uint64_t u64NowMs = 0;
    if (!readUint64Field(jsCmd, "expected_preview_version", u64ExpectedPreviewVersion) ||
        !readUint64Field(jsCmd, "preview_version", u64PreviewVersion) ||
        !readUint64Field(jsCmd, "expected_prep_revision", u64ExpectedPrepRevision) ||
        !readUint64Field(jsCmd, "source_version", u64SourceVersion) ||
        !readUint64Field(jsCmd, "now_ms", u64NowMs) ||
        u64NowMs > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
        strProjectId.empty() || strPackageId.empty() || strPreviewPackageId.empty() ||
        strExpectedIndexBlobId.empty() || strNewIndexBlobId.empty() ||
        strExpectedRawDigest.empty() || strSourcePackageId.empty() ||
        strOldManifestDigest.empty() || strNewManifestDigest.empty() ||
        strOldIndexSha256.empty() || strNewIndexSha256.empty()) {
        return applyResult(false, "invalid_request", "预览重绑命令字段非法", Json::object());
    }
    if (u64ExpectedPreviewVersion == 0 || u64PreviewVersion != u64ExpectedPreviewVersion + 1 ||
        u64PreviewVersion > static_cast<uint64_t>(nMaxPackageVersion) ||
        u64SourceVersion == 0 || !isHexSha256(strExpectedRawDigest) ||
        !isHexSha256(strOldManifestDigest) || !isHexSha256(strNewManifestDigest) ||
        !isHexSha256(strOldIndexSha256) || !isHexSha256(strNewIndexSha256)) {
        return applyResult(false, "invalid_request", "预览重绑命令值非法", Json::object());
    }
    const int64_t i64NowMs = static_cast<int64_t>(u64NowMs);
    // 1) 工作区 CAS：必须仍是 READY，且旧预览三元组/来源/raw 指纹与 prep_revision 全部匹配。
    const auto optWorkspaceRaw =
        m_meta->getGeneric(MetaState::cfMeta(), keyAnnotationWorkspace(strProjectId, strPackageId));
    if (!optWorkspaceRaw.has_value()) {
        return applyResult(false, "not_found", "标注工作区不存在", Json::object());
    }
    const auto optWorkspace = decodeAnnotationWorkspace(*optWorkspaceRaw);
    if (!optWorkspace.has_value()) {
        return applyResult(false, "invalid_state", "标注工作区记录不可解析", Json::object());
    }
    const AnnotationWorkspaceRecord &workspace = *optWorkspace;
    if (workspace.m_strPrepState != "READY" ||
        workspace.m_strPreviewPackageId != strPreviewPackageId ||
        workspace.m_u64PreviewVersion != u64ExpectedPreviewVersion ||
        workspace.m_strIndexBlobId != strExpectedIndexBlobId ||
        workspace.m_u64PrepRevision != u64ExpectedPrepRevision ||
        workspace.m_strRawDigest != strExpectedRawDigest ||
        workspace.m_u64SourceVersion != u64SourceVersion ||
        workspace.m_strPackageId != strPackageId) {
        return applyResult(false, "preview_rebind_conflict",
                           "工作区预览身份或修订号已变化", Json::object());
    }
    // 2) 源包与预览包必须同项目；预览版本必须仍是同包的下一个 PUBLISHED 版本。
    const auto optSourcePackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optSourcePackage.has_value() ||
        packageFromJson(*optSourcePackage).m_strProjectId != strProjectId) {
        return applyResult(false, "not_found", "源数据包不存在", Json::object());
    }
    const auto optPreviewPackage = readPackageMetaStrict(*m_meta, strPreviewPackageId);
    if (!optPreviewPackage.has_value() ||
        packageFromJson(*optPreviewPackage).m_strProjectId != strProjectId) {
        return applyResult(false, "not_found", "预览包不存在", Json::object());
    }
    const auto optOldRaw =
        m_meta->getPackageVersion(strPreviewPackageId, u64ExpectedPreviewVersion);
    const auto optNewRaw = m_meta->getPackageVersion(strPreviewPackageId, u64PreviewVersion);
    if (!optOldRaw.has_value() || !optNewRaw.has_value()) {
        return applyResult(false, "not_found", "预览版本不存在", Json::object());
    }
    const VersionStore oldVersion = versionFromJson(*optOldRaw);
    const VersionStore newVersion = versionFromJson(*optNewRaw);
    const auto fnSourceMatches = [&](const VersionStore &version) {
        return version.m_optSource.has_value() && version.m_optSource->is_object() &&
               stringOrEmpty(*version.m_optSource, "package_id") == strSourcePackageId &&
               (*version.m_optSource).value("version", uint64_t{0}) == u64SourceVersion;
    };
    if (oldVersion.m_strPackageId != strPreviewPackageId ||
        oldVersion.m_u64Version != u64ExpectedPreviewVersion ||
        oldVersion.m_strState != "PUBLISHED" || oldVersion.m_strDeletedAt.has_value() ||
        oldVersion.m_strManifestDigest != strOldManifestDigest ||
        !oldVersion.m_optManifest.has_value() || !fnSourceMatches(oldVersion) ||
        newVersion.m_strPackageId != strPreviewPackageId ||
        newVersion.m_u64Version != u64PreviewVersion || newVersion.m_strState != "PUBLISHED" ||
        newVersion.m_strDeletedAt.has_value() ||
        newVersion.m_strManifestDigest != strNewManifestDigest ||
        !newVersion.m_optManifest.has_value() || !fnSourceMatches(newVersion) ||
        strSourcePackageId != strPackageId) {
        return applyResult(false, "preview_rebind_conflict", "预览版本元数据不符合重绑条件",
                           Json::object());
    }
    // 3) 索引 Blob 必须与两个版本的 Manifest 一一绑定；对象摘要/提交态只查元数据。
    if (previewIndexBlobIdOfVersion(oldVersion) != strExpectedIndexBlobId ||
        previewIndexBlobIdOfVersion(newVersion) != strNewIndexBlobId) {
        return applyResult(false, "preview_rebind_conflict", "预览索引 Blob 与 Manifest 不绑定",
                           Json::object());
    }
    std::string strObjectError;
    if (!metadataObjectMatches(*m_meta, strProjectId, strExpectedIndexBlobId,
                               strOldIndexSha256, strObjectError) ||
        !metadataObjectMatches(*m_meta, strProjectId, strNewIndexBlobId, strNewIndexSha256,
                               strObjectError)) {
        return applyResult(false, "preview_rebind_conflict", strObjectError, Json::object());
    }
    // 4) 新版本引用的每个相机视频对象都必须已提交且属于本项目（不读取正文）。
    const auto iterEntries = newVersion.m_optManifest->find("entries");
    if (iterEntries == newVersion.m_optManifest->end() || !iterEntries->is_array()) {
        return applyResult(false, "invalid_manifest", "预览 Manifest 缺少 entries",
                           Json::object());
    }
    for (const Json &jsEntry : *iterEntries) {
        const std::string strPath = stringOrEmpty(jsEntry, "path");
        const std::string strRole = stringOrEmpty(jsEntry, "role");
        if (strRole != "auxiliary" || strPath.rfind("previews/episodes/", 0) != 0 ||
            !strPath.ends_with(".mp4")) {
            continue;
        }
        const std::string strEntrySha = stringOrEmpty(jsEntry, "sha256");
        if (!metadataObjectMatches(*m_meta, strProjectId, stringOrEmpty(jsEntry, "blob_id"),
                                   strEntrySha, strObjectError)) {
            return applyResult(false, "preview_rebind_conflict", strObjectError,
                               Json::object());
        }
    }
    // 5) 只克隆工作区并覆盖预览身份/更新时间/修订号；来源、raw、任务与其它字段原样保留。
    AnnotationWorkspaceRecord updated = workspace;
    if (workspace.m_u64PrepRevision == std::numeric_limits<uint64_t>::max()) {
        return applyResult(false, "invalid_state", "工作区修订号已耗尽", Json::object());
    }
    updated.m_strPreviewPackageId = strPreviewPackageId;
    updated.m_u64PreviewVersion = u64PreviewVersion;
    updated.m_strIndexBlobId = strNewIndexBlobId;
    updated.i64UpdatedAtMs = i64NowMs;
    updated.m_u64PrepRevision = workspace.m_u64PrepRevision + 1;
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        keyAnnotationWorkspace(strProjectId, strPackageId),
                                        encodeAnnotationWorkspace(updated)));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("预览重绑落盘失败");
    }
    return applyResult(true, "ok", "",
                       Json{{"state", "READY"},
                            {"preview_package_id", updated.m_strPreviewPackageId},
                            {"preview_version", updated.m_u64PreviewVersion},
                            {"index_blob_id", updated.m_strIndexBlobId},
                            {"prep_revision", updated.m_u64PrepRevision},
                            {"updated_at_ms", updated.i64UpdatedAtMs}});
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
    // 含 AI 来源的草稿只能经 cv30 的专用路径演进。当前版本尚未实现普通 PUT/撤销/正式提交
    // 的来源回写，允许旧路径覆盖会丢失 ai_sources（且无法把人工改动与来源对齐），因此
    // 只对**受影响的草稿** fail-closed；无来源的既有草稿保存路径保持不变。
    if (!current.m_strAiSourcesJson.empty()) {
        return applyResult(false, "ai_provenance_required",
                           "该草稿含 AI 来源，当前版本不支持普通草稿保存", Json::object());
    }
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

// AI 幂等/身份字段的严格读取：避免 `Json::value` 在类型不符时抛异常把 apply 变成
// fail-stop；任何缺失/类型错误都按 invalid_request 拒绝，不给畸形命令留旁路。
namespace {
bool readAiImportString(const Json &jsCommand, const char *szKey, std::string &strOut) {
    const auto iter = jsCommand.find(szKey);
    if (iter == jsCommand.end() || !iter->is_string()) return false;
    strOut = iter->get<std::string>();
    return true;
}
bool readAiImportU64(const Json &jsCommand, const char *szKey, uint64_t &u64Out) {
    const auto iter = jsCommand.find(szKey);
    if (iter == jsCommand.end()) return false;
    if (iter->is_number_unsigned()) {
        u64Out = iter->get<uint64_t>();
        return true;
    }
    if (iter->is_number_integer()) {
        const int64_t i64Value = iter->get<int64_t>();
        if (i64Value < 0) return false;
        u64Out = static_cast<uint64_t>(i64Value);
        return true;
    }
    return false;
}
bool readAiImportI64(const Json &jsCommand, const char *szKey, int64_t &i64Out) {
    const auto iter = jsCommand.find(szKey);
    if (iter == jsCommand.end()) return false;
    if (iter->is_number_integer()) {
        i64Out = iter->get<int64_t>();
        return true;
    }
    if (iter->is_number_unsigned()) {
        const uint64_t u64Value = iter->get<uint64_t>();
        if (u64Value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return false;
        i64Out = static_cast<int64_t>(u64Value);
        return true;
    }
    return false;
}
// 候选 note 是否含非空白字符：只按 ASCII 空白裁剪，与 AI 结果校验保持同一口径。
bool hasNonBlankNoteText(const std::string &strValue) {
    for (const char cChar : strValue) {
        switch (cChar) {
            case ' ':
            case '\t':
            case '\n':
            case '\r':
            case '\f':
            case '\v':
                continue;
            default:
                return true;
        }
    }
    return false;
}
}  // namespace

namespace {
// 复核来源冻结基准仍是当前提交基准：标签 revision 与当前流程的 submission/annotation
// digest。不读取短生命周期 AI 任务/结果，因此在任务 TTL 后仍可保存/读取。
bool aiSourceBaselineMatchesCurrent(MetaState &meta, const std::string &strProjectId,
                                    const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                    const Json &jsBaseline, std::string &strCode,
                                    std::string &strMessage, bool *pbLabelRevisionDrift) {
    if (pbLabelRevisionDrift != nullptr) *pbLabelRevisionDrift = false;
    const auto optLabels =
        meta.getGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProjectId));
    if (!optLabels.has_value()) {
        strCode = "ai_stale";
        strMessage = "标签集不存在";
        return false;
    }
    const auto optLabelSet = decodeAnnotationLabels(*optLabels);
    if (!optLabelSet.has_value()) {
        strCode = "database_unavailable";
        strMessage = "标签集记录损坏";
        return false;
    }
    uint64_t u64LabelRevision = 0;
    if (!readAiImportU64(jsBaseline, "label_revision", u64LabelRevision)) {
        strCode = "ai_provenance_invalid_source";
        strMessage = "baseline_target.label_revision 非法";
        return false;
    }
    if (u64LabelRevision != optLabelSet->m_u64Revision) {
        strCode = "ai_stale";
        strMessage = "标签 revision 已变化";
        if (pbLabelRevisionDrift != nullptr) *pbLabelRevisionDrift = true;
        return false;
    }
    const auto iterSubmission = jsBaseline.find("base_submission_id");
    const auto iterDigest = jsBaseline.find("base_annotation_digest");    if (iterSubmission == jsBaseline.end() || iterDigest == jsBaseline.end()) {
        strCode = "ai_provenance_invalid_source";
        strMessage = "baseline_target 缺少提交基准";
        return false;
    }
    Json jsFlow;
    try {
        jsFlow = workflow::read(meta, workflow::key(strProjectId, strPackageId, u64EpisodeIndex));
    } catch (const std::exception &) {
        strCode = "database_unavailable";
        strMessage = "标注流转记录损坏";
        return false;
    }
    const std::string strFlowSubmission = jsFlow.value("submission_id", std::string());
    const std::string strFlowDigest = jsFlow.value("annotation_digest", std::string());
    if (iterSubmission->is_null()) {
        if (!strFlowSubmission.empty()) {
            strCode = "ai_stale";
            strMessage = "任务无基准但当前已有正式提交";
            return false;
        }
        return true;
    }
    if (!iterSubmission->is_string() || !iterDigest->is_string()) {
        strCode = "ai_provenance_invalid_source";
        strMessage = "baseline_target 提交基准类型非法";
        return false;
    }
    if (iterSubmission->get<std::string>() != strFlowSubmission ||
        iterDigest->get<std::string>() != strFlowDigest) {
        strCode = "ai_stale";
        strMessage = "标注基准已变化";
        return false;
    }
    return true;
}

/** 读当前项目标签 revision；标签集缺失或损坏时返回 false。 */
bool currentAnnotationLabelRevision(MetaState &meta, const std::string &strProjectId,
                                    uint64_t &u64Out) {
    const auto optLabels =
        meta.getGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProjectId));
    if (!optLabels.has_value()) return false;
    const auto optLabelSet = decodeAnnotationLabels(*optLabels);
    if (!optLabelSet.has_value()) return false;
    u64Out = optLabelSet->m_u64Revision;
    return true;
}

/** 读当前项目启用标签 ID 集合；标签集缺失或损坏时返回 false。 */
bool currentActiveAnnotationLabelIds(MetaState &meta, const std::string &strProjectId,
                                     std::set<std::string> &setOut) {
    const auto optLabels =
        meta.getGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProjectId));
    if (!optLabels.has_value()) return false;
    const auto optLabelSet = decodeAnnotationLabels(*optLabels);
    if (!optLabelSet.has_value()) return false;
    setOut.clear();
    for (const AnnotationLabel &label : optLabelSet->m_vLabels) {
        if (label.m_bActive) setOut.insert(label.m_strLabelId);
    }
    return true;
}
}  // namespace

// 供 Leader 提交预检复用同一基准判据（定义在本 TU 的匿名 helper）：不读取 AI 任务，
// 只比较当前标签 revision 与流程 submission/digest。
bool aiSourceBaselineMatchesCurrentForSubmit(MetaState &meta, const std::string &strProjectId,
                                             const std::string &strPackageId,
                                             uint64_t u64EpisodeIndex,
                                             const Json &jsBaseline, std::string &strCode,
                                             std::string &strMessage) {
    return aiSourceBaselineMatchesCurrent(meta, strProjectId, strPackageId, u64EpisodeIndex,
                                          jsBaseline, strCode, strMessage, nullptr);
}

namespace {
// cv33 生产导入：apply 重新评估当前批准与同一任务持久绑定，先于幂等回放与任何草稿写。
// 不读取客户端自报批准，也不回退到旧全局门/测试夹具。
bool aiProductionImportBindingValid(MetaState &meta, const std::string &strProjectId,
                                    const std::string &strTaskId, int64_t i64NowMs,
                                    std::string &strCode, std::string &strMessage) {
    if (i64NowMs <= 0) {
        strCode = "ai_disabled";
        strMessage = "缺少可信服务端时间";
        return false;
    }
    const ai::AiProjectActivationEvaluation evaluation =
        ai::evaluateProjectAiActivation(meta, strProjectId, i64NowMs);
    if (!evaluation.m_bAllowed) {
        strCode = "ai_disabled";
        strMessage = "项目生产 AI 外发未批准";
        return false;
    }
    const auto optBinding = meta.getGeneric(
        MetaState::cfMeta(),
        "ai/task-prod/" + encodeSegment(strProjectId) + "/" + strTaskId);
    if (!optBinding.has_value()) {
        strCode = "ai_disabled";
        strMessage = "任务缺少生产批准绑定";
        return false;
    }
    try {
        const Json jsBinding = parseJsonStrict(*optBinding, "ai production binding");
        if (!jsBinding.is_object() ||
            jsBinding.value("schema", std::string()) !=
                "sp_ai_production_task_binding_v1" ||
            jsBinding.value("project_id", std::string()) != strProjectId ||
            jsBinding.value("task_id", std::string()) != strTaskId ||
            jsBinding.value("policy_digest", std::string()) != evaluation.m_strPolicyDigest ||
            jsBinding.value("authorization_generation", std::string()) !=
                evaluation.m_record.m_strAuthorizationGeneration) {
            strCode = "ai_stale";
            strMessage = "任务批准策略或授权代际已变化";
            return false;
        }
    } catch (const std::exception &) {
        strCode = "ai_disabled";
        strMessage = "任务生产批准绑定损坏";
        return false;
    }
    return true;
}
}  // namespace

// AI 候选写入草稿的 apply（cv30，`ai_annotation_import_v1`）。
//
// 关键不变量：
//   - 只读复制状态：任务/窗口/成功结果由 MetaState 的 AI store 读取；候选事件、确定性
//     event_id、来源快照都由服务端从**已持久化成功结果**解析，不接受客户端自带事件正文。
//   - 同批写入：草稿事件、草稿级 ai_sources 与幂等记录在同一次 applyBatch 落盘；任一失败
//     整批不写（包括不递增 draft_revision）。
//   - 只追加：不替换既有事件；同 suggestion 同内容重放返回既有映射，异内容整批冲突。
//   - 含来源的草稿随后被普通 PUT/submit 拒绝（见 applyPutAnnotationDraft /
//     applySubmitAnnotationEpisode），避免旧路径覆盖或清空来源。
std::string DistributedEngine::applyAiAnnotationImport(const Json &jsCmd) {
    std::string strProjectId;
    std::string strPackageId;
    std::string strLeaseDigest;
    std::string strTaskId;
    std::string strActorId;
    std::string strSessionDigest;
    uint64_t u64EpisodeIndex = 0;
    uint64_t u64ExpectedRevision = 0;
    uint64_t u64MaxEvents = 0;
    uint64_t u64MaxNoteBytes = 0;
    uint64_t u64MaxDraftBytes = 0;
    uint64_t u64DurationUs = 0;
    int64_t i64Now = 0;
    if (!readAiImportString(jsCmd, "project_id", strProjectId) ||
        !readAiImportString(jsCmd, "package_id", strPackageId) ||
        !readAiImportU64(jsCmd, "episode_index", u64EpisodeIndex) ||
        !readAiImportString(jsCmd, "lease_digest", strLeaseDigest) ||
        !readAiImportU64(jsCmd, "expected_revision", u64ExpectedRevision) ||
        !readAiImportString(jsCmd, "task_id", strTaskId) ||
        !readAiImportI64(jsCmd, "now_ms", i64Now) ||
        !readAiImportU64(jsCmd, "max_events", u64MaxEvents) ||
        !readAiImportU64(jsCmd, "max_note_bytes", u64MaxNoteBytes) ||
        !readAiImportU64(jsCmd, "max_draft_bytes", u64MaxDraftBytes) ||
        !readAiImportU64(jsCmd, "episode_duration_us", u64DurationUs) ||
        !readAiImportString(jsCmd, "actor_id", strActorId) ||
        !readAiImportString(jsCmd, "session_digest", strSessionDigest)) {
        return applyResult(false, "invalid_request", "AI 导入字段缺失或类型非法",
                           Json::object());
    }
    if (strProjectId.empty() || strPackageId.empty() || !ai::isAiStoreId(strTaskId) ||
        !ai::isAiStoreDigest(strLeaseDigest) || i64Now <= 0 || u64MaxEvents == 0 ||
        u64MaxNoteBytes == 0 || u64MaxDraftBytes == 0 || strActorId.empty() ||
        strSessionDigest.empty()) {
        return applyResult(false, "invalid_request", "AI 导入身份或限额字段非法",
                           Json::object());
    }
    const bool bProductionImport =
        stringOrEmpty(jsCmd, "op") == "ai_annotation_import_prod_v1";
    if (bProductionImport) {
        std::string strBindingCode;
        std::string strBindingMessage;
        if (!aiProductionImportBindingValid(*m_meta, strProjectId, strTaskId, i64Now,
                                            strBindingCode, strBindingMessage)) {
            return applyResult(false, strBindingCode, strBindingMessage, Json::object());
        }
    }
    const auto iterSuggestions = jsCmd.find("suggestion_ids");
    if (iterSuggestions == jsCmd.end() || !iterSuggestions->is_array() ||
        iterSuggestions->empty() || iterSuggestions->size() > 100) {
        return applyResult(false, "invalid_request", "suggestion_ids 必须为 1..100 条",
                           Json::object());
    }
    std::vector<std::string> vSuggestionIds;
    std::set<std::string> setSuggestionIds;
    for (const Json &jsId : *iterSuggestions) {
        if (!jsId.is_string()) {
            return applyResult(false, "invalid_request", "suggestion_id 必须是字符串",
                               Json::object());
        }
        const std::string strId = jsId.get<std::string>();
        if (!ai::isAiStoreId(strId) || !setSuggestionIds.insert(strId).second) {
            return applyResult(false, "invalid_request",
                               "suggestion_id 必须是唯一 32 位小写十六进制", Json::object());
        }
        vSuggestionIds.push_back(strId);
    }
    const auto optEpisode = m_meta->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex));
    if (!optEpisode.has_value()) {
        return applyResult(false, "lease_conflict", "尚未领取该 episode", Json::object());
    }
    const auto optEpisodeRecord = decodeAnnotationEpisode(*optEpisode);
    if (!optEpisodeRecord.has_value()) {
        return applyStorageFailureResult("标注草稿记录损坏");
    }
    AnnotationEpisodeRecord episode = *optEpisodeRecord;
    // 必须是一份当前、标注用途、未过期的租约；令牌摘要精确匹配，操作者必须是租约持有者。
    // 到期时刻必须为正值且严格晚于命令时间：0/负值不再被当成“无到期”。
    if (episode.m_strLeaseTokenDigest != strLeaseDigest ||
        episode.m_strLeasePurpose != "annotation" || episode.i64LeaseExpiresMs <= i64Now ||
        episode.m_strLeaseUserId != strActorId) {
        return applyResult(false, "lease_conflict",
                           "租约已过期、用途/持有者不符或被接管", Json::object());
    }
    // 不论工作流开关是否启用，都按可信会话复核 annotation.edit：导入会新增草稿事实，
    // 不能因为旧流程未开启就跳过撤权竞态检查。
    if (!workflowActorAllowed(strProjectId, strActorId, strSessionDigest, "annotation.edit",
                              i64Now)) {
        return applyResult(false, "forbidden", "标注权限或登录已改变", Json::object());
    }
    // 幂等回放只允许在当前租约/操作者复核之后进行；响应含完整草稿，不能先于鉴权返回。
    // 同 key 异正文仍冲突；同 key 同正文且当前租约/身份仍有效时回放原事实，不因原始
    // 请求的 expected_revision 已前进而误判 draft_conflict。
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一幂等键的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    if (workflow::enabled(*m_meta)) {
        const Json jsFlow =
            workflow::read(*m_meta, workflow::key(strProjectId, strPackageId, u64EpisodeIndex));
        const std::string strState = jsFlow.value("state", "UNSUBMITTED");
        if (strState != "UNSUBMITTED" && strState != "RETURNED" && strState != "APPROVED") {
            return applyResult(false, "invalid_state", "当前阶段不能修改标注", Json::object());
        }
    }
    if (episode.m_u64DraftRevision != u64ExpectedRevision) {
        return applyResult(false, "draft_conflict", "草稿修订号不一致", Json::object());
    }

    // 从复制状态解析权威任务/窗口/成功结果。
    ai::MetaStateAiTaskStoreIo io(*m_meta);
    const ai::AiTaskReadResult taskRead = ai::getAiTask(io, strProjectId, strTaskId);
    if (!taskRead.m_bOk) {
        return applyStorageFailureResult("AI 任务读取失败");
    }
    if (!taskRead.m_bFound) {
        return applyResult(false, "not_found", "AI 任务不存在", Json::object());
    }
    const ai::AiTaskSnapshot &task = taskRead.m_task;
    if (task.m_eKind != ai::AiTaskKind::kAnnotationCandidate ||
        (task.m_eState != ai::AiTaskState::kRunning &&
         task.m_eState != ai::AiTaskState::kSucceeded)) {
        return applyResult(false, "ai_invalid_state", "任务不是可导入的标注候选",
                           Json::object());
    }
    if (task.m_source.m_strPackageId != strPackageId ||
        task.m_strEpisodeId != std::to_string(u64EpisodeIndex)) {
        return applyResult(false, "ai_stale", "任务来源包或集与请求不符", Json::object());
    }
    const ai::AiWindowReadResult windowRead =
        ai::getAiWindow(io, strProjectId, strTaskId, task.m_strWindowId);
    if (!windowRead.m_bOk) {
        return applyStorageFailureResult("AI 窗口读取失败");
    }
    if (!windowRead.m_bFound ||
        windowRead.m_window.m_eState != ai::AiWindowState::kSucceeded) {
        return applyResult(false, "ai_invalid_state", "任务窗口尚无成功结果", Json::object());
    }
    const ai::AiWindowResultRead resultRead =
        ai::getAiWindowResult(io, strProjectId, strTaskId, task.m_strWindowId);
    if (!resultRead.m_bOk) {
        return applyStorageFailureResult("AI 成功结果读取失败");
    }
    if (!resultRead.m_bFound || !resultRead.m_result.m_jsProjection.is_array()) {
        return applyResult(false, "ai_invalid_state", "任务成功结果不可用", Json::object());
    }
    const ai::AiWindowStoredResult &storedResult = resultRead.m_result;
    if (storedResult.m_strProjectId != strProjectId ||
        storedResult.m_strTaskId != strTaskId ||
        storedResult.m_strWindowId != task.m_strWindowId ||
        !ai::isAiStoreDigest(storedResult.m_strResultDigest)) {
        return applyResult(false, "ai_invalid_state", "成功结果身份不一致", Json::object());
    }
    // 与 aiGetTaskResult 共用同一套冻结上下文判据：配置 revision/digest、源固定版本、
    // 标注基准流转、标签 revision。任一不满足即 ai_stale（读取失败另报 503）。
    std::string strContextCode;
    std::string strContextMessage;
    if (!verifyAiFrozenTaskContextForImport(*m_meta, task, strContextCode, strContextMessage)) {
        if (strContextCode == "database_unavailable") {
            return applyStorageFailureResult(strContextMessage);
        }
        return applyResult(false, "ai_stale", strContextMessage, Json::object());
    }
    // 冻结描述符存在时额外核对输入映射指纹仍与当前工作区一致；旧任务没有描述符则跳过
    // （不重建/不补造）。
    if (task.m_optFrozenDescriptor.has_value()) {
        const ai::AiFrozenExecutionDescriptor &descriptor = *task.m_optFrozenDescriptor;
        const auto optWorkspace =
            m_meta->getGeneric(MetaState::cfMeta(),
                               keyAnnotationWorkspace(strProjectId, strPackageId));
        if (!optWorkspace.has_value()) {
            return applyResult(false, "ai_stale", "标注工作区不存在", Json::object());
        }
        const auto optWorkspaceRecord = decodeAnnotationWorkspace(*optWorkspace);
        if (!optWorkspaceRecord.has_value()) {
            return applyStorageFailureResult("标注工作区记录损坏");
        }
        if (descriptor.m_strWorkspaceRawDigest.empty() ||
            optWorkspaceRecord->m_strRawDigest != descriptor.m_strWorkspaceRawDigest) {
            return applyResult(false, "ai_stale", "输入映射已变化", Json::object());
        }
    }
    // 当前标签：revision 已由冻结上下文判据锁定；这里再确认引用标签仍存在且启用。
    const auto optLabels =
        m_meta->getGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProjectId));
    if (!optLabels.has_value()) {
        return applyResult(false, "ai_stale", "标签集不存在", Json::object());
    }
    const auto optLabelSet = decodeAnnotationLabels(*optLabels);
    if (!optLabelSet.has_value()) {
        return applyStorageFailureResult("标签集记录损坏");
    }
    std::map<std::string, std::string> mapActiveLabelNames;
    for (const AnnotationLabel &label : optLabelSet->m_vLabels) {
        if (label.m_bActive) mapActiveLabelNames[label.m_strLabelId] = label.m_strName;
    }

    // 现有草稿事件与来源。
    Json jsEvents = Json::array();
    if (!episode.m_strDraftJson.empty()) {
        try {
            jsEvents = parseJsonStrict(episode.m_strDraftJson, "草稿");
        } catch (const std::exception &) {
            return applyStorageFailureResult("草稿记录损坏");
        }
        if (!jsEvents.is_array()) {
            return applyStorageFailureResult("草稿记录不是数组");
        }
    }
    Json jsSources = Json::array();
    if (!episode.m_strAiSourcesJson.empty()) {
        try {
            jsSources = parseJsonStrict(episode.m_strAiSourcesJson, "AI 来源");
        } catch (const std::exception &) {
            return applyStorageFailureResult("AI 来源记录损坏");
        }
        if (!jsSources.is_array()) {
            return applyStorageFailureResult("AI 来源记录不是数组");
        }
    }
    std::map<std::string, std::size_t> mapSourceByEvent;
    std::map<std::string, std::size_t> mapSourceBySuggestion;
    for (std::size_t nIndex = 0; nIndex < jsSources.size(); ++nIndex) {
        const Json &jsSource = jsSources[nIndex];
        if (!jsSource.is_object()) {
            return applyStorageFailureResult("AI 来源条目损坏");
        }
        const std::string strEvent = stringOrEmpty(jsSource, "event_id");
        const std::string strSuggestion = stringOrEmpty(jsSource, "suggestion_id");
        if (strEvent.empty() || strSuggestion.empty()) {
            return applyStorageFailureResult("AI 来源条目缺少身份");
        }
        mapSourceByEvent[strEvent] = nIndex;
        mapSourceBySuggestion[strSuggestion] = nIndex;
    }
    std::map<std::string, std::size_t> mapEventIndex;
    for (std::size_t nIndex = 0; nIndex < jsEvents.size(); ++nIndex) {
        const Json &jsEvent = jsEvents[nIndex];
        if (!jsEvent.is_object()) {
            return applyStorageFailureResult("草稿事件损坏");
        }
        const std::string strEventId = stringOrEmpty(jsEvent, "event_id");
        if (strEventId.empty()) {
            return applyStorageFailureResult("草稿事件缺少 event_id");
        }
        mapEventIndex[strEventId] = nIndex;
    }
    const Json jsBaseline = {
        {"base_submission_id",
         task.m_target.m_annotation.m_optBaseSubmissionId.has_value()
             ? Json(*task.m_target.m_annotation.m_optBaseSubmissionId)
             : Json(nullptr)},
        {"base_annotation_digest",
         task.m_target.m_annotation.m_optBaseAnnotationDigest.has_value()
             ? Json(*task.m_target.m_annotation.m_optBaseAnnotationDigest)
             : Json(nullptr)},
        {"label_revision", task.m_target.m_annotation.m_u64LabelRevision}};

    Json jsImportedIds = Json::array();
    std::set<std::string> setTouchedEventIds;
    for (const std::string &strSuggestionId : vSuggestionIds) {
        const Json *pItem = nullptr;
        for (const Json &jsItem : storedResult.m_jsProjection) {
            if (jsItem.is_object() &&
                stringOrEmpty(jsItem, "suggestion_id") == strSuggestionId) {
                pItem = &jsItem;
                break;
            }
        }
        if (pItem == nullptr) {
            return applyResult(false, "ai_suggestion_not_found",
                               "候选不在成功结果的权威投影中", Json::object());
        }
        const Json &jsItem = *pItem;
        const std::string strKind = stringOrEmpty(jsItem, "kind");
        const std::string strLabelId = stringOrEmpty(jsItem, "label_id");
        if (strKind != "interval" && strKind != "point") {
            return applyResult(false, "ai_invalid_result", "候选 kind 非法", Json::object());
        }
        // 有 label_id 时必须仍是启用标签；缺省 label_id 表示 clip 标签尚未提升，
        // 由候选 note 承载标签文本。
        if (!strLabelId.empty() && !mapActiveLabelNames.contains(strLabelId)) {
            return applyResult(false, "ai_stale", "候选引用的标签已停用或不存在",
                               Json::object());
        }
        if (jsItem.value("edge_truncated", false)) {
            // 首版不提供边缘确认字段：截断候选必须人工重新生成，不能静默当作完整事件。
            return applyResult(false, "ai_edge_confirmation_required",
                               "候选边缘被截断，需人工确认后重新生成", Json::object());
        }
        const auto iterStart = jsItem.find("start_us");
        const auto iterEnd = jsItem.find("end_us");
        if (iterStart == jsItem.end() || iterEnd == jsItem.end() ||
            !iterStart->is_number_unsigned() || !iterEnd->is_number_unsigned()) {
            return applyResult(false, "ai_invalid_result", "候选缺少合法时间", Json::object());
        }
        const uint64_t u64Start = iterStart->get<uint64_t>();
        const uint64_t u64End = iterEnd->get<uint64_t>();
        if (u64Start < task.m_u64StartUs || u64End > task.m_u64EndUs ||
            (strKind == "interval" && u64Start >= u64End) ||
            (strKind == "point" && u64Start != u64End)) {
            return applyResult(false, "ai_invalid_result", "候选时间不在窗口内或形状非法",
                               Json::object());
        }
        Json jsAttrs = Json::object();
        const Json jsModelAttrs = jsItem.value("attrs", Json::object());
        if (jsModelAttrs.is_object()) {
            if (jsModelAttrs.contains("arm") && jsModelAttrs["arm"].is_string() &&
                !jsModelAttrs["arm"].get<std::string>().empty()) {
                jsAttrs["arm"] = jsModelAttrs["arm"];
            }
            if (jsModelAttrs.contains("object_id") && jsModelAttrs["object_id"].is_string() &&
                !jsModelAttrs["object_id"].get<std::string>().empty()) {
                jsAttrs["object_id"] = jsModelAttrs["object_id"];
            }
        }
        // 规范化来源快照：仅结构化事件字段，不含 rationale/证据/模型正文；沿用正式事件
        // 同一归一化（null 成员省略）。note 若存在则进入事件与摘要；有 label_id 但缺
        // note 时用该标签固化名称补齐。既无 label_id 又无非空 note 的候选拒绝。
        const bool bHasNote = jsItem.contains("note");
        std::string strNote;
        if (bHasNote) {
            const Json &jsNote = jsItem["note"];
            if (!jsNote.is_string()) {
                return applyResult(false, "ai_invalid_result", "候选 note 不是字符串",
                                   Json::object());
            }
            strNote = jsNote.get<std::string>();
        }
        if (strLabelId.empty()) {
            if (!bHasNote || !hasNonBlankNoteText(strNote)) {
                return applyResult(false, "ai_invalid_result",
                                   "候选既没有标签也没有非空 note", Json::object());
            }
        } else if (!bHasNote) {
            strNote = mapActiveLabelNames.at(strLabelId);
        }
        Json jsSourceEvent = {{"kind", strKind},
                              {"start_us", u64Start},
                              {"end_us", u64End},
                              {"attrs", jsAttrs},
                              {"note", strNote}};
        if (!strLabelId.empty()) {
            jsSourceEvent["label_id"] = strLabelId;
        }
        const std::string strEventId =
            sha256Hex(canonicalJson(Json{{"project_id", strProjectId},
                                         {"package_id", strPackageId},
                                         {"episode_id", task.m_strEpisodeId},
                                         {"suggestion_id", strSuggestionId}}))
                .substr(0, 32);
        Json jsEvent = jsSourceEvent;
        jsEvent["event_id"] = strEventId;
        const std::string strSourceDigest = jsonDigest(jsSourceEvent);
        const std::string strImportedDigest = jsonDigest(jsEvent);
        // 生产导入：只从权威投影复制紧凑证据引用（evidence_id/sha256/time_us），
        // 丢弃 provider 其它字段；必须非空且时间落在任务窗口内，便于结果过期后追溯帧。
        Json jsEvidenceRefs = Json::array();
        if (bProductionImport) {
            const Json jsRawRefs = jsItem.value("evidence_refs", Json());
            if (!jsRawRefs.is_array() || jsRawRefs.empty() || jsRawRefs.size() > 32) {
                return applyResult(false, "ai_invalid_result",
                                   "生产候选缺少有界证据引用", Json::object());
            }
            std::set<std::string> setEvidenceIds;
            for (const Json &jsRef : jsRawRefs) {
                if (!jsRef.is_object()) {
                    return applyResult(false, "ai_invalid_result", "证据引用必须是对象",
                                       Json::object());
                }
                const std::string strEvidenceId = stringOrEmpty(jsRef, "evidence_id");
                const std::string strSha256 = stringOrEmpty(jsRef, "sha256");
                if (!ai::isAiStoreId(strEvidenceId) || !ai::isAiStoreDigest(strSha256) ||
                    !setEvidenceIds.insert(strEvidenceId).second) {
                    return applyResult(false, "ai_invalid_result",
                                       "证据引用 ID/摘要非法或重复", Json::object());
                }
                Json jsCompact = {{"evidence_id", strEvidenceId}, {"sha256", strSha256}};
                if (jsRef.contains("time_us")) {
                    if (!jsRef["time_us"].is_number_unsigned()) {
                        return applyResult(false, "ai_invalid_result",
                                           "证据引用 time_us 非法", Json::object());
                    }
                    const uint64_t u64EvTime = jsRef["time_us"].get<uint64_t>();
                    if (u64EvTime < task.m_u64StartUs || u64EvTime > task.m_u64EndUs) {
                        return applyResult(false, "ai_invalid_result",
                                           "证据引用时间不在任务窗口内", Json::object());
                    }
                    jsCompact["time_us"] = u64EvTime;
                }
                jsEvidenceRefs.push_back(std::move(jsCompact));
            }
        }
        bool bEventPresent = false;
        bool bEventMatches = false;
        const auto iterEvent = mapEventIndex.find(strEventId);
        if (iterEvent != mapEventIndex.end()) {
            bEventPresent = true;
            bEventMatches = jsonDigest(jsEvents[iterEvent->second]) == strImportedDigest;
        }
        const bool bMapped = mapSourceByEvent.contains(strEventId);
        if (bEventPresent && !bEventMatches) {
            return applyResult(false, "ai_result_conflict",
                               "确定性事件 ID 与既有草稿事件内容冲突", Json::object());
        }
        if (bMapped && !bEventPresent) {
            return applyResult(false, "ai_result_conflict",
                               "既有来源映射的事件已不在草稿中", Json::object());
        }
        if (bMapped) {
            const Json &jsExisting = jsSources[mapSourceByEvent[strEventId]];
            if (stringOrEmpty(jsExisting, "suggestion_id") != strSuggestionId ||
                stringOrEmpty(jsExisting, "task_id") != strTaskId ||
                stringOrEmpty(jsExisting, "window_id") != task.m_strWindowId ||
                stringOrEmpty(jsExisting, "result_digest") != storedResult.m_strResultDigest ||
                stringOrEmpty(jsExisting, "source_event_digest") != strSourceDigest ||
                stringOrEmpty(jsExisting, "imported_event_digest") != strImportedDigest ||
                (bProductionImport &&
                 jsExisting.value("evidence_refs", Json::array()) != jsEvidenceRefs)) {
                return applyResult(false, "ai_result_conflict",
                                   "同一 suggestion 的既有来源与本次不一致", Json::object());
            }
            // 同内容重复导入：返回既有映射，不重复追加。
            if (setTouchedEventIds.insert(strEventId).second) {
                jsImportedIds.push_back(strSuggestionId);
            }
            continue;
        }
        const auto iterBySuggestion = mapSourceBySuggestion.find(strSuggestionId);
        if (iterBySuggestion != mapSourceBySuggestion.end()) {
            const std::string strMappedEvent =
                stringOrEmpty(jsSources[iterBySuggestion->second], "event_id");
            if (strMappedEvent != strEventId) {
                return applyResult(false, "ai_result_conflict",
                                   "同一 suggestion 已映射到不同事件", Json::object());
            }
        }
        // 首次写入：追加事件与来源，或对“同 event_id 同内容但尚无来源”的既有事件补映射。
        if (!bEventPresent) {
            mapEventIndex[strEventId] = jsEvents.size();
            jsEvents.push_back(jsEvent);
        }
        Json jsSourceEntry = {{"event_id", strEventId},
                              {"task_id", strTaskId},
                              {"window_id", task.m_strWindowId},
                              {"suggestion_id", strSuggestionId},
                              {"result_digest", storedResult.m_strResultDigest},
                              {"source_event", jsSourceEvent},
                              {"source_event_digest", strSourceDigest},
                              {"imported_event_digest", strImportedDigest},
                              {"import_action", "ACCEPT"},
                              {"reason", ""},
                              {"edge_confirmed", false},
                              {"baseline_target", jsBaseline}};
        if (bProductionImport) {
            jsSourceEntry["evidence_refs"] = jsEvidenceRefs;
        }
        jsSources.push_back(std::move(jsSourceEntry));
        mapSourceBySuggestion[strSuggestionId] = jsSources.size() - 1;
        if (setTouchedEventIds.insert(strEventId).second) {
            jsImportedIds.push_back(strSuggestionId);
        }
    }
    // 合并后仍受既有草稿限额约束。
    std::string strValidationError;
    if (!validateAnnotationEvents(jsEvents, u64DurationUs, static_cast<int>(u64MaxEvents),
                                  static_cast<std::size_t>(u64MaxNoteBytes),
                                  strValidationError)) {
        return applyResult(false, "ai_invalid_result", strValidationError, Json::object());
    }
    const std::string strDraftJson = dumpJson(jsEvents);
    if (strDraftJson.size() > u64MaxDraftBytes) {
        return applyResult(false, "draft_too_large", "合并后的草稿超过上限",
                           Json{{"actual_bytes", strDraftJson.size()},
                                {"limit_bytes", u64MaxDraftBytes}});
    }
    const std::string strSourcesJson = dumpJson(jsSources);
    // 来源与事件一一对应，仍给独立上界：防止未来编辑路径让来源记录无限增长。
    if (strSourcesJson.size() > u64MaxDraftBytes) {
        return applyResult(false, "draft_too_large", "AI 来源记录超过上限",
                           Json{{"actual_bytes", strSourcesJson.size()},
                                {"limit_bytes", u64MaxDraftBytes}});
    }
    episode.m_strDraftJson = strDraftJson;
    episode.m_strAiSourcesJson = strSourcesJson;
    episode.m_u64DraftRevision = episode.m_u64DraftRevision + 1;
    episode.i64DraftSavedAtMs = i64Now;
    const Json jsResponse = {{"draft_revision", episode.m_u64DraftRevision},
                             {"events", jsEvents},
                             {"ai_sources", jsSources},
                             {"imported_ids", jsImportedIds}};
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex),
        encodeAnnotationEpisode(episode)));
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(jsResponse));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("AI 导入落盘失败");
    }
    return applyResult(true, "ok", "", jsResponse);
}

// 带来源的草稿保存（cv31，`put_annotation_draft_ai`）。
//
// - 只用于已持久化 ai_sources 的草稿；非 AI 草稿继续走旧 `put_annotation_draft`。
// - 客户端只能提交事件与 closed `ai_edit_reasons`；来源由服务端读取并用纯对账器维护。
// - 与旧草稿保存相同的租约/修订/限额检查，外加无条件权限复核与基准复核。
std::string DistributedEngine::applyPutAnnotationDraftAi(const Json &jsCmd) {
    std::string strProjectId;
    std::string strPackageId;
    std::string strLeaseDigest;
    std::string strEventsJson;
    std::string strEpisodeJson;
    std::string strEditReasonsJson;
    std::string strActorId;
    std::string strSessionDigest;
    uint64_t u64EpisodeIndex = 0;
    uint64_t u64ExpectedRevision = 0;
    uint64_t u64MaxEvents = 0;
    uint64_t u64MaxNoteBytes = 0;
    uint64_t u64MaxDraftBytes = 0;
    uint64_t u64DurationUs = 0;
    int64_t i64Now = 0;
    if (!readAiImportString(jsCmd, "project_id", strProjectId) ||
        !readAiImportString(jsCmd, "package_id", strPackageId) ||
        !readAiImportU64(jsCmd, "episode_index", u64EpisodeIndex) ||
        !readAiImportString(jsCmd, "lease_digest", strLeaseDigest) ||
        !readAiImportU64(jsCmd, "expected_revision", u64ExpectedRevision) ||
        !readAiImportString(jsCmd, "events_json", strEventsJson) ||
        !readAiImportString(jsCmd, "episode_json", strEpisodeJson) ||
        !readAiImportString(jsCmd, "ai_edit_reasons_json", strEditReasonsJson) ||
        !readAiImportU64(jsCmd, "max_events", u64MaxEvents) ||
        !readAiImportU64(jsCmd, "max_note_bytes", u64MaxNoteBytes) ||
        !readAiImportU64(jsCmd, "max_draft_bytes", u64MaxDraftBytes) ||
        !readAiImportU64(jsCmd, "episode_duration_us", u64DurationUs) ||
        !readAiImportI64(jsCmd, "now_ms", i64Now) ||
        !readAiImportString(jsCmd, "actor_id", strActorId) ||
        !readAiImportString(jsCmd, "session_digest", strSessionDigest)) {
        return applyResult(false, "invalid_request", "AI 草稿保存字段缺失或类型非法",
                           Json::object());
    }
    if (strProjectId.empty() || strPackageId.empty() || !ai::isAiStoreDigest(strLeaseDigest) ||
        i64Now <= 0 || u64MaxEvents == 0 || u64MaxNoteBytes == 0 || u64MaxDraftBytes == 0 ||
        strActorId.empty() || strSessionDigest.empty()) {
        return applyResult(false, "invalid_request", "AI 草稿保存身份或限额字段非法",
                           Json::object());
    }
    const auto optEpisode = m_meta->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex));
    if (!optEpisode.has_value()) {
        return applyResult(false, "lease_conflict", "尚未领取该 episode", Json::object());
    }
    const auto optEpisodeRecord = decodeAnnotationEpisode(*optEpisode);
    if (!optEpisodeRecord.has_value()) {
        return applyStorageFailureResult("标注草稿记录损坏");
    }
    AnnotationEpisodeRecord episode = *optEpisodeRecord;
    if (episode.m_strAiSourcesJson.empty()) {
        return applyResult(false, "ai_invalid_state", "该草稿没有 AI 来源，请使用普通保存",
                           Json::object());
    }
    if (episode.m_strLeaseTokenDigest != strLeaseDigest ||
        episode.m_strLeasePurpose != "annotation" || episode.i64LeaseExpiresMs <= i64Now ||
        episode.m_strLeaseUserId != strActorId) {
        return applyResult(false, "lease_conflict",
                           "租约已过期、用途/持有者不符或被接管", Json::object());
    }
    if (!workflowActorAllowed(strProjectId, strActorId, strSessionDigest, "annotation.edit",
                              i64Now)) {
        return applyResult(false, "forbidden", "标注权限或登录已改变", Json::object());
    }
    if (workflow::enabled(*m_meta)) {
        const Json jsFlow =
            workflow::read(*m_meta, workflow::key(strProjectId, strPackageId, u64EpisodeIndex));
        const std::string strState = jsFlow.value("state", "UNSUBMITTED");
        if (strState != "UNSUBMITTED" && strState != "RETURNED" && strState != "APPROVED") {
            return applyResult(false, "invalid_state", "当前阶段不能修改标注", Json::object());
        }
    }
    if (episode.m_u64DraftRevision != u64ExpectedRevision) {
        return applyResult(false, "draft_conflict", "草稿修订号不一致", Json::object());
    }
    Json jsEvents;
    Json jsEditReasons;
    try {
        jsEvents = parseJsonStrict(strEventsJson, "草稿事件");
        jsEditReasons = strEditReasonsJson.empty() ? Json::object()
                                                   : parseJsonStrict(strEditReasonsJson,
                                                                     "AI 编辑理由");
    } catch (const std::exception &) {
        return applyResult(false, "invalid_annotation", "草稿事件或编辑理由不可解析",
                           Json::object());
    }
    if (!jsEvents.is_array()) {
        return applyResult(false, "invalid_annotation", "草稿事件必须是数组", Json::object());
    }
    std::string strValidationError;
    if (!strEpisodeJson.empty()) {
        try {
            const Json jsEpisodeRecord = parseJsonStrict(strEpisodeJson, "episode 记录");
            if (!validateAnnotationEpisode(jsEpisodeRecord, u64DurationUs, strValidationError)) {
                return applyResult(false, "invalid_annotation", strValidationError,
                                   Json::object());
            }
        } catch (const std::exception &) {
            return applyResult(false, "invalid_annotation", "episode 记录不可解析",
                               Json::object());
        }
    }
    if (!validateAnnotationEvents(jsEvents, u64DurationUs, static_cast<int>(u64MaxEvents),
                                  static_cast<std::size_t>(u64MaxNoteBytes),
                                  strValidationError)) {
        return applyResult(false, "invalid_annotation", strValidationError, Json::object());
    }
    const std::string strDraftJson = dumpJson(jsEvents);
    if (strDraftJson.size() > u64MaxDraftBytes) {
        return applyResult(false, "draft_too_large", "草稿正文超过上限", Json::object());
    }
    Json jsSources;
    try {
        jsSources = parseJsonStrict(episode.m_strAiSourcesJson, "AI 来源");
    } catch (const std::exception &) {
        return applyStorageFailureResult("AI 来源记录损坏");
    }
    if (!jsSources.is_array()) {
        return applyStorageFailureResult("AI 来源记录不是数组");
    }
    // 基准复核：只读当前标签 revision 与当前流程提交/摘要，不读模型任务。
    std::set<std::string> setDraftEventIds;
    for (const Json &jsEvent : jsEvents) {
        if (jsEvent.is_object()) {
            setDraftEventIds.insert(stringOrEmpty(jsEvent, "event_id"));
        }
    }
    // 提升片段标签会让项目标签 revision 前进：仅当本次保存为**该来源事件**提供了非空编辑
    // 理由、且该事件引用的标签仍然启用时，才把该来源冻结的标签 revision 重新对齐到当前值。
    // 提交/标注摘要基准的失配、缺少逐来源理由的漂移、以及使来源自身标签失效的变更仍然拒绝。
    std::set<std::string> setActiveLabelIds;
    bool bActiveLabelsLoaded = false;
    const auto fnActiveLabels = [&]() -> bool {
        if (bActiveLabelsLoaded) return true;
        if (!currentActiveAnnotationLabelIds(*m_meta, strProjectId, setActiveLabelIds)) {
            return false;
        }
        bActiveLabelsLoaded = true;
        return true;
    };
    for (Json &jsSource : jsSources) {
        if (!jsSource.is_object() || !jsSource.contains("baseline_target")) {
            return applyStorageFailureResult("AI 来源条目缺少基准");
        }
        // 事件已不在草稿中表示只是删除/保留墓碑；允许在基准过期后仍移除陈旧来源。
        // 同一 event_id 重新出现（撤销）仍会走基准复核，避免用陈旧来源恢复。
        if (!setDraftEventIds.contains(stringOrEmpty(jsSource, "event_id"))) {
            continue;
        }
        std::string strBaselineCode;
        std::string strBaselineMessage;
        bool bLabelRevisionDrift = false;
        if (!aiSourceBaselineMatchesCurrent(*m_meta, strProjectId, strPackageId, u64EpisodeIndex,
                                             jsSource["baseline_target"], strBaselineCode,
                                             strBaselineMessage, &bLabelRevisionDrift)) {
            if (strBaselineCode == "database_unavailable") {
                return applyStorageFailureResult(strBaselineMessage);
            }
            const std::string strSourceEventId = stringOrEmpty(jsSource, "event_id");
            const bool bHasOwnReason = jsEditReasons.is_object() &&
                jsEditReasons.contains(strSourceEventId) &&
                jsEditReasons[strSourceEventId].is_string() &&
                !jsEditReasons[strSourceEventId].get<std::string>().empty();
            std::string strEventLabelId;
            for (const Json &jsEvent : jsEvents) {
                if (jsEvent.is_object() &&
                    stringOrEmpty(jsEvent, "event_id") == strSourceEventId) {
                    strEventLabelId = stringOrEmpty(jsEvent, "label_id");
                    break;
                }
            }
            const bool bOwnLabelStillActive = strEventLabelId.empty() ||
                (fnActiveLabels() && setActiveLabelIds.count(strEventLabelId) > 0);
            uint64_t u64CurrentLabelRevision = 0;
            if (!bLabelRevisionDrift || !bHasOwnReason || !bOwnLabelStillActive ||
                !currentAnnotationLabelRevision(*m_meta, strProjectId,
                                                u64CurrentLabelRevision)) {
                return applyResult(false, strBaselineCode, strBaselineMessage, Json::object());
            }
            jsSource["baseline_target"]["label_revision"] = u64CurrentLabelRevision;
        }
    }
    const ai::AiProvenanceReconciliation reconciliation =
        ai::reconcileAiAnnotationProvenance(jsSources, jsEvents, jsEditReasons);
    if (reconciliation.m_eStatus != ai::AiProvenanceStatus::kOk) {
        Json jsDetail = Json::object();
        if (reconciliation.m_nEventIndex != ai::kAiProvenanceNoIndex) {
            jsDetail["event_index"] = reconciliation.m_nEventIndex;
        }
        if (reconciliation.m_nSourceIndex != ai::kAiProvenanceNoIndex) {
            jsDetail["source_index"] = reconciliation.m_nSourceIndex;
        }
        return applyResult(false, reconciliation.m_strCode, reconciliation.m_strMessage,
                           jsDetail);
    }
    const std::string strSourcesJson = dumpJson(reconciliation.m_jsSources);
    if (strSourcesJson.size() > u64MaxDraftBytes) {
        return applyResult(false, "draft_too_large", "AI 来源记录超过上限", Json::object());
    }
    episode.m_strDraftJson = strDraftJson;
    episode.m_strAiSourcesJson = strSourcesJson;
    if (!strEpisodeJson.empty()) {
        episode.m_strEpisodeJson = strEpisodeJson;
    }
    episode.m_u64DraftRevision = episode.m_u64DraftRevision + 1;
    episode.i64DraftSavedAtMs = i64Now;
    Json jsReviewRequired = Json::array();
    for (const auto &[strEventId, summary] : reconciliation.m_mapEvents) {
        if (summary.m_bReviewRequired) {
            jsReviewRequired.push_back(strEventId);
        }
    }
    const Json jsResponse = {{"draft_revision", episode.m_u64DraftRevision},
                             {"saved_at_ms", episode.i64DraftSavedAtMs},
                             {"events", jsEvents},
                             {"ai_sources", reconciliation.m_jsSources},
                             {"review_required_event_ids", jsReviewRequired}};
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex),
        encodeAnnotationEpisode(episode)));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("AI 草稿落盘失败");
    }
    return applyResult(true, "ok", "", jsResponse);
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
    const bool bAiSubmit = stringOrEmpty(jsCmd, "op") == cmd::kSubmitAnnotationEpisodeAi;
    Json jsAiAdoptions = Json::array();
    Json jsAiAdoptionSources = Json::object();
    std::string strAiSourcesDigest;
    std::string strAiOldDigest;
    // cv45：精确 CV45 提交必须先证明 marker 当前存在，再允许幂等回放；否则旧回执会把
    // "无 marker 的 CV45 提交"伪装成成功。低 CV 历史回执仍先回放以保持历史结果。
    // 每条路径只做一次严格 gate 读取：CV45 在回放前，低 CV 在回放后。
    const uint64_t u64SubmitCv = commandVersionOf(jsCmd);
    lineage::AtomicOutboxGateState lineageGate;
    bool bGateRead = false;
    if (u64SubmitCv >= cmd::kAtomicOutboxCommandVersion) {
        std::string strGateError;
        if (!lineage::readAtomicOutboxGate(*m_meta, lineageGate, strGateError)) {
            return applyStorageFailureResult(strGateError);
        }
        bGateRead = true;
        if (!lineageGate.m_bMarker) {
            return applyResult(false, lineage::kAtomicOutboxRequiredCode,
                               "原子 outbox 尚未激活，拒绝 cv45 标注提交",
                               Json::object());
        }
    }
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
    // 历史幂等回执已经在上方返回；走到这里的 pre-26 新命令在 marker 激活后同样必须
    // 拒绝，不能因为版本旧就绕过 producer 边界。marker 缺失时保持历史 pre-26 语义。
    if (!bGateRead) {
        std::string strGateError;
        if (!lineage::readAtomicOutboxGate(*m_meta, lineageGate, strGateError)) {
            return applyStorageFailureResult(strGateError);
        }
        bGateRead = true;
    }
    if (lineageGate.m_bMarker && u64SubmitCv < cmd::kAtomicOutboxCommandVersion) {
        return applyResult(false, lineage::kAtomicOutboxRequiredCode,
                           "原子 outbox 已激活，标注提交必须使用精确 cv45",
                           Json::object());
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
    // 含 AI 来源的草稿只能走带来源采纳事务的 cv32 提交；旧提交路径继续拦截。
    if (!episode.m_strAiSourcesJson.empty() && !bAiSubmit) {
        return applyResult(false, "ai_provenance_required",
                           "该草稿含 AI 来源，请使用带来源的正式提交", Json::object());
    }
    if (episode.m_strLeaseTokenDigest != strLeaseDigest) {
        return applyResult(false, "lease_conflict", "租约令牌不匹配", Json::object());
    }
    // 租约过期后拒绝提交；旧格式命令缺 now_ms 时无法判定，跳过该检查。
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    if (i64Now > 0 && episode.i64LeaseExpiresMs > 0 && episode.i64LeaseExpiresMs <= i64Now) {
        return applyResult(false, "lease_conflict", "租约已过期", Json::object());
    }
    if (bAiSubmit) {
        if (episode.i64LeaseExpiresMs <= i64Now) {
            return applyResult(false, "lease_conflict", "租约已过期", Json::object());
        }
        const std::string strActorId = stringOrEmpty(jsCmd, "actor_id");
        if (episode.m_strLeaseUserId != strActorId) {
            return applyResult(false, "forbidden", "操作者与租约持有者不符", Json::object());
        }
        if (!workflowActorAllowed(strProjectId, strActorId,
                                  stringOrEmpty(jsCmd, "session_digest"), "annotation.edit",
                                  i64Now)) {
            return applyResult(false, "forbidden", "标注权限或登录已改变", Json::object());
        }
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
    if (bAiSubmit) {
        if (episode.m_strAiSourcesJson.empty()) {
            return applyResult(false, "ai_invalid_state", "该草稿没有 AI 来源", Json::object());
        }
        Json jsSources;
        Json jsDraft;
        Json jsEpisodeRecord = Json::object();
        try {
            jsSources = parseJsonStrict(episode.m_strAiSourcesJson, "AI 来源");
            jsDraft = parseJsonStrict(episode.m_strDraftJson, "草稿事件");
            if (!episode.m_strEpisodeJson.empty()) {
                jsEpisodeRecord = parseJsonStrict(episode.m_strEpisodeJson, "episode 记录");
            }
        } catch (const std::exception &) {
            return applyStorageFailureResult("草稿或 AI 来源记录损坏");
        }
        if (!jsSources.is_array() || !jsDraft.is_array()) {
            return applyStorageFailureResult("草稿或 AI 来源记录形状非法");
        }
        if (jsonDigest(jsDraft) != stringOrEmpty(jsCmd, "ai_draft_digest") ||
            jsonDigest(jsSources) != stringOrEmpty(jsCmd, "ai_sources_digest")) {
            return applyResult(false, "ai_draft_conflict",
                               "草稿事件或来源在提交期间已变化", Json::object());
        }
        strAiSourcesDigest = jsonDigest(jsSources);
        for (const Json &jsSource : jsSources) {
            if (!jsSource.is_object()) continue;
            const std::string strEventId = stringOrEmpty(jsSource, "event_id");
            if (strEventId.empty()) continue;
            jsAiAdoptionSources[strEventId] =
                Json{{"task_id", stringOrEmpty(jsSource, "task_id")},
                     {"window_id", stringOrEmpty(jsSource, "window_id")},
                     {"suggestion_id", stringOrEmpty(jsSource, "suggestion_id")},
                     {"result_digest", stringOrEmpty(jsSource, "result_digest")},
                     {"baseline_target", jsSource.value("baseline_target", Json::object())},
                     {"evidence_refs", jsSource.value("evidence_refs", Json::array())}};
        }
        // 基准复核：只读当前标签 revision 与当前流程，不依赖 AI 任务是否存在。
        std::set<std::string> setDraftEventIds;
        for (const Json &jsEvent : jsDraft) {
            if (jsEvent.is_object()) {
                setDraftEventIds.insert(stringOrEmpty(jsEvent, "event_id"));
            }
        }
        for (const Json &jsSource : jsSources) {
            if (!jsSource.is_object() || !jsSource.contains("baseline_target")) {
                return applyStorageFailureResult("AI 来源条目缺少基准");
            }
            // 事件已不在草稿中表示只是删除/保留墓碑：允许在基准过期后仍移除陈旧来源。
            // 同一 event_id 重新出现（撤销）仍会走基准复核，避免用陈旧来源恢复。
            if (!setDraftEventIds.contains(stringOrEmpty(jsSource, "event_id"))) {
                continue;
            }
            std::string strBaselineCode;
            std::string strBaselineMessage;
            if (!aiSourceBaselineMatchesCurrent(*m_meta, strProjectId, strPackageId,
                                                 u64EpisodeIndex, jsSource["baseline_target"],
                                                 strBaselineCode, strBaselineMessage, nullptr)) {
                if (strBaselineCode == "database_unavailable") {
                    return applyStorageFailureResult(strBaselineMessage);
                }
                return applyResult(false, strBaselineCode, strBaselineMessage, Json::object());
            }
        }
        const ai::AiAnnotationAdoptionDerivation derivation =
            ai::deriveAiAnnotationAdoptions(jsSources, jsDraft);
        if (derivation.m_eStatus != ai::AiProvenanceStatus::kOk) {
            const std::string strCode = derivation.m_eStatus ==
                                                ai::AiProvenanceStatus::kReasonRequired
                                            ? std::string("ai_reason_required")
                                            : derivation.m_strCode;
            return applyResult(false, strCode, derivation.m_strMessage, Json::object());
        }
        Json jsDerived = Json::array();
        for (const ai::AiAnnotationAdoptionDecision &decision : derivation.m_vAdoptions) {
            jsDerived.push_back(
                Json{{"event_id", decision.m_strEventId},
                     {"source_event_digest", decision.m_strSourceEventDigest},
                     {"current_event_digest", decision.m_strCurrentEventDigest},
                     {"action", decision.m_strAction},
                     {"reason", decision.m_strReason}});
        }
        Json jsCommandAdoptions;
        try {
            jsCommandAdoptions = parseJsonStrict(
                stringOrEmpty(jsCmd, "ai_adoption_json"), "AI 采纳事实");
        } catch (const std::exception &) {
            return applyResult(false, "ai_invalid_result", "AI 采纳事实不可解析",
                               Json::object());
        }
        if (!jsCommandAdoptions.is_array() || jsCommandAdoptions != jsDerived) {
            return applyResult(false, "ai_result_conflict",
                               "AI 采纳事实与服务端派生结果不一致", Json::object());
        }
        // 发布物必须与 CAS 复核过的已保存事件一致：用同一序列化代码从状态重算 JSONL，
        // 与命令携带的 Blob 摘要/大小逐字节比对；不发布客户端替代事件。
        const auto optLabelRaw =
            m_meta->getGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProjectId));
        if (!optLabelRaw.has_value()) {
            return applyResult(false, "ai_stale", "标签集不存在", Json::object());
        }
        const auto optLabelSet = decodeAnnotationLabels(*optLabelRaw);
        if (!optLabelSet.has_value()) {
            return applyStorageFailureResult("标签集记录损坏");
        }
        std::map<std::string, std::string> mapLabelNames;
        for (const AnnotationLabel &label : optLabelSet->m_vLabels) {
            if (label.m_bActive) {
                mapLabelNames[label.m_strLabelId] = label.m_strName;
            }
        }
        std::string strExpectedJsonl;
        std::string strSerializeError;
        if (!serializeAnnotationJsonl(u64EpisodeIndex, jsEpisodeRecord, jsDraft, mapLabelNames,
                                      strExpectedJsonl, strSerializeError)) {
            return applyResult(false, "ai_invalid_result", strSerializeError, Json::object());
        }
        if (sha256Hex(strExpectedJsonl) != strNewDigest ||
            strExpectedJsonl.size() != jsCmd.value("blob_size", uint64_t{0})) {
            return applyResult(false, "ai_draft_conflict",
                               "发布物与已保存草稿/事件上下文不一致", Json::object());
        }
        jsAiAdoptions = jsDerived;
        strAiOldDigest = currentPublishedAnnotationDigest(strProjectId, strPackageId,
                                                          u64EpisodeIndex, strPath, strLegacyPath);
    }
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
    if (bAiSubmit) {
        // 采纳事实已同批落盘；草稿级来源随草稿清理，避免发布后仍把来源当未提交状态。
        episode.m_strAiSourcesJson.clear();
    }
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
    if (bAiSubmit) {
        jsResponse["ai_adoptions"] = jsAiAdoptions;
    }
    // cv26 血缘：以 apply 时的复制状态为准复核功能开关。启用时必须已有 Leader 从正式
    // JSONL 首行提取的紧凑配方；事实在此处按**实际分配**的新版本/Manifest/父版本与
    // 已核验 Blob 摘要组装，并与业务写同批进 outbox。历史 cv7/cv10 命令不进入本段。
    Json jsLineageOutbox = Json();
    if (u64SubmitCv >= cmd::kStateConsistencyCommandVersion || bAiSubmit) {
        lineage::LineageStore lineageStore(*m_meta);
        // §11.1：enabled=false 时不产生新事实/不累积 outbox；marker 只决定 CV45 门控。
        if (lineageGate.m_bEnabled) {
            const Json jsRecipe = jsCmd.value("lineage_recipe", Json());
            if (!jsRecipe.is_object()) {
                return applyResult(false, "invalid_annotation",
                                   "血缘投影配方缺失", Json::object());
            }
            const auto iterRecipeEpisode = jsRecipe.find("episode_index");
            if (iterRecipeEpisode == jsRecipe.end() ||
                !iterRecipeEpisode->is_number_unsigned() ||
                iterRecipeEpisode->get<uint64_t>() != u64EpisodeIndex) {
                return applyResult(false, "invalid_annotation",
                                   "血缘投影配方与 episode 不一致", Json::object());
            }
            const Json jsAnnotationVersion = {
                {"package_id", strPackageId},
                {"version", version.m_u64Version},
                {"episode_index", u64EpisodeIndex},
                {"annotation_digest", strBlobSha256},
                {"manifest_digest", version.m_strManifestDigest},
                {"source_ref", {{"package_id", strPackageId}, {"version", u64Latest}}}};
            lineage::AdapterContext lineageCtx;
            lineageCtx.m_jsSourceSha256[strPath] = strBlobSha256;
            Json jsFact;
            std::string strLineageError;
            if (!lineage::projectPlatformAnnotation(jsAnnotationVersion, jsRecipe, lineageCtx,
                                                    jsFact, strLineageError) ||
                !lineage::validateNativeFact(jsFact, strLineageError)) {
                return applyResult(false, "invalid_annotation",
                                   "血缘投影配方无效: " + strLineageError, Json::object());
            }
            const std::string strOutboxId = sha256Hex(canonicalJson(jsFact)).substr(0, 32);
            jsLineageOutbox = {{"outbox_id", strOutboxId},
                               {"fact", jsFact},
                               {"created_at", strCreatedAt}};
        }
    }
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
    if (!jsLineageOutbox.is_null()) {
        const std::string strOutboxId = jsLineageOutbox.value("outbox_id", std::string());
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            "lineage/outbox/" + encodeSegment(strProjectId) + "/" + strOutboxId,
            dumpJson(jsLineageOutbox)));
    }
    if (bAiSubmit) {
        // 采纳事实与发布/流转/规则 QC/幂等在同一 WriteBatch；key 绑定 submission_id，
        // 重放不会产生第二条事实。证据只含来源身份、摘要与冻结基准，不含模型正文。
        Json jsFacts = Json::array();
        for (const Json &jsDecision : jsAiAdoptions) {
            const std::string strEventId = stringOrEmpty(jsDecision, "event_id");
            const Json jsSource = jsAiAdoptionSources.value(strEventId, Json::object());
            Json jsFact = {
                {"event_id", strEventId},
                {"suggestion_id", jsSource.value("suggestion_id", std::string())},
                {"task_id", jsSource.value("task_id", std::string())},
                {"window_id", jsSource.value("window_id", std::string())},
                {"result_digest", jsSource.value("result_digest", std::string())},
                {"action", stringOrEmpty(jsDecision, "action")},
                {"reason", stringOrEmpty(jsDecision, "reason")},
                {"source_event_digest", stringOrEmpty(jsDecision, "source_event_digest")},
                {"current_event_digest", stringOrEmpty(jsDecision, "current_event_digest")},
                {"baseline_target", jsSource.value("baseline_target", Json::object())},
                {"evidence_refs", jsSource.value("evidence_refs", Json::array())},
                {"actor_id", strAnnotatorId},
                {"recorded_at", strCreatedAt}};
            jsFacts.push_back(std::move(jsFact));
        }
        const Json jsRecord = {{"schema", "sp_ai_adoption_v1"},
                               {"submission_id", strSubmissionId},
                               {"project_id", strProjectId},
                               {"package_id", strPackageId},
                               {"episode_index", u64EpisodeIndex},
                               {"annotation_version", version.m_u64Version},
                               {"old_annotation_digest", strAiOldDigest},
                               {"new_annotation_digest", strNewDigest},
                               {"sources_digest", strAiSourcesDigest},
                               {"recorded_at", strCreatedAt},
                               {"adoptions", jsFacts}};
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            "ai/adoption/" + encodeSegment(strProjectId) + "/" + encodeSegment(strPackageId) +
                "/" + encodeUint64(u64EpisodeIndex) + "/" + encodeSegment(strSubmissionId),
            canonicalJson(jsRecord)));
    }
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("提交落盘失败");
    }
    return applyResult(true, "ok", "", jsResponse);
}
}  // namespace engine
}  // namespace sp
