/**
 * @file engine_package.cpp
 * @brief 数据包、版本、清单与转换任务的引擎实现。
 *
 * 约束：
 *   - 业务状态只由已提交命令更新：commit 返回 apply 结果，本地不直写元数据。
 *   - 幂等键、指纹与响应随命令携带，在同一 apply 的 WriteBatch 内落盘。
 *   - 跨项目访问统一返回 404，不泄露资源是否存在。
 *   - 版本号以 apply 内读取的 next_version 为准，调用方填的值只是占位。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "common/crypto.h"
#include "common/error.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/pathcheck.h"
#include "common/timeutil.h"
#include "engine/active_learning_evidence.h"
#include "engine/active_learning_feedback.h"
#include "engine/command.h"
#include "engine/feedback_reservation.h"
#include "engine/lineage.h"
#include "engine/request_authorization.h"
#include "engine/lineage_adapters.h"
#include "engine/lineage_store.h"
#include "engine/workflow.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"

namespace sp {
namespace engine {

namespace {

/** @brief 将已经编码好的生产者命令提升到精确 cv45（仅 marker 激活时使用）。 */
std::string withAtomicOutboxCv(const std::string &strCommand, bool bAtomicOutbox) {
    if (!bAtomicOutbox) {
        return strCommand;
    }
    Json jsCommand = parseJsonStrict(strCommand, "producer command");
    jsCommand["cv"] = cmd::kAtomicOutboxCommandVersion;
    return dumpJson(jsCommand);
}


// 质检写命令的提交前故障注入：只在 SP_ENABLE_FAILPOINTS 构建里生效，命中时在
// commit() 之前退出。`quality_write_before_commit` 命中全部三类写操作，
// `quality_write_before_commit:<operation>` 只命中指定操作；生产构建为空实现。
void qualityWriteFailpointBeforeCommit(const char *szOperation) {
    if (!failpointEnabled()) return;
    const std::string strBase = "quality_write_before_commit";
    failpoint(strBase.c_str());
    const std::string strScoped = strBase + ":" + szOperation;
    failpoint(strScoped.c_str());
}

// 反馈检查的错误响应：稳定 code 放在 error 里，稳定原因放 error.details.reason，
// 与现有引擎错误体一致（网关按 code/status 分流，不匹配 message）。
EngineResult activeLearningError(int nStatus, const std::string &strCode,
                                 const std::string &strMessage,
                                 Json jsDetails = Json::object()) {
    Json jsError = {{"code", strCode}, {"message", strMessage}};
    if (!jsDetails.empty()) {
        jsError["details"] = std::move(jsDetails);
    }
    EngineResult result{nStatus, {{"error", std::move(jsError)}}};
    result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
    return result;
}

// 按包/版本反向索引读取权威 episode 预留；坏记录/错位返回 nullopt 并设置 fail-closed。
std::optional<feedback_reservation::Reservation> readReservationForPackage(
    MetaState &meta, const std::string &strProjectId, const std::string &strPackageId,
    uint64_t u64Version, bool &bPresent) {
    bPresent = false;
    const auto optReverse = meta.getGeneric(
        MetaState::cfMeta(),
        feedback_reservation::packageKey(strProjectId, strPackageId, u64Version));
    if (!optReverse.has_value()) {
        return std::nullopt;
    }
    bPresent = true;
    Json jsReverse;
    try {
        jsReverse = parseJsonStrict(*optReverse, "反馈预留反向索引");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    const std::string strEpisodeKey = stringOrEmpty(jsReverse, "episode_key");
    if (!jsReverse.is_object() || strEpisodeKey.empty() ||
        stringOrEmpty(jsReverse, "project_id") != strProjectId ||
        stringOrEmpty(jsReverse, "package_id") != strPackageId ||
        jsReverse.value("version", uint64_t{0}) != u64Version) {
        return std::nullopt;
    }
    const auto optRecord = meta.getGeneric(MetaState::cfMeta(), strEpisodeKey);
    if (!optRecord.has_value()) {
        return std::nullopt;
    }
    feedback_reservation::Reservation reservation;
    std::string strError;
    if (!feedback_reservation::reservationFromJson(*optRecord, reservation, strError) ||
        reservation.m_strProjectId != strProjectId ||
        reservation.m_strPackageId != strPackageId ||
        reservation.m_u64Version != u64Version) {
        return std::nullopt;
    }
    return reservation;
}

// 解析器的输入/输出都必须在进程内完成；这里只做契约形状的最后一道复核，
// 不重新解释反馈语义，也不把不支持的格式伪造成传输错误。
bool hasActiveLearningContractShape(const Json &jsParsed) {
    if (!jsParsed.is_object()) {
        return false;
    }
    for (const char *szField : {"inspection", "feedback", "groups", "gaps", "exclusions",
                                "evidence", "comparability", "authority"}) {
        if (!jsParsed.contains(szField)) {
            return false;
        }
    }
    const Json &jsInspection = jsParsed["inspection"];
    return jsInspection.is_object() && jsInspection.contains("status") &&
           jsInspection["status"].is_string();
}

}  // namespace

// ---- 数据包 ----

EngineResult DistributedEngine::createPackage(const std::string &strProjectId,
                                              const std::string &strIdempotencyKey) {
    // 快路径：本地已有幂等记录直接返回（权威裁决仍在 apply 内串行化）。
    const std::string strScopedKey = scopeIdempotencyKey("package", "", strIdempotencyKey);
    const std::string strFingerprint = idempotencyFingerprint(Json::object());
    if (!strScopedKey.empty()) {
        if (const auto optRecord = m_meta->getIdempotencyRecord(strProjectId, strScopedKey);
            optRecord.has_value() &&
            stringOrEmpty(*optRecord, "fingerprint") != "" &&
            stringOrEmpty(*optRecord, "fingerprint") != strFingerprint) {
            return {409, Json{{"error", {{"code", "idempotency_conflict"},
                                             {"message", "同一幂等键的请求内容不同"}}}}};
        }
        if (const auto optCached = m_meta->getIdempotency(strProjectId, strScopedKey);
            optCached.has_value()) {
            EngineResult resReplay;
            resReplay.m_nStatus = optCached->first;
            resReplay.m_jsBody = parseJsonStrict(optCached->second, "replay");
            return resReplay;
        }
    }
    PackageStore packageEntry;
    packageEntry.m_strPackageId = randomId();
    packageEntry.m_strProjectId = strProjectId;
    packageEntry.m_strCreatedAt = nowRfc3339();
    const std::string strJson = packageToJson(packageEntry);
    Json jsOut = {{"package_id", packageEntry.m_strPackageId},
                  {"latest_version", 0},
                  {"created_at", packageEntry.m_strCreatedAt}};
    // 幂等键与响应随命令携带：包状态与幂等记录在同一次 apply 的同一批里落盘。
    // 同键并发请求在状态机内串行化，只有一个能创建包，其余拿到缓存结果。
    // 判定放在 apply 之外会让两个请求都通过未存在检查，各建一个包。
    const auto optResult = commit(withIdempotencyCreatedAt(
        withIdempotencyFingerprint(cmd::encodePutPackageMeta(
            packageEntry.m_strPackageId, strJson, strProjectId, strScopedKey, 201,
            dumpJson(jsOut)), strFingerprint),
        epochMsNow()));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "put_package_meta 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    return {201, jsApply.value("response", jsOut)};
}

EngineResult DistributedEngine::createVersion(const std::string &strProjectId,
                                              const std::string &strPackageId,
                                              const std::string &strIdempotencyKey,
                                              int nExpectedParentVersion,
                                              const std::optional<Json> &optSource,
                                              const std::string &strNote) {
    // 幂等键按操作与资源分域：同一幂等键在不同包上互不影响。
    const std::string strScopedKey =
        scopeIdempotencyKey("version", strPackageId, strIdempotencyKey);
    const std::string strFingerprint = idempotencyFingerprint(
        Json{{"expected_parent_version", nExpectedParentVersion},
             {"source", optSource.has_value() ? *optSource : Json(nullptr)},
             {"note", strNote}});
    if (const auto optCached = m_meta->getIdempotency(strProjectId, strScopedKey);
        optCached.has_value()) {
        const auto optRecord = m_meta->getIdempotencyRecord(strProjectId, strScopedKey);
        if (optRecord.has_value() && stringOrEmpty(*optRecord, "fingerprint") != "" &&
            stringOrEmpty(*optRecord, "fingerprint") != strFingerprint) {
            return {409, Json{{"error", {{"code", "idempotency_conflict"},
                                             {"message", "同一幂等键的请求内容不同"}}}}};
        }
        EngineResult resReplay;
        resReplay.m_nStatus = optCached->first;
        resReplay.m_jsBody = parseJsonStrict(optCached->second, "replay");
        return resReplay;
    }
    const auto optRaw = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optRaw.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    PackageStore packageEntry = packageFromJson(*optRaw);
    if (packageEntry.m_strProjectId != strProjectId) {
        // 跨项目访问统一 404，不泄露存在性。
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    if (nExpectedParentVersion != 0 &&
        packageEntry.m_u64LatestVersion != static_cast<uint64_t>(nExpectedParentVersion)) {
        return {409, {{"error", {{"code", "version_conflict"},
                                 {"message", "父版本不一致"}}}}};
    }
    VersionStore version;
    version.m_strPackageId = strPackageId;
    // 版本号以 apply 内读取的 next_version 为准：此处填 0 占位，apply 会覆盖。
    version.m_u64Version = 0;
    version.m_u64ExpectedParent = static_cast<uint64_t>(nExpectedParentVersion);
    version.m_strState = "DRAFT";
    version.m_optSource = optSource;
    version.m_strNote = strNote;
    version.m_strCreatedAt = nowRfc3339();
    const std::string strVersionJson = dumpJson(versionToJson(version, packageEntry.m_u64LatestVersion));
    // 版本分配走一条命令：业务状态与幂等记录在同一次 apply 内落盘。
    // 不再分两步提交，避免崩溃时响应缓存与日志分叉。
    const auto optResult = commit(withIdempotencyCreatedAt(
        withIdempotencyFingerprint(cmd::encodeAllocVersion(
            strProjectId, strPackageId, nExpectedParentVersion, strVersionJson,
            strScopedKey), strFingerprint),
        epochMsNow()));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "alloc_version 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        const std::string strCode = jsApply.value("code", "version_conflict");
        const std::string strMessage = jsApply.value("message", "父版本不一致");
        if (strCode == "not_found") {
            return {404, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
        }
        return {409, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
    }
    return {201, jsApply.value("response", Json::object())};
}

EngineResult DistributedEngine::reserveFeedbackRaw(const std::string &strProjectId,
                                                   const Json &jsRequest,
                                                   const std::string &strIdempotencyKey) {
    // 幂等由 episode 索引本身保证：同身份同字节返回同一包/版本，同身份异字节 409。
    // 不依赖 IDEMPOTENCY_TTL_SECONDS，重启/换 state-dir/TTL 到期后仍是同一个 pin。
    (void)strIdempotencyKey;
    using namespace feedback_reservation;
    Reservation request;
    std::string strError;
    if (!parseReservation(jsRequest, request, strError)) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", strError}}}}};
    }
    request.m_strProjectId = strProjectId;
    // 接管载荷在 freshness/读/提交之前解析：非法载荷直接 400，不触发 ReadIndex、不分配包、
    // 也不追加任何日志（避免把确定性拒绝带进复制流）。
    AdoptRequest adopt;
    const AdoptParse eAdopt = parseAdopt(jsRequest, /*bStrict=*/true, adopt, strError);
    if (eAdopt == AdoptParse::kInvalid) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", strError}}}}};
    }
    // 预留/接管是写路径且要给出固定 pin：先取新鲜读视图，避免 Follower 以陈旧索引
    // 返回旧状态或在已发布后又分配第二个包。
    if (!ensureFreshRead()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据尚未跟上主节点，请重试"}}}}};
    }
    Json jsCommand = {{"op", kReserveOp},
                      {"cv", kCommandVersion},
                      {"project_id", strProjectId},
                      {"reservation", jsRequest}};
    // 显式携带经适配层核验的会话身份：即使 workflow/project_permissions 可选开关未启用，
    // apply 仍能实时复核用户/会话/项目写权限；命令里只有摘要，没有裸令牌。
    if (s_optRequestAuthorization.has_value() &&
        s_optRequestAuthorization->m_pEngine == this) {
        jsCommand["request_authorization"] =
            Json{{"project_id", s_optRequestAuthorization->m_strProject},
                 {"user_id", s_optRequestAuthorization->m_strUser},
                 {"session_digest", s_optRequestAuthorization->m_strSessionDigest},
                 {"permission", s_optRequestAuthorization->m_strPermission},
                 {"now_ms", epochMsNow()}};
    }
    if (eAdopt == AdoptParse::kValid) {
        jsCommand["adopt"] = jsRequest["adopt"];
    } else {
        // 只做分配预读，不返回快路径结果：所有重放/冲突/发布 pin 一律交给 apply 的
        // 串行裁决，避免 Follower 用陈旧索引返回旧状态。预读已存在时不再分配新包；
        // apply 会复用同身份记录或拒绝异字节冲突，命令里的包/版本不会被采用。
        const std::string strKey = episodeKey(strProjectId, request.m_strRobotId,
                                              request.m_strCollectionBatchId,
                                              request.m_i64AttemptIndex);
        bool bAllocate = true;
        if (const auto optExisting = m_meta->getGeneric(MetaState::cfMeta(), strKey);
            optExisting.has_value()) {
            Reservation existing;
            if (!reservationFromJson(*optExisting, existing, strError)) {
                return {503, {{"error", {{"code", "database_unavailable"},
                                         {"message", "反馈预留记录不可解析，拒绝继续"}}}}};
            }
            bAllocate = false;
        }
        if (bAllocate) {
            PackageStore packageEntry;
            packageEntry.m_strPackageId = randomId();
            packageEntry.m_strProjectId = strProjectId;
            packageEntry.m_strCreatedAt = nowRfc3339();
            packageEntry.m_u64NextVersion = 2;
            packageEntry.m_u64LatestVersion = 0;
            VersionStore version;
            version.m_strPackageId = packageEntry.m_strPackageId;
            version.m_u64Version = 1;
            version.m_u64ExpectedParent = 0;
            version.m_strState = "DRAFT";
            version.m_strNote = "online feedback raw";
            version.m_strCreatedAt = packageEntry.m_strCreatedAt;
            version.m_optSource = Json{{"kind", "online_feedback_raw_reservation"},
                                       {"episode_id", request.m_strEpisodeId}};
            jsCommand["package_json"] = packageToJson(packageEntry);
            jsCommand["version_json"] = dumpJson(versionToJson(version, 0));
        }
    }
    const auto optResult = commit(dumpJson(jsCommand));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "反馈预留结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        const std::string strCode = jsApply.value("code", "invalid_state");
        const std::string strMessage = jsApply.value("message", "反馈预留被拒绝");
        // 保留稳定 code：混跑版本门控与在途成员配置不能被改写成 database_unavailable，
        // 客户端/发布验收据此区分“稍后重试”与“最终不可用”。授权失败固定 403。
        static const std::map<std::string, int> s_mapStatus = {
            {"invalid_request", 400},
            {"forbidden", 403},
            {"not_found", 404},
            {"feedback_episode_conflict", 409},
            {"invalid_state", 409},
            {"idempotency_conflict", 409},
            {"invalid_manifest", 422},
            {"cluster_version_too_old", 503},
            {"predecessor_conf_in_flight", 503},
            {"database_unavailable", 503},
        };
        const auto iterStatus = s_mapStatus.find(strCode);
        const int nStatus = iterStatus == s_mapStatus.end() ? 503 : iterStatus->second;
        Json jsError = {{"code", strCode},
                        {"message", strMessage},
                        {"details", jsApply.value("details", Json::object())}};
        return {nStatus, {{"error", jsError}}};
    }
    const Json jsResponse = jsApply.value("response", Json::object());
    return {jsResponse.value("claimed", false) ? 200 : 201, jsResponse};
}

EngineResult DistributedEngine::setManifest(const std::string &strProjectId,
                                            const std::string &strPackageId, int nVersion,
                                            const Json &jsManifest) {
    // 先校验包归属，再校验版本存在；跨项目统一 404。
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value() || packageFromJson(*optPackage).m_strProjectId != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    const auto optRaw = m_meta->getPackageVersion(strPackageId,
                                                   static_cast<uint64_t>(nVersion));
    if (!optRaw.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    VersionStore version = versionFromJson(*optRaw);
    if (version.m_strState != "DRAFT") {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "已发布版本的 Manifest 不可修改"}}}}};
    }
    // 线上反馈预留目标：首个发布意图不可改写。
    //
    // - 已有并发写入的 Manifest 时拒绝覆盖，调用方应读取现有清单后直接发布。
    // - 首次写清单只能使用预留的规范 raw 路径、摘要、字节数与四个基础 tags；可选来源
    //   侧车按本次实际文件决定，但必须与标签同时出现。
    bool bReserved = false;
    const auto optReservation = readReservationForPackage(
        *m_meta, strProjectId, strPackageId, static_cast<uint64_t>(nVersion), bReserved);
    if (bReserved) {
        if (!optReservation.has_value()) {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "反馈预留记录不可解析，拒绝写入清单"}}}}};
        }
        if (version.m_optManifest.has_value()) {
            // 完全相同的清单是精确重放：不写状态、直接返回现有摘要，避免恢复重试被
            // 误报为并发覆盖；不同清单才拒绝。
            const std::string strNewDigest = sha256Hex(canonicalJson(jsManifest));
            if (version.m_strManifestDigest == strNewDigest &&
                canonicalJson(*version.m_optManifest) == canonicalJson(jsManifest)) {
                return {200, {{"package_id", strPackageId},
                              {"version", nVersion},
                              {"state", "DRAFT"},
                              {"manifest_digest", version.m_strManifestDigest},
                              {"entry_count", jsManifest.contains("entries")
                                                  ? jsManifest["entries"].size()
                                                  : 0}}};
            }
            return {409, {{"error", {{"code", "invalid_state"},
                                     {"message", "预留目标已有并发清单，拒绝覆盖"},
                                     {"details", {{"manifest_digest",
                                                   version.m_strManifestDigest}}}}}}};
        }
        std::string strReservationError;
        if (!feedback_reservation::manifestMatchesReservationIntent(
                *m_meta, strProjectId, jsManifest, *optReservation,
                strReservationError)) {
            return {422, {{"error", {{"code", "invalid_manifest"},
                                     {"message", strReservationError}}}}};
        }
    }
    // 新提交的完整 Manifest 必须通过路径校验，失败时不写清单、不更新摘要。
    // - 只作用于新提交；历史版本读取、旧日志 apply 与快照恢复都不经过这里，
    // 存量非法清单不会被追溯拒绝。
    // - 顺序在 Blob 引用查询之前：非法路径的请求不因引用缺失被误判成 422。
    // - 缺少或非数组的 entries、path 类型错误 → 400 invalid_request，不让 JSON 类型异常
    // 变成 500。
    // - 单路径违反规则 → 400 invalid_path。
    // - 完全重复、文件与后代文件同时出现 → 422 invalid_manifest。
    try {
        if (!jsManifest.contains("entries") || !jsManifest["entries"].is_array()) {
            throw err::invalidRequest("Manifest 缺少 entries 数组");
        }
        std::vector<std::string> vPaths;
        vPaths.reserve(jsManifest["entries"].size());
        for (const auto &jsEntry : jsManifest["entries"]) {
            if (!jsEntry.is_object() || !jsEntry.contains("path") ||
                !jsEntry["path"].is_string()) {
                throw err::invalidRequest("Manifest 条目的 path 必须是字符串");
            }
            vPaths.push_back(jsEntry["path"].get<std::string>());
        }
        for (const std::string &strPath : vPaths) {
            validateManifestPath(strPath);
        }
        validateManifestPathSet(vPaths);
    } catch (const Error &errorPath) {
        return {errorPath.m_nStatus, {{"error", {{"code", errorPath.m_strCode},
                                                 {"message", errorPath.what()}}}}};
    }
    const auto setSourceBlobs = sourceBlobIds(*m_meta, version, strProjectId);
    // 条目引用的 Blob 必须存在、属本项目且已提交。
    if (jsManifest.contains("entries") && jsManifest["entries"].is_array()) {
        for (const auto &jsEntry : jsManifest["entries"]) {
            const std::string strBlobId = stringOrEmpty(jsEntry, "blob_id");
            const auto optObject = m_meta->getObject(strBlobId);
            if (!optObject.has_value() || optObject->m_strTenant != strProjectId ||
                optObject->m_eState != ObjectState::kCommitted) {
                return {422, {{"error", {{"code", "invalid_manifest"},
                                          {"message", "引用了不属于本项目或未就绪的 Blob: " +
                                                          strBlobId}}}}};
            }
            // 已并入其他数据包的 Blob 不得再被引用。
            // 把冲突暴露在写清单时，而不是等发布才失败；发布 apply 仍以状态机当前归属
            // 为准复核。
            const auto optOwnerRaw =
                m_meta->getGeneric(MetaState::cfMeta(), MetaState::keyBlobOwner(strBlobId));
            if (optOwnerRaw.has_value()) {
                try {
                    const Json jsOwner = parseJsonStrict(*optOwnerRaw, "BlobOwner");
                    const std::string strOwnerPackage = stringOrEmpty(jsOwner, "package_id");
                    const bool bAllowed = strOwnerPackage.empty() || strOwnerPackage == strPackageId ||
                                          setSourceBlobs.contains(strBlobId);
                    if (!bAllowed) {
                        return {422, {{"error", {{"code", "invalid_manifest"},
                                                  {"message", "Blob 已被其他数据包占用: " +
                                                                  strBlobId}}}}};
                    }
                } catch (const std::exception &) {
                    return {422, {{"error", {{"code", "invalid_manifest"},
                                              {"message", "Blob 归属记录不可解析: " + strBlobId}}}}};
                }
            }
        }
    }
    version.m_optManifest = jsManifest;
    version.m_strManifestDigest = sha256Hex(canonicalJson(jsManifest));
    const uint64_t u64Latest = packageFromJson(*optPackage).m_u64LatestVersion;
    const std::string strJson = dumpJson(versionToJson(version, u64Latest));
    // commit 失败返回 503；apply 结果为准，本地不直写。
    // 条件写（require_state=DRAFT）：预读与提交之间若有并发发布把版本推进为 PUBLISHED，
    // 状态机内复核会拒绝本次写入并返回 409，否则陈旧 Manifest 会覆盖已发布版本。
    const auto optCommit = commit(cmd::encodePutPackageVersionIfState(
        strPackageId, version.m_u64Version, strJson, "DRAFT"));
    if (!optCommit.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optCommit, "put_package_version 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    if (jsApply.contains("ok") && !jsApply.value("ok", true)) {
        const std::string strCode = stringOrEmpty(jsApply, "code");
        const std::string strMessage = stringOrEmpty(jsApply, "message");
        if (strCode == "not_found") {
            return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
        }
        if (strCode == "invalid_manifest") {
            // Manifest 引用的 Blob 未就绪、缺失或属他项目时返回 422，
            // 不笼统报成版本状态冲突 409。
            return {422, {{"error", {{"code", "invalid_manifest"},
                                     {"message", strMessage.empty()
                                                     ? std::string("清单引用的 Blob 未就绪")
                                                     : strMessage}}}}};
        }
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "已发布版本的 Manifest 不可修改"}}}}};
    }
    return {200, {{"package_id", strPackageId},
                   {"version", nVersion},
                   {"state", "DRAFT"},
                   {"manifest_digest", version.m_strManifestDigest},
                   {"entry_count", jsManifest.contains("entries")
                                       ? jsManifest["entries"].size()
                                       : 0}}};
}

EngineResult DistributedEngine::publishVersion(const std::string &strProjectId,
                                               const std::string &strPackageId, int nVersion,
                                               const std::string &strManifestDigest,
                                               const std::string &strIdempotencyKey) {
    invalidatePackageTotal(strProjectId);
    const std::string strScopedKey = scopeIdempotencyKey(
        "publish", strPackageId + "|" + std::to_string(nVersion), strIdempotencyKey);
    const std::string strFingerprint = idempotencyFingerprint(
        Json{{"manifest_digest", strManifestDigest}});
    // 一次读取完整幂等记录；可变业务预检拒绝前再查一次。
    // 覆盖另一同键请求已同批写入 PUBLISHED、latest 与成功记录，而本请求首次缓存未命中的
    // 交错。
    const auto readReplay = [&]() -> std::optional<EngineResult> {
        const auto optRecord = m_meta->getIdempotencyRecord(strProjectId, strScopedKey);
        if (!optRecord.has_value()) return std::nullopt;
        const std::string strRecordedFingerprint = stringOrEmpty(*optRecord, "fingerprint");
        if (!strRecordedFingerprint.empty() && strRecordedFingerprint != strFingerprint) {
            return EngineResult{409, Json{{"error", {{"code", "idempotency_conflict"},
                                                     {"message", "同一幂等键的请求内容不同"}}}}};
        }
        return EngineResult{optRecord->value("status", 0),
                            parseJsonStrict(optRecord->value("response", ""), "replay")};
    };
    const auto replayOrFailure = [&](EngineResult failure) -> EngineResult {
        if (const auto optReplay = readReplay(); optReplay.has_value()) return *optReplay;
        return failure;
    };
    if (const auto optReplay = readReplay(); optReplay.has_value()) return *optReplay;
    if (m_fnTestPublishAfterRead) m_fnTestPublishAfterRead("cache_miss");
    const auto optRaw = m_meta->getPackageVersion(strPackageId,
                                                   static_cast<uint64_t>(nVersion));
    if (!optRaw.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    // 版本键不含项目，需查包归属；跨项目统一 404。
    const auto optPackagePre = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackagePre.has_value() ||
        packageFromJson(*optPackagePre).m_strProjectId != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    VersionStore version = versionFromJson(*optRaw);
    if (m_fnTestPublishAfterRead) m_fnTestPublishAfterRead("version_read");
    if (version.m_strState != "DRAFT") {
        return replayOrFailure({409, {{"error", {{"code", "invalid_state"},
                                 {"message", "非草稿不可发布"}}}}});
    }
    if (!version.m_optManifest.has_value()) {
        return replayOrFailure({409, {{"error", {{"code", "invalid_state"}, {"message", "缺少清单"}}}}});
    }
    if (strManifestDigest != version.m_strManifestDigest) {
        return replayOrFailure({409, {{"error", {{"code", "version_conflict"},
                                 {"message", "manifest_digest 不一致"}}}}});
    }
    // 发布要求至少一个 raw（与既有规则一致）。
    bool bHasRaw = false;
    for (const auto &jsEntry : (*version.m_optManifest)["entries"]) {
        if (stringOrEmpty(jsEntry, "role") == "raw") {
            bHasRaw = true;
            break;
        }
    }
    if (!bHasRaw) {
        return replayOrFailure({422, {{"error", {{"code", "invalid_manifest"},
                                 {"message", "发布版本至少需要一个 raw 文件"}}}}});
    }
    // 发布头竞争：expected_parent 必须等于当前 latest，只有一个头能推进。
    // 包归属不一致统一 404，与 createVersion、setManifest 一致。
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    PackageStore packageEntry = packageFromJson(*optPackage);
    if (packageEntry.m_strProjectId != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    if (version.m_u64ExpectedParent != packageEntry.m_u64LatestVersion) {
        return replayOrFailure({409, {{"error", {{"code", "version_conflict"}, {"message", "发布头已变化"}}}}});
    }
    version.m_strState = "PUBLISHED";
    version.m_strPublishedAt = nowRfc3339();
    // 发布裁决进状态机：归属、摘要与发布头在 apply 内二次校验，
    // 版本转 PUBLISHED 与包头 latest 在同一批落盘，结果以 apply 为准。
    PackageStore updated = packageEntry;
    updated.m_u64LatestVersion = version.m_u64Version;
    VersionStore published = version;
    published.m_strState = "PUBLISHED";
    published.m_strPublishedAt = version.m_strPublishedAt;
    const std::string strVersionJson =
        dumpJson(versionToJson(published, updated.m_u64LatestVersion));
    const std::string strPackageJson = packageToJson(updated);
    Json vLineageOutbox = Json::array();
    lineage::AtomicOutboxGateState lineageGate;
    std::string strLineageGateError;
    if (!lineage::readAtomicOutboxGate(*m_meta, lineageGate, strLineageGateError)) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", strLineageGateError}}}}};
    }
    // §11.1：enabled=false 时不执行新的血缘处理，也不累积 outbox。marker 仍决定
    // 生产者命令必须使用精确 cv45；因此关闭期间发布只接受 cv45、但不要求事实。
    if (lineageGate.m_bEnabled) {
        const Json jsIdentity = {{"package_id", strPackageId},
                                 {"version", static_cast<uint64_t>(nVersion)},
                                 {"manifest_digest", strManifestDigest}};
        lineage::AdapterContext lineageContext;
        lineage::OnlineFeedbackSource onlineSource;
        std::string strOnlineError;
        const lineage::OnlineFeedbackStatus eOnline = resolveOnlineFeedbackManifestFromState(
            *m_meta, strProjectId, published.m_optManifest.value_or(Json::object()),
            lineageContext, onlineSource, strOnlineError);
        if (eOnline == lineage::OnlineFeedbackStatus::kInvalid) {
            logWarn("engine.lineage_online_feedback_invalid",
                    {{"package_id", strPackageId},
                     {"version", static_cast<uint64_t>(nVersion)},
                     {"error", strOnlineError}});
        }
        Json jsFact;
        std::string strAdapterError;
        if (lineage::projectPlatformPackage(jsIdentity,
                                            published.m_optManifest.value_or(Json::object()),
                                            lineageContext, jsFact, strAdapterError)) {
            vLineageOutbox.push_back(
                {{"outbox_id", sha256Hex(canonicalJson(jsFact)).substr(0, 32)},
                 {"fact", jsFact},
                 {"created_at", published.m_strPublishedAt.value_or(std::string())}});
        } else if (lineageGate.m_bMarker) {
            // marker 激活后，平台包事实是成功发布的必要条件；不得再静默发布无事实版本。
            logWarn("engine.lineage_publish_projection_failed",
                    {{"package_id", strPackageId}, {"error", strAdapterError}});
            return {503, {{"error", {{"code", "lineage_projection_unavailable"},
                                     {"message", "发布成功但平台包血缘事实生成失败，未提交"}}}}};
        } else {
            // 激活前旧语义保持：能力开启但投影失败只记录，不阻断发布。
            logWarn("engine.lineage_publish_projection_failed",
                    {{"package_id", strPackageId}, {"error", strAdapterError}});
        }
    }
    const std::string strPublishCommand = withAtomicOutboxCv(
        cmd::encodePublishVersionV3WithOutbox(
            strProjectId, strPackageId, nVersion, strManifestDigest, strVersionJson,
            strPackageJson, strScopedKey, vLineageOutbox),
        lineageGate.m_bMarker);
    const auto optResult = commit(withIdempotencyCreatedAt(
        withIdempotencyFingerprint(strPublishCommand, strFingerprint), epochMsNow()));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "publish_version 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        const std::string strCode = jsApply.value("code", "version_conflict");
        const std::string strMessage = jsApply.value("message", "发布头已变化");
        if (strCode == "not_found") {
            return {404, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
        }
        if (strCode == "invalid_state") {
            return {409, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
        }
        if (strCode == "invalid_manifest") {
            // 发布 apply 复核 Blob 条件失败时返回 422；
            // 错误路径不写 PUBLISHED、latest_version 与成功缓存。
            return {422, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
        }
        if (strCode == "invalid_request") {
            return {400, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
        }
        // 坏工作区记录（workspace_unreadable）与提交侧命令版本门控拒绝（集群尚未全体
        // 支持 cv=3）都不是业务冲突，一律 503。
        // 不回落到旧的 publish_version：半套协议会绕过冻结检查。
        if (strCode == "workspace_unreadable" || strCode == "database_unavailable" ||
            strCode == "cluster_version_too_old") {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "发布未生效，元数据不可用或集群命令版本未就绪"}}}}};
        }
        if (strCode == lineage::kAtomicOutboxRequiredCode || strCode == "lineage_projection_required") {
            // 可重试：调用方必须先完成 CV45 能力刷新/升级，不能回退旧发布 op。
            return {503, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
        }
        return {409, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
    }
    // 幂等记录已在 apply 的同一批内写入，不再两步提交，避免崩溃时响应缓存与日志分叉。
    Metrics::instance().increment("sp_versions_published_total");
    if (!vLineageOutbox.empty()) {
        (void)drainLineageOutbox(strProjectId);
    }
    return {200, jsApply.value("response", Json::object())};
}

EngineResult DistributedEngine::getVersion(const std::string &strProjectId,
                                           const std::string &strPackageId, int nVersion) {
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    PackageStore packageEntry = packageFromJson(*optPackage);
    if (packageEntry.m_strProjectId != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    const auto optRaw = m_meta->getPackageVersion(strPackageId,
                                                   static_cast<uint64_t>(nVersion));
    if (!optRaw.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    VersionStore version = versionFromJson(*optRaw);
    if (version.m_strState == "DELETED" || version.m_strState == "PURGED") {
        return {410, {{"error", {{"code", "version_deleted"}, {"message", "版本已删除"}}}}};
    }
    // 清单条目的 size 与 sha256 由 Blob 元数据补齐，与既有响应字段一致。
    // 同时给出有序块映射：
    // - 对象正文按引擎块切分，大于单块的 Blob 无法只凭整文件摘要定位块文件，
    // 块 ID 是各块自身内容的 sha256。
    // - 离线交付（export-training）要按序重组，因此由服务端给出权威只读的块列表；
    // 客户端据此下单，不自行解析存储布局。
    // - 块映射是对象的不可变属性：对象一经提交，块序、块 ID 与长度都不再变化。
    if (version.m_optManifest.has_value() &&
        (*version.m_optManifest).contains("entries")) {
        for (auto &jsEntry : (*version.m_optManifest)["entries"]) {
            const auto optObject = m_meta->getObject(stringOrEmpty(jsEntry, "blob_id"));
            if (optObject.has_value()) {
                jsEntry["size"] = optObject->m_u64Size;
                jsEntry["sha256"] = optObject->m_strSha256;
                Json jsChunks = Json::array();
                for (const ChunkRef &ref : optObject->m_vChunks) {
                    jsChunks.push_back({{"index", ref.m_u32Index},
                                        {"chunk_id", ref.m_strChunkId},
                                        {"length", ref.m_u64Length}});
                }
                jsEntry["chunks"] = std::move(jsChunks);
            }
        }
    }
    return {200, versionToJson(version, packageEntry.m_u64LatestVersion)};
}

EngineResult DistributedEngine::activeLearningCapability(const std::string &strProjectId) {
    (void)strProjectId;
    // 主工作流是否启用由状态机中的同一门控决定；只读检查能力始终可用。能力查询
    // 不读版本/Blob，也不暴露命令版本以外的动态配置细节。
    const auto fnEnabled = [this](uint64_t u64Version) {
        return m_meta != nullptr && m_raft != nullptr && m_raft->isVoter() &&
               onCommandVersion() >= u64Version &&
               m_raft->lineageAppendContext().m_u64ConfPendingIndex == 0 &&
               ((!m_raft->isLeader() && m_meta->maxCommandVersion() >= u64Version) ||
                commandVersionAcceptedByPeers(u64Version));
    };
    EngineResult result{
        200,
        {{"enabled", activeLearningWorkflowEnabled()},
         {"recollection_proposal_enabled", fnEnabled(cmd::kActiveLearningProposalCommandVersion)},
         {"recollection_annotation_proposal_enabled",
          fnEnabled(cmd::kActiveLearningAnnotationProposalCommandVersion)},
         {"recollection_settlement_enabled", fnEnabled(cmd::kRecollectionSettlementCommandVersion)},
         {"feedback_inspection_enabled", true},
         {"inspection_policy", "read_only_raw_artifact_v1"},
         {"limits",
          {{"max_artifact_bytes", static_cast<uint64_t>(kActiveLearningFeedbackMaxBytes)},
           {"max_json_depth", static_cast<uint64_t>(kActiveLearningFeedbackMaxDepth)},
           {"max_groups", static_cast<uint64_t>(kActiveLearningFeedbackMaxGroups)},
           {"max_metrics_per_group",
            static_cast<uint64_t>(kActiveLearningFeedbackMaxMetricsPerGroup)},
           {"max_refs_per_field", static_cast<uint64_t>(kActiveLearningFeedbackMaxRefsPerField)},
           {"max_string_bytes", static_cast<uint64_t>(kActiveLearningFeedbackMaxStringBytes)}}}}};
    result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
    return result;
}

EngineResult DistributedEngine::readActiveLearningArtifact(const std::string &strProjectId,
                                                           const Json &jsArtifact,
                                                           std::string &strOutBytes) {
    strOutBytes.clear();
    if (strProjectId.empty()) {
        return activeLearningError(403, "project_required", "需要当前项目");
    }
    if (!jsArtifact.is_object()) {
        return activeLearningError(400, "invalid_request", "artifact 固定引用必须是对象");
    }
    const std::string strPackageId = stringOrEmpty(jsArtifact, "package_id");
    const std::string strManifestDigest = stringOrEmpty(jsArtifact, "manifest_digest");
    const std::string strPath = stringOrEmpty(jsArtifact, "path");
    const std::string strSha256 = stringOrEmpty(jsArtifact, "sha256");
    uint64_t u64Version = 0;
    if (jsArtifact.contains("version")) {
        const Json &jsVersion = jsArtifact["version"];
        if (jsVersion.is_number_unsigned()) {
            u64Version = jsVersion.get<uint64_t>();
        } else if (jsVersion.is_number_integer()) {
            const int64_t i64Version = jsVersion.get<int64_t>();
            if (i64Version > 0) {
                u64Version = static_cast<uint64_t>(i64Version);
            }
        }
    }
    // 参数格式与路径安全先于任何元数据查找；引擎侧再次校验，不依赖网关单独把关。
    try {
        validateId(strPackageId);
        validateHash(strManifestDigest);
        validateHash(strSha256);
        if (u64Version == 0 || u64Version > static_cast<uint64_t>(nMaxPackageVersion)) {
            throw err::invalidRequest("version 必须是正整数");
        }
        validateManifestPath(strPath);
    } catch (const Error &errorRequest) {
        return activeLearningError(errorRequest.m_nStatus, errorRequest.m_strCode,
                                   errorRequest.what());
    }

    // 只读路径需要新鲜视图：避免 Follower 把刚发布/刚提交的固定版本读成 404。
    if (!ensureFreshRead()) {
        return activeLearningError(503, "database_unavailable",
                                   "元数据未追上或没有 Leader，请重试");
    }

    // 1) 显式复核包属于当前项目；不依赖 Blob 租户间接隔离。
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value()) {
        return activeLearningError(404, "not_found", "数据包不存在");
    }
    const PackageStore packageEntry = packageFromJson(*optPackage);
    if (packageEntry.m_strProjectId != strProjectId) {
        return activeLearningError(404, "not_found", "数据包不存在");
    }

    // 2) 固定版本号；不解析 latest，也不回退到其它版本。
    const auto optRaw = m_meta->getPackageVersion(strPackageId, u64Version);
    if (!optRaw.has_value()) {
        return activeLearningError(404, "not_found", "版本不存在");
    }
    const VersionStore version = versionFromJson(*optRaw);
    if (version.m_strPackageId != strPackageId || version.m_u64Version != u64Version) {
        return activeLearningError(404, "not_found", "版本不存在");
    }
    if (version.m_strState == "DELETED" || version.m_strState == "PURGED") {
        return activeLearningError(410, "version_deleted", "版本已删除");
    }
    if (version.m_strState != "PUBLISHED") {
        return activeLearningError(409, "invalid_state", "版本不是已发布状态",
                                   {{"reason", "version_not_published"}});
    }
    if (version.m_strManifestDigest.empty() ||
        version.m_strManifestDigest != strManifestDigest) {
        return activeLearningError(409, "invalid_state", "manifest_digest 不一致",
                                   {{"reason", "manifest_digest_mismatch"}});
    }
    if (!version.m_optManifest.has_value() || !(*version.m_optManifest).is_object() ||
        !(*version.m_optManifest).contains("entries") ||
        !(*version.m_optManifest)["entries"].is_array()) {
        // 已发布版本应始终带清单；形状异常时 fail closed，不猜测文件。
        return activeLearningError(409, "invalid_state", "已发布版本缺少可用 Manifest",
                                   {{"reason", "manifest_unavailable"}});
    }

    // 3) 按原始值精确匹配唯一文件条目；目录、缺失、多义或与后代文件冲突均 404。
    const Json &jsEntries = (*version.m_optManifest)["entries"];
    const Json *pEntry = nullptr;
    int nMatches = 0;
    bool bPathIsAncestor = false;
    for (const Json &jsEntry : jsEntries) {
        if (!jsEntry.is_object()) {
            continue;
        }
        const std::string strEntryPath = stringOrEmpty(jsEntry, "path");
        if (strEntryPath == strPath) {
            ++nMatches;
            pEntry = &jsEntry;
        } else if (strEntryPath.size() > strPath.size() &&
                   strEntryPath.compare(0, strPath.size(), strPath) == 0 &&
                   strEntryPath[strPath.size()] == '/') {
            bPathIsAncestor = true;
        }
    }
    if (nMatches != 1 || bPathIsAncestor || pEntry == nullptr) {
        return activeLearningError(404, "not_found", "Manifest 文件不存在");
    }
    const std::string strBlobId = stringOrEmpty(*pEntry, "blob_id");
    if (strBlobId.empty()) {
        return activeLearningError(404, "not_found", "Manifest 文件不存在");
    }

    // 4) 已提交 Blob 元数据是大小与摘要的权威来源；不存在/跨项目/未提交统一 404。
    const auto optObject = m_meta->getObject(strBlobId);
    if (!optObject.has_value() || optObject->m_strTenant != strProjectId ||
        optObject->m_eState != ObjectState::kCommitted) {
        return activeLearningError(404, "not_found", "文件不可见");
    }
    const uint64_t u64MaxBytes =
        static_cast<uint64_t>(kActiveLearningEvidenceMaxArtifactBytes);
    if (optObject->m_u64Size > u64MaxBytes) {
        return activeLearningError(413, "request_too_large", "证据文件超过读取上限",
                                   {{"scope", "artifact"}});
    }

    // 5) 有界读取；大小上限在读取正文前生效。
    std::string strData;
    bool bTooLarge = false;
    if (!readBlobFromMetadata(strProjectId, strBlobId, strData, u64MaxBytes, &bTooLarge,
                              BlobReadMode::kNoLocalPersistence)) {
        if (bTooLarge) {
            return activeLearningError(413, "request_too_large", "证据文件超过读取上限",
                                       {{"scope", "artifact"}});
        }
        // 读取失败后再确认一次可见性：期间被删除/撤销的仍是 404；其余为暂时不可读。
        const auto optRecheck = m_meta->getObject(strBlobId);
        if (!optRecheck.has_value() || optRecheck->m_strTenant != strProjectId ||
            optRecheck->m_eState != ObjectState::kCommitted) {
            return activeLearningError(404, "not_found", "文件不可见");
        }
        return activeLearningError(503, "blob_unavailable", "文件暂时不可读，请重试");
    }
    if (strData.size() > kActiveLearningEvidenceMaxArtifactBytes) {
        return activeLearningError(413, "request_too_large", "证据文件超过读取上限",
                                   {{"scope", "artifact"}});
    }

    // 6) 实际字节摘要必须同时等于查询参数、Manifest 条目摘要（若声明）与已提交
    //    Blob 元数据摘要；失败只回显摘要/大小，不回显文件内容。
    //    Manifest 条目的 sha256 只要存在（含空串/非字符串）就必须精确等于实际摘要；
    //    字段缺失时才以已提交 Blob 元数据为准，不把非法声明当成“未声明”。
    const std::string strActualSha = sha256Hex(strData);
    const auto iterEntrySha = pEntry->find("sha256");
    bool bEntryShaMismatch = false;
    if (iterEntrySha != pEntry->end()) {
        bEntryShaMismatch = !iterEntrySha->is_string() ||
                            iterEntrySha->get<std::string>() != strActualSha;
    }
    if (strActualSha != strSha256 || optObject->m_strSha256.empty() ||
        strActualSha != optObject->m_strSha256 || bEntryShaMismatch) {
        return activeLearningError(
            422, "checksum_mismatch", "文件字节摘要与声明不一致",
            {{"expected_sha256", strSha256},
             {"actual_sha256", strActualSha},
             {"size_bytes", static_cast<uint64_t>(strData.size())}});
    }

    strOutBytes = std::move(strData);
    Json jsNormalized = {{"project_id", strProjectId},
                         {"package_id", strPackageId},
                         {"version", u64Version},
                         {"state", version.m_strState},
                         {"manifest_digest", version.m_strManifestDigest},
                         {"path", strPath},
                         {"role", stringOrEmpty(*pEntry, "role")},
                         {"blob_id", strBlobId},
                         {"sha256", strActualSha},
                         {"size_bytes", static_cast<uint64_t>(strOutBytes.size())},
                         {"byte_validation", "passed"},
                         {"current_readable", true},
                         {"observed_at", nowRfc3339()}};
    EngineResult result{200, std::move(jsNormalized)};
    result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
    return result;
}

EngineResult DistributedEngine::inspectActiveLearningFeedback(
    const std::string &strProjectId, const std::string &strPackageId, int nVersion,
    const std::string &strManifestDigest, const std::string &strPath,
    const std::string &strSha256) {
    if (strProjectId.empty()) {
        return activeLearningError(403, "project_required", "需要当前项目");
    }
    const Json jsArtifact = {{"package_id", strPackageId},
                             {"version", static_cast<uint64_t>(nVersion)},
                             {"manifest_digest", strManifestDigest},
                             {"path", strPath},
                             {"sha256", strSha256}};
    std::string strData;
    EngineResult resArtifact =
        readActiveLearningArtifact(strProjectId, jsArtifact, strData);
    if (resArtifact.m_nStatus != 200) {
        return resArtifact;
    }
    const Json jsArtifactInfo = resArtifact.m_jsBody;

    // 7) 只读、有界格式检查；格式问题属于 200 的 inspection.status，不是传输错误。
    Json jsParsed;
    try {
        jsParsed = sp::engine::inspectActiveLearningFeedback(strData);
    } catch (const std::exception &errorParse) {
        logWarn("engine.active_learning_feedback_parser_failed",
                {{"package_id", strPackageId}, {"error", errorParse.what()}});
        return activeLearningError(500, "internal_error", "反馈检查失败");
    }
    if (!hasActiveLearningContractShape(jsParsed)) {
        logWarn("engine.active_learning_feedback_contract_shape_invalid",
                {{"package_id", strPackageId}});
        return activeLearningError(500, "internal_error", "反馈检查失败");
    }

    // 8) 固定引用与保守分类：artifact 是本次读取事实，registration 只是“未检查”，
    //    不声称反馈未登记，也不生成 evidence_id。旧检查响应不暴露内部 blob_id；
    //    证据归一化单元需要它做 object guard，故只在那边保留。
    Json jsArtifactOut = jsArtifactInfo;
    jsArtifactOut.erase("blob_id");
    jsParsed["artifact"] = std::move(jsArtifactOut);
    jsParsed["registration"] = {{"state", "not_checked"}, {"evidence_id", nullptr}};
    jsParsed["inspection"]["plannable"] = false;
    jsParsed["inspection"]["plannable_reason"] = "inspection_only_no_registration";
    jsParsed["comparability"] = "not_evaluated";
    jsParsed["authority"] = "not_verified";

    EngineResult result{200, std::move(jsParsed)};
    result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
    return result;
}

EngineResult DistributedEngine::listVersions(const std::string &strProjectId,
                                             const std::string &strPackageId, int nLimit,
                                             const std::string &strCursor, bool bCanWrite) {
    // 游标格式先于包查找校验：非法游标一律 400（api.md 边界行为）。
    // 无游标时从最大可能版本号（u64 最大值）起：不能从发布头起，否则高于发布头的
    // 草稿版本会被整体跳过（草稿也必须能被写令牌枚举）。
    uint64_t u64Cursor = std::numeric_limits<uint64_t>::max();
    if (!strCursor.empty()) {
        std::string strDecoded;
        if (!base64UrlDecode(strCursor, strDecoded)) {
            return {400, {{"error", {{"code", "invalid_request"}, {"message", "cursor 不合法"}}}}};
        }
        try {
            u64Cursor = static_cast<uint64_t>(std::stoull(strDecoded));
        } catch (const std::exception &) {
            return {400, {{"error", {{"code", "invalid_request"}, {"message", "cursor 不合法"}}}}};
        }
    }
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    const PackageStore packageEntry = packageFromJson(*optPackage);
    if (packageEntry.m_strProjectId != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    std::vector<std::string> vAll;
    if (!m_meta->listPackageVersionsChecked(strPackageId, vAll)) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                  {"message", "版本列表读取不完整，请重试"}}}}};
    }
    // 先收集全部符合条件的版本（倒序），再切片：只有确实存在下一页时才返回游标，
    // 否则恰好满页的末页会错误地给出一个取不回任何内容的游标。
    std::vector<VersionStore> vEligible;
    for (auto iterVersion = vAll.rbegin(); iterVersion != vAll.rend(); ++iterVersion) {
        VersionStore version = versionFromJson(*iterVersion);
        if (version.m_strState == "DELETED" || version.m_strState == "PURGED") {
            continue;
        }
        // 草稿只对写令牌可见：读令牌下 DRAFT 不出现在列表中。
        if (version.m_strState != "PUBLISHED" && !bCanWrite) {
            continue;
        }
        if (version.m_u64Version >= u64Cursor) {
            continue;  // 版本号降序遍历，跳过已翻过的页
        }
        vEligible.push_back(version);
    }
    Json jsItems = Json::array();
    for (int nIndex = 0; nIndex < static_cast<int>(vEligible.size()) && nIndex < nLimit;
         ++nIndex) {
        jsItems.push_back(
            versionToJson(vEligible[static_cast<size_t>(nIndex)],
                          packageEntry.m_u64LatestVersion, false));
    }
    Json jsNext = nullptr;
    if (static_cast<int>(vEligible.size()) > nLimit && !jsItems.empty()) {
        const uint64_t u64LastVersion = jsItems.back().value("version", 0ULL);
        jsNext = base64UrlEncode(std::to_string(u64LastVersion));
    }
    return {200, {{"items", jsItems}, {"next_cursor", jsNext},
                  {"latest_version", packageEntry.m_u64LatestVersion}}};
}

EngineResult DistributedEngine::deleteVersion(const std::string &strProjectId,
                                              const std::string &strPackageId, int nVersion) {
    invalidatePackageTotal(strProjectId);
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value() || packageFromJson(*optPackage).m_strProjectId != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    const auto optRaw = m_meta->getPackageVersion(strPackageId,
                                                   static_cast<uint64_t>(nVersion));
    if (!optRaw.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    VersionStore version = versionFromJson(*optRaw);
    if (version.m_strState == "DELETED" || version.m_strState == "PURGED") {
        // 已是墓碑：幂等 204，且不重设删除时间（apply 同样保持幂等，这里只是省一次提交）。
        return {204, Json()};
    }
    // 删除走字段级墓碑命令。
    // - 旧实现把 Leader 预读的整份版本记录写回，含旧 Manifest 与旧 latest_version；
    // 与 setManifest 或 publish 交错时会用陈旧清单覆盖刚写入的新清单。
    // - 新命令只带定位与 deleted_at，apply 以当前记录为底落盘。
    const auto optCommit = commit(cmd::encodeDeletePackageVersion(
        strProjectId, strPackageId, version.m_u64Version, nowRfc3339()));
    if (!optCommit.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "版本墓碑未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optCommit, "delete_package_version 结果");
    } catch (const std::exception &) {
        // 坏结果不得当成删除成功：调用方会据此认为版本不可见。
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "版本墓碑结果不可解析"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        const std::string strCode = jsApply.value("code", std::string());
        if (strCode == "not_found") {
            return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
        }
        if (strCode == "referenced_by_training_snapshot" ||
            strCode == "referenced_by_quality_flow" ||
            strCode == "referenced_by_ai_task" || strCode == "forbidden") {
            return {strCode == "forbidden" ? 403 : 409,
                    {{"error", {{"code", strCode}, {"message", jsApply.value("message", "版本受引用保护")}}}}};
        }
        // 落盘失败与提交侧命令版本门控（集群尚未全体支持 cv=3）都按不可用处理，
        // 不回落到旧 put_package_version——半套协议会重新引入整份写回的覆盖窗口。
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "版本墓碑未生效"}}}}};
    }
    Metrics::instance().increment("sp_versions_deleted_total");
    return {204, Json()};
}

// ---- 检索 ----

namespace {

// 过滤条件指纹：游标绑定产生它的过滤条件，换条件复用旧游标必须被拒绝。
std::string packageFilterFingerprint(const PackageQuery &query) {
    Json jsFilter = {{"device", query.m_optDevice.has_value() ? Json(*query.m_optDevice)
                                                              : Json(nullptr)},
                     {"task", query.m_optTask.has_value() ? Json(*query.m_optTask)
                                                          : Json(nullptr)},
                     {"from", query.m_optFrom.has_value() ? Json(*query.m_optFrom)
                                                          : Json(nullptr)},
                     {"to", query.m_optTo.has_value() ? Json(*query.m_optTo) : Json(nullptr)},
                     {"tags", query.m_mapTags}};
    return sha256Hex(canonicalJson(jsFilter)).substr(0, 16);
}

}  // namespace

EngineResult DistributedEngine::listPackages(const std::string &strProjectId,
                                             const PackageQuery &query) {
    // 每个包返回满足过滤条件的最高已发布未删除版本，按包 ID 升序分页，
    // 游标为包 ID 下界。
    // 游标对外是不透明值，用 base64url 包装，客户端不解析；消费前必须解码回包 ID，
    // 直接用密文比较会让第二页永远取不到。
    // 载荷是“<过滤指纹>:<包 ID 下界>”：指纹固定住产生该游标的过滤条件，
    // 换了过滤条件复用旧游标一律 400，否则会静默返回错误的页（漏条或重复）。
    std::string strFilterPrint = packageFilterFingerprint(query);
    std::string strCursorId;
    if (query.m_optCursor.has_value() && !query.m_optCursor->empty()) {
        std::string strDecoded;
        if (!base64UrlDecode(*query.m_optCursor, strDecoded)) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "cursor 不合法"}}}}};
        }
        const size_t nColon = strDecoded.find(':');
        if (nColon == std::string::npos) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "cursor 不合法"}}}}};
        }
        if (strDecoded.substr(0, nColon) != strFilterPrint) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "cursor 与当前过滤条件不匹配"}}}}};
        }
        strCursorId = strDecoded.substr(nColon + 1);
    }
    std::vector<std::pair<std::string, std::string>> vCandidates;  // (pkg_id, pkg_json)
    // 索引驱动分页：从 pkgidx 按本项目取候选包 ID，键序即包 ID 升序，无需再排序。
    // 扫描硬上限为 10 倍 limit，钉死单请求的内存与扫描量。
    // 旧实现全量扫 package/、把每个候选包的全部版本读进内存、再累积整项目候选后排序切片，
    // 内存与 CPU 都没有上界。
    const int nMaxCandidates = std::max(query.m_nLimit, 1) * 10;
    const MetaState::IdPage page =
        m_meta->listPackageIdsByProject(strProjectId, strCursorId, nMaxCandidates);
    if (page.m_bError) {
        // 索引读失败：返回部分列表等于告诉客户端"已经是最后一页"，尾部数据会被永久跳过。
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "列表读取不完整，请重试"}}}}};
    }
    std::string strLastCandidateId;  // 最后**评估到**的候选包 ID（触顶游标基准）
    for (const std::string &strCandidateId : page.m_vIds) {
        strLastCandidateId = strCandidateId;
        // 点查主记录：索引只是"存在性 + 顺序"载体，正文永远以主记录为准。
        const auto optPackageJson = m_meta->getPackageMeta(strCandidateId);
        if (!optPackageJson.has_value()) {
            continue;  // 索引陈旧（主记录已删）：跳过，不猜
        }
        const PackageStore packageEntry = packageFromJson(*optPackageJson);
        // 跳过项目记录与损坏记录（package_id 为空或与索引不符），
        // 否则列表会把项目记录当成一个无 ID 的包返回给客户端。
        if (packageEntry.m_strPackageId.empty() || packageEntry.m_strPackageId != strCandidateId ||
            packageEntry.m_strProjectId != strProjectId) {
            continue;
        }
        vCandidates.emplace_back(packageEntry.m_strPackageId, *optPackageJson);
    }

    Json jsItems = Json::array();
    std::string strLastPackage;      // 最后**命中并收入本页**的包 ID（游标基准）
    int nCount = 0;
    bool bHasMore = false;
    // 采集时间筛选按**时间点**比较，不按字符串：不同 UTC 偏移或小数秒的同一时刻必须等价。
    //
    // - 边界必须是 RFC 3339；非法边界是请求错误，不静默忽略（否则调用方以为已筛选）。
    // - parseRfc3339 只把整秒放进 TimePoint，这里保留原文本的小数数字串并按数值比较：
    //   不把小数秒加回 TimePoint，避免在 TimePoint::max 附近溢出，也不截断到固定位数。
    struct CaptureInstant {
        TimePoint m_tpSecond;
        std::string m_strFraction;  // 去尾零后的十进制数字；空串表示 0
    };
    const auto fnParseInstant = [](const std::string &strText)
        -> std::optional<CaptureInstant> {
        const std::optional<TimePoint> optSecond = parseRfc3339(strText);
        if (!optSecond.has_value()) {
            return std::nullopt;
        }
        CaptureInstant instant;
        instant.m_tpSecond = *optSecond;
        if (strText.size() > 20 && strText[19] == '.') {
            for (size_t nIndex = 20; nIndex < strText.size() && strText[nIndex] >= '0' &&
                                      strText[nIndex] <= '9'; ++nIndex) {
                instant.m_strFraction.push_back(strText[nIndex]);
            }
            while (!instant.m_strFraction.empty() && instant.m_strFraction.back() == '0') {
                instant.m_strFraction.pop_back();
            }
        }
        return instant;
    };
    // 同一秒内按小数数字串右补 '0' 比较，长度不同也按数值处理（0.5 == 0.50）。
    const auto fnCompareInstant = [](const CaptureInstant &lhs, const CaptureInstant &rhs) {
        if (lhs.m_tpSecond < rhs.m_tpSecond) {
            return -1;
        }
        if (rhs.m_tpSecond < lhs.m_tpSecond) {
            return 1;
        }
        const size_t nDigits = std::max(lhs.m_strFraction.size(), rhs.m_strFraction.size());
        for (size_t nIndex = 0; nIndex < nDigits; ++nIndex) {
            const char chLeft =
                nIndex < lhs.m_strFraction.size() ? lhs.m_strFraction[nIndex] : '0';
            const char chRight =
                nIndex < rhs.m_strFraction.size() ? rhs.m_strFraction[nIndex] : '0';
            if (chLeft < chRight) {
                return -1;
            }
            if (chRight < chLeft) {
                return 1;
            }
        }
        return 0;
    };
    std::optional<CaptureInstant> optFrom;
    if (query.m_optFrom.has_value()) {
        optFrom = fnParseInstant(*query.m_optFrom);
        if (!optFrom.has_value()) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "from 必须是 RFC 3339 时间"}}}}};
        }
    }
    std::optional<CaptureInstant> optTo;
    if (query.m_optTo.has_value()) {
        optTo = fnParseInstant(*query.m_optTo);
        if (!optTo.has_value()) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "to 必须是 RFC 3339 时间"}}}}};
        }
    }
    for (const auto &[strPackageId, strPackageJson] : vCandidates) {
        const PackageStore packageEntry = packageFromJson(strPackageJson);
        // 取满足过滤条件的最高已发布版本。
        std::optional<VersionStore> optBest;
        std::vector<std::string> vPackageVersions;
        if (!m_meta->listPackageVersionsChecked(strPackageId, vPackageVersions)) {
            return {503, {{"error", {{"code", "database_unavailable"},
                                      {"message", "版本列表读取不完整，请重试"}}}}};
        }
        for (const std::string &strVersionJson : vPackageVersions) {
            VersionStore version = versionFromJson(strVersionJson);
            if (version.m_strState != "PUBLISHED") {
                continue;
            }
            if (!version.m_optManifest.has_value()) {
                continue;
            }
            const Json &jsMetadata = (*version.m_optManifest).contains("metadata")
                                         ? (*version.m_optManifest)["metadata"]
                                         : Json::object();
            // 设备/任务/时间/标签过滤（与既有语义一致）。
            if (query.m_optDevice.has_value() &&
                stringOrEmpty(jsMetadata, "device") != *query.m_optDevice) {
                continue;
            }
            if (query.m_optTask.has_value() &&
                stringOrEmpty(jsMetadata, "task") != *query.m_optTask) {
                continue;
            }
            const std::string strCaptured = stringOrEmpty(jsMetadata, "captured_at");
            if (optFrom.has_value() || optTo.has_value()) {
                // 无筛选时不解析，旧记录原样返回；有筛选时无法解析的记录不能证明落在
                // 区间内，统一排除而不是用字符串碰巧比较。
                const auto optCaptured = fnParseInstant(strCaptured);
                if (!optCaptured.has_value()) {
                    continue;
                }
                if (optFrom.has_value() && fnCompareInstant(*optCaptured, *optFrom) < 0) {
                    continue;
                }
                if (optTo.has_value() && fnCompareInstant(*optCaptured, *optTo) >= 0) {
                    continue;
                }
            }
            bool bTagsMatch = true;
            for (const auto &[strKey, strValue] : query.m_mapTags) {
                if (!jsMetadata.contains("tags") ||
                    jsMetadata["tags"].value(strKey, "") != strValue) {
                    bTagsMatch = false;
                    break;
                }
            }
            if (!bTagsMatch) {
                continue;
            }
            if (!optBest.has_value() || version.m_u64Version > optBest->m_u64Version) {
                optBest = version;
            }
        }
        if (!optBest.has_value()) {
            continue;  // 过滤不命中：不计入 limit，也不推进游标基准
        }
        if (nCount >= query.m_nLimit) {
            // 命中数已达 limit+1：确实还有下一页。游标停在最后一个已返回的包，
            // 下一页从它之后续扫（会重新评估当前这条，不会漏）。
            bHasMore = true;
            break;
        }
        const Json &jsMetadata = (*optBest->m_optManifest).contains("metadata")
                                     ? (*optBest->m_optManifest)["metadata"]
                                     : Json::object();
        Json jsTags = jsMetadata.contains("tags") ? jsMetadata["tags"] : Json::object();
        // 目录展示用的可选名称与条目数：name 取自清单 metadata 的自由字段，旧包为空；
        // entry_count 取当前命中版本的清单长度。
        const Json &jsEntries = (*optBest->m_optManifest).contains("entries")
                                    ? (*optBest->m_optManifest)["entries"]
                                    : Json::array();
        // 数据集类型：没有 source 的版本是原始数据集，由上传文件组装；
        // 有 source 的是转换数据集，由 Worker 产出并指向输入包与版本。
        // 旧版本没有 source 字段，按 raw 处理。
        const Json jsSource = optBest->m_optSource.has_value() ? *optBest->m_optSource : Json(nullptr);
        const bool bDerived = jsSource.is_object() && jsSource.contains("package_id");
        jsItems.push_back({{"package_id", strPackageId},
                           {"name", stringOrEmpty(jsMetadata, "name")},
                           {"entry_count", jsEntries.is_array() ? jsEntries.size() : 0},
                           {"kind", bDerived ? "derived" : "raw"},
                           {"source_package_id", bDerived
                                                     ? jsSource.value("package_id", Json(nullptr))
                                                     : Json(nullptr)},
                           {"source_version", bDerived
                                                  ? jsSource.value("version", Json(nullptr))
                                                  : Json(nullptr)},
                           {"version", optBest->m_u64Version},
                           {"latest_version", packageEntry.m_u64LatestVersion},
                           {"device", stringOrEmpty(jsMetadata, "device")},
                           {"task", stringOrEmpty(jsMetadata, "task")},
                           {"captured_at", jsMetadata.contains("captured_at")
                                               ? jsMetadata["captured_at"]
                                               : Json(nullptr)},
                           {"tags", jsTags},
                           {"published_at", optBest->m_strPublishedAt.has_value()
                                                ? Json(*optBest->m_strPublishedAt)
                                                : Json(nullptr)}});
        strLastPackage = strPackageId;
        ++nCount;
    }
    std::string strNextCursorId = strLastPackage;
    if (!bHasMore && page.m_bHasMore) {
        // 扫描触顶而命中不足：索引后面还有候选，必须给出游标推进，
        // 否则低选择性过滤下客户端拿不到剩余数据。
        // 游标取最后评估到的候选包 ID，不用最后命中项：后者会让游标原地不动、翻页死循环。
        bHasMore = true;
        strNextCursorId = strLastCandidateId;
    }
    Json jsNext = nullptr;
    // 只有确实还有下一条候选时才发出游标：切片时多收集一条即可判定。
    // 否则恰好满页的末页会给出取不到内容的游标。游标里带过滤指纹。
    if (bHasMore && !strNextCursorId.empty()) {
        jsNext = base64UrlEncode(strFilterPrint + ":" + strNextCursorId);
    }
    Json jsBody = {{"items", jsItems}, {"next_cursor", jsNext}};
    if (query.m_bIncludeTotal) {
        // total 是项目级未过滤包数；只有首页/无过滤条件时才有定义，避免把
        // “全项目计数”误当成过滤结果数。opt-in 的 O(P) 主记录点查，刻意不做默认。
        const bool bHasFilter = query.m_optDevice.has_value() || query.m_optTask.has_value() ||
                                query.m_optFrom.has_value() || query.m_optTo.has_value() ||
                                !query.m_mapTags.empty();
        if (query.m_optCursor.has_value() || bHasFilter) {
            jsBody["total"] = nullptr;
        } else {
            int64_t nTotal = 0;
            bool bTotalOk = true;
            std::string strAfterId;
            while (true) {
                const MetaState::IdPage idPage =
                    m_meta->listPackageIdsByProject(strProjectId, strAfterId, 1000);
                if (idPage.m_bError) {
                    bTotalOk = false;
                    break;
                }
                for (const std::string &strId : idPage.m_vIds) {
                    const auto optMeta = m_meta->getPackageMeta(strId);
                    if (!optMeta.has_value()) continue;
                    try {
                        const Json jsMeta = parseJsonStrict(*optMeta, "PackageStore");
                        if (jsMeta.value("package_id", "") != strId ||
                            jsMeta.value("project_id", "") != strProjectId) {
                            continue;
                        }
                    } catch (const std::exception &) {
                        continue;  // 损坏记录不计入总数；列表本身也会跳过它。
                    }
                    // 与列表可见性一致：至少有一个 PUBLISHED 且带 Manifest 的版本。
                    std::vector<std::string> vVersions;
                    if (!m_meta->listPackageVersionsChecked(strId, vVersions)) {
                        bTotalOk = false;
                        break;
                    }
                    bool bVisible = false;
                    for (const std::string &strVersionJson : vVersions) {
                        try {
                            const VersionStore version = versionFromJson(strVersionJson);
                            if (version.m_strState == "PUBLISHED" &&
                                version.m_optManifest.has_value()) {
                                bVisible = true;
                                break;
                            }
                        } catch (const std::exception &) {
                            // 损坏版本跳过；列表同样忽略。
                        }
                    }
                    if (bVisible) ++nTotal;
                }
                if (!bTotalOk) break;
                if (!idPage.m_bHasMore || idPage.m_vIds.empty()) break;
                strAfterId = idPage.m_vIds.back();
            }
            jsBody["total"] = bTotalOk ? Json(nTotal) : Json(nullptr);
        }
    }
    return {200, jsBody};
}


// 清掉该项目的可见包总数缓存。
void DistributedEngine::invalidatePackageTotal(const std::string &strProjectId) {
    std::lock_guard<std::mutex> lkSummary(m_mtxProjectSummary);
    m_mapPackageTotal.erase(strProjectId);
}

// 清掉该项目的转换任务统计缓存。
void DistributedEngine::invalidateConversionCounts(const std::string &strProjectId) {
    std::lock_guard<std::mutex> lkSummary(m_mtxProjectSummary);
    m_mapConversionCounts.erase(strProjectId);
}

// 汇总项目的可见包数与各状态转换任务数。
//
// - 包总数与转换统计各自带 TTL 的内存缓存，发布、删除与创建时显式失效。
// - 包总数的冷路径复用 include_total 的判定；缓存 5 分钟。
// - 任一次索引或记录读取失败都返回 503，不返回部分计数。
// - 计数只用于展示，不作业务判定依据。
EngineResult DistributedEngine::projectSummary(const std::string &strProjectId) {
    constexpr int64_t kPackageTotalTtlMs = 300'000;
    constexpr int64_t kConversionCountsTtlMs = 15'000;
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();

    int64_t nPackagesTotal = 0;
    bool bPackageTotalCached = false;
    {
        std::lock_guard<std::mutex> lkSummary(m_mtxProjectSummary);
        const auto itTotal = m_mapPackageTotal.find(strProjectId);
        if (itTotal != m_mapPackageTotal.end() &&
            i64Now - itTotal->second.second < kPackageTotalTtlMs) {
            nPackagesTotal = itTotal->second.first;
            bPackageTotalCached = true;
        }
    }
    if (!bPackageTotalCached) {
        // 可见包总数复用 include_total 的同一判定；发布/删除时显式失效，
        // 冷路径在 5 分钟内只发生一次。
        PackageQuery queryPackages;
        queryPackages.m_nLimit = 1;
        queryPackages.m_bIncludeTotal = true;
        const EngineResult resPackages = listPackages(strProjectId, queryPackages);
        if (resPackages.m_nStatus != 200) return resPackages;
        const Json jsTotal = resPackages.m_jsBody.contains("total")
                                 ? resPackages.m_jsBody["total"]
                                 : Json(nullptr);
        if (!jsTotal.is_number_unsigned() && !jsTotal.is_number_integer()) {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "包总数读取不完整，请重试"}}}}};
        }
        nPackagesTotal = jsTotal.get<int64_t>();
        std::lock_guard<std::mutex> lkSummary(m_mtxProjectSummary);
        m_mapPackageTotal[strProjectId] = {nPackagesTotal, i64Now};
    }

    Json jsCounts;
    bool bCountsCached = false;
    {
        std::lock_guard<std::mutex> lkSummary(m_mtxProjectSummary);
        const auto itCounts = m_mapConversionCounts.find(strProjectId);
        if (itCounts != m_mapConversionCounts.end() &&
            i64Now - itCounts->second.second < kConversionCountsTtlMs) {
            jsCounts = itCounts->second.first;
            bCountsCached = true;
        }
    }
    if (!bCountsCached) {
        jsCounts = {{"QUEUED", 0}, {"RUNNING", 0}, {"SUCCEEDED", 0},
                    {"FAILED", 0}, {"CANCELED", 0}};
        std::string strAfterId;
        while (true) {
            const MetaState::IdPage page =
                m_meta->listConversionIdsByProject(strProjectId, strAfterId, 1000);
            if (page.m_bError) {
                return {503, {{"error", {{"code", "database_unavailable"},
                                         {"message", "转换统计读取不完整，请重试"}}}}};
            }
            for (const std::string &strTaskId : page.m_vIds) {
                const auto optRaw = m_meta->getConversion(strTaskId);
                if (!optRaw.has_value()) continue;
                try {
                    const Json jsTask = parseJsonStrict(*optRaw, "task");
                    if (stringOrEmpty(jsTask, "project_id") != strProjectId) continue;
                    const std::string strState = stringOrEmpty(jsTask, "state");
                    if (jsCounts.contains(strState)) {
                        jsCounts[strState] = jsCounts[strState].get<int64_t>() + 1;
                    }
                } catch (const std::exception &) {
                    // 损坏记录跳过；列表也不会展示它。
                }
            }
            if (!page.m_bHasMore || page.m_vIds.empty()) break;
            strAfterId = page.m_vIds.back();
        }
        std::lock_guard<std::mutex> lkSummary(m_mtxProjectSummary);
        m_mapConversionCounts[strProjectId] = {jsCounts, i64Now};
    }

    return {200, {{"packages_total", nPackagesTotal}, {"conversions", jsCounts}}};
}

// ---- 转换任务 ----
// 任务记录存于 RocksDB tasks CF；领取经 Raft 提交，保证多个 Worker 不重复领取。


EngineResult DistributedEngine::createConversion(const std::string &strProjectId,
                                                 const std::string &strIdempotencyKey,
                                                 const std::string &strSourcePackageId,
                                                 int nSourceVersion,
                                                 const std::string &strConverter,
                                                 const Json &jsParameters) {
    invalidateConversionCounts(strProjectId);
    // 幂等键按操作与资源分域：同一幂等键在不同包上互不影响。
    const std::string strScopedKey =
        scopeIdempotencyKey("conversion", strSourcePackageId, strIdempotencyKey);
    // 指纹由业务输入统一计算，并随命令写入状态机记录。
    const std::string strFingerprint = idempotencyFingerprint(
        Json{{"source_package_id", strSourcePackageId},
             {"source_version", nSourceVersion},
             {"converter", strConverter},
             {"parameters", jsParameters}});
    if (const auto optCached = m_meta->getIdempotency(strProjectId, strScopedKey);
        optCached.has_value()) {
        const auto optRecord = m_meta->getIdempotencyRecord(strProjectId, strScopedKey);
        if (optRecord.has_value() && stringOrEmpty(*optRecord, "fingerprint") != "" &&
            stringOrEmpty(*optRecord, "fingerprint") != strFingerprint) {
            return {409, Json{{"error", {{"code", "idempotency_conflict"},
                                             {"message", "同一幂等键的请求内容不同"}}}}};
        }
        EngineResult resReplay;
        resReplay.m_nStatus = optCached->first;
        resReplay.m_jsBody = parseJsonStrict(optCached->second, "replay");
        return resReplay;
    }
    // 输入版本必须存在、属本项目且已发布。
    // 输入包归属不一致按不存在处理，不泄露他项目资源的存在性。
    // 来源包不存在属路径级错误，与其他接口一致返回 404，不伪装成 409 invalid_state。
    const auto optPkgRaw = readPackageMetaStrict(*m_meta, strSourcePackageId);
    if (!optPkgRaw.has_value() ||
        packageFromJson(*optPkgRaw).m_strProjectId != strProjectId) {
        return {404, {{"error", {{"code", "not_found"},
                                 {"message", "源数据包不存在"}}}}};
    }
    const auto optRaw = m_meta->getPackageVersion(strSourcePackageId,
                                                   static_cast<uint64_t>(nSourceVersion));
    if (!optRaw.has_value()) {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "输入版本不存在、未发布或已删除"}}}}};
    }
    VersionStore version = versionFromJson(*optRaw);
    if (version.m_strState != "PUBLISHED") {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "输入版本不存在、未发布或已删除"}}}}};
    }
    // QC 前置闸门：lerobot-event-qc 的输入必须是 HDF5 内转产生的 READY LeRobot 版本，
    // 即 converted_by=hdf5-to-lerobot-v3、source 指向 HDF5 归档、转换报告含 hdf5_digest
    // 与 lerobot_digest。
    // 缺任一项在任务创建前拒绝，并给出未标准化原因。
    // 它不是 QC 的第四种判定，也不进入 PASS/REVIEW/REJECT 聚合。
    if (strConverter == "lerobot-event-qc") {
        if (!version.m_optManifest.has_value()) {
            return {409, {{"error", {{"code", "invalid_state"},
                                     {"message", "输入版本缺少 Manifest，无法进行 QC"}}}}};
        }
        const std::string strGate = checkUpstreamDerivation(
            *version.m_optManifest, version.m_optSource.value_or(Json::object()), strProjectId);
        if (!strGate.empty()) {
            return {422, {{"error", {{"code", "qc_not_standardized"},
                                     {"message", "QC 输入未标准化：" + strGate}}}}};
        }
    }
    TaskRecord task;
    task.m_strTaskId = randomId();
    task.m_strKind = "conversion";
    task.m_eState = TaskState::kPending;
    task.i64UpdatedAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
    // 任务参数存于任务记录之外，避免在 TaskRecord 里塞 JSON：用 meta CF 的规范键。
    const std::string strCreatedAt = nowRfc3339();
    const std::string strTaskJson =
        taskJson(task, strProjectId, strSourcePackageId, nSourceVersion, strConverter,
                 jsParameters, "", "", 0, "QUEUED", strCreatedAt, "", "");
    // 任务状态与幂等记录在同一次 apply 的同一批内落盘：同键并发只创建一个任务，
    // 崩溃也不会出现响应已缓存但任务未落盘。
    const auto optResult = commit(withIdempotencyCreatedAt(
        withIdempotencyFingerprint(
            cmd::encodePutConversion(task.m_strTaskId, strTaskJson, strProjectId, strScopedKey,
                                     201, strTaskJson),
            strFingerprint),
        epochMsNow()));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "转换任务未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "put_conversion 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "转换任务未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "转换任务未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut;
    resOut.m_nStatus = 201;
    resOut.m_jsBody = jsApply.value("response", Json::object());
    Metrics::instance().increment("sp_conversions_created_total");
    return resOut;
}

EngineResult DistributedEngine::listConversions(const std::string &strProjectId,
                                                const std::string &strStateFilter,
                                                const std::string &strPackageFilter,
                                                int nLimit, const std::string &strCursor) {
    // 游标是上一页最后一个任务的 task_id（convidx 键序 → task_id 字典序，顺序稳定）。
    std::string strAfter;
    if (!strCursor.empty() && !base64UrlDecode(strCursor, strAfter)) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "cursor 不合法"}}}}};
    }
    // 按本项目 convidx 取候选任务 ID，键序即 task_id 升序，无需再排序。
    // 状态与来源包过滤是后置的，会跳过不命中的候选，因此按命中数计 limit+1，
    // 并设扫描硬上限为 10 倍 limit；触顶时游标停在最后评估到的候选，保证推进。
    // 旧实现全量扫 task/conv/ 并跨项目解析每条 JSON，成本随全库任务数线性恶化。
    const int nMaxCandidates = std::max(nLimit, 1) * 10;
    const MetaState::IdPage page =
        m_meta->listConversionIdsByProject(strProjectId, strAfter, nMaxCandidates);
    if (page.m_bError) {
        // 同 listPackages：读取失败不得伪装成"本页即末页"。
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "列表读取不完整，请重试"}}}}};
    }
    Json jsItems = Json::array();
    bool bHasMore = false;
    std::string strLastEvaluated;
    for (const std::string &strTaskId : page.m_vIds) {
        strLastEvaluated = strTaskId;
        const auto optRaw = m_meta->getConversion(strTaskId);
        if (!optRaw.has_value()) {
            continue;  // 索引陈旧（主记录已删）：跳过
        }
        Json js;
        try {
            js = parseJsonStrict(*optRaw, "task");
        } catch (const std::exception &) {
            continue;
        }
        // 归属以主记录为准（索引项目段只用于过滤，防御性地再核一次）。
        if (stringOrEmpty(js, "project_id") != strProjectId) {
            continue;
        }
        if (!strStateFilter.empty() && stringOrEmpty(js, "state") != strStateFilter) {
            continue;
        }
        if (!strPackageFilter.empty() &&
            stringOrEmpty(js, "source_package_id") != strPackageFilter) {
            continue;
        }
        if (static_cast<int>(jsItems.size()) >= nLimit) {
            // 命中已满页且又遇到一条合格候选：确实还有下一页，游标停在最后一个已返回的任务。
            bHasMore = true;
            break;
        }
        jsItems.push_back(js);
    }
    std::string strNextId;
    if (bHasMore && !jsItems.empty()) {
        // 命中已满页且又遇到一条合格候选：游标停在最后一个已返回的任务，排他续扫。
        strNextId = stringOrEmpty(jsItems.back(), "task_id");
    } else if (!bHasMore && page.m_bHasMore) {
        // 扫描触顶而过滤后命中不足：游标取最后评估到的候选。
        // 用最后命中项会让游标原地不动、翻页死循环。
        bHasMore = true;
        strNextId = strLastEvaluated;
    } else {
        bHasMore = false;
    }
    Json jsNext = nullptr;
    if (bHasMore && !strNextId.empty()) {
        jsNext = base64UrlEncode(strNextId);
    }
    return {200, {{"items", jsItems}, {"next_cursor", jsNext}}};
}

EngineResult DistributedEngine::getConversion(const std::string &strProjectId,
                                              const std::string &strTaskId) {
    const auto optRaw = m_meta->getConversion(strTaskId);
    if (!optRaw.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "转换任务不存在"}}}}};
    }
    Json js;
    try {
        js = parseJsonStrict(*optRaw, "task");
    } catch (const std::exception &) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "转换任务不存在"}}}}};
    }
    if (stringOrEmpty(js, "project_id") != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "转换任务不存在"}}}}};
    }
    return {200, js};
}

EngineResult DistributedEngine::cancelConversion(const std::string &strProjectId,
                                                 const std::string &strTaskId) {
    invalidateConversionCounts(strProjectId);
    const auto optRaw = m_meta->getConversion(strTaskId);
    if (!optRaw.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "转换任务不存在"}}}}};
    }
    Json js = parseJsonStrict(*optRaw, "task");
    if (stringOrEmpty(js, "project_id") != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "转换任务不存在"}}}}};
    }
    // 排队任务直接取消；运行中任务置 cancel_requested（Worker 心跳可见）。
    if (stringOrEmpty(js, "state") == "QUEUED") {
        js["state"] = "CANCELED";
        js["completed_at"] = nowRfc3339();
    } else if (stringOrEmpty(js, "state") == "RUNNING") {
        js["cancel_requested"] = true;
    }
    // 取消经 Raft 提交落盘，结果以 apply 为准。
    const auto optPropose =
        commit(cmd::encodeTransitionConversion(strProjectId, strTaskId, dumpJson(js)));
    if (!optPropose.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "取消未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optPropose, "transition_conversion 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "取消未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        return {409, {{"error", {{"code", stringOrEmpty(jsApply, "code")},
                                 {"message", stringOrEmpty(jsApply, "message")}}}}};
    }
    Metrics::instance().increment("sp_conversions_canceled_total");
    return {200, jsApply.value("response", Json::object())};
}

EngineResult DistributedEngine::claimConversion(const std::string &strProjectId,
                                                const std::string &strWorkerId) {
    // 旧入口等同于未声明能力的旧 Worker：能领取旧任务；带能力要求的任务在 apply 复核处
    // 被拒（capability_mismatch），不会被降级领取。
    return claimConversion(strProjectId, strWorkerId, Json());
}

EngineResult DistributedEngine::claimConversion(const std::string &strProjectId,
                                                const std::string &strWorkerId,
                                                const Json &jsCapabilities) {
    // 只观察本节点以 Leader 身份受理的已认证轮询（含随后的 204）；Follower 不在本地
    // 冒充 Worker 观测来源。任期变化时 registry 由同一任期键重置。
    const bool bLocalLeader = m_raft == nullptr || m_raft->isLeader();
    if (bLocalLeader && !strWorkerId.empty()) {
        observeQualityWorkerClaim(strProjectId, strWorkerId, jsCapabilities,
                                  m_raft != nullptr ? m_raft->currentTerm() : 0);
    }
    invalidateConversionCounts(strProjectId);
    // 领取裁决进状态机：遍历只为找到候选任务，真正的 QUEUED→RUNNING 条件更新在
    // applyClaimConversion 内原子完成。多个 Worker 并发领取同一任务时只有一个拿到
    // RUNNING，其余得到 conflict。
    // 只扫本项目的 convidx 候选，键序即 task_id 升序，不跨项目全量读 task/conv/。
    // 按 256 一页滚动，直到找到可领取任务或枚举完本项目；CAS 语义不变。
    constexpr int kClaimPage = 256;
    std::string strAfter;
    while (true) {
        const MetaState::IdPage page =
            m_meta->listConversionIdsByProject(strProjectId, strAfter, kClaimPage);
        if (page.m_bError) {
            // 读失败时继续列举会把"读不到"当成"本项目已枚举完"：候选永远领不到，
            // 且没有任何重试信号。整条领取失败返回 503。
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "列表读取不完整，请重试"}}}}};
        }
        for (const std::string &strTaskId : page.m_vIds) {
            const auto optRaw = m_meta->getConversion(strTaskId);
            if (!optRaw.has_value()) {
                continue;  // 索引陈旧：跳过
            }
            Json js;
            try {
                js = parseJsonStrict(*optRaw, "task");
            } catch (const std::exception &) {
                continue;
            }
            if (stringOrEmpty(js, "project_id") != strProjectId ||
                stringOrEmpty(js, "state") != "QUEUED") {
                continue;
            }
            // 能力过滤：任务冻结的 required_capabilities 必须被 Worker 声明覆盖。不匹配
            // 时不提交任何命令，任务保持 QUEUED、不消耗 attempts，继续扫描下一个候选。
            const auto iterRequired = js.find("required_capabilities");
            if (iterRequired != js.end() &&
                !conversionCapabilitiesMatch(*iterRequired, jsCapabilities)) {
                continue;
            }
            js["state"] = "RUNNING";
            js["worker_id"] = strWorkerId;
            js["attempts"] = js.value("attempts", 0) + 1;
            js["started_at"] = nowRfc3339();
            // 租约到期时间：Worker 必须在此前心跳续租，否则维护循环重排或置 FAILED。
            // server_now_ms 与它同源：Worker 只能算到期时间减服务端此刻的差值。
            // 用本机墙钟减服务端绝对时间会因跨主机时钟偏差算错心跳周期，任务被误判超时。
            const int64_t i64ServerNowMs = static_cast<int64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
            js["lease_expires_ms"] =
                i64ServerNowMs + static_cast<int64_t>(m_config.m_nConversionLeaseSeconds) * 1000;
            js["server_now_ms"] = i64ServerNowMs;
            const std::string strJson = dumpJson(js);
            const bool bAnnotatedQualityTask =
                js.value("quality_mode", std::string()) ==
                workflow::kQualityModeAnnotatedMultimodalV1;
            if (bAnnotatedQualityTask) qualityWriteFailpointBeforeCommit("claim");
            // 声明了能力的 Worker 走 cv=10 命令：任务要求、匹配结果与声明来源在同一命令里
            // 可核验；未声明的旧 Worker 仍走旧命令，最低版本保持基线、历史语义不变。
            const bool bDeclaredCapabilities = jsCapabilities.is_object();
            const auto optPropose =
                bDeclaredCapabilities
                    ? commit(cmd::encodeClaimConversionV2(strProjectId, strTaskId, strWorkerId,
                                                          strJson, jsCapabilities))
                    : commit(cmd::encodeClaimConversion(strProjectId, strTaskId, strWorkerId,
                                                        strJson));
            if (!optPropose.has_value()) {
                return {503, {{"error", {{"code", "database_unavailable"},
                                         {"message", "领取未提交"}}}}};
            }
            Json jsApply;
            try {
                jsApply = parseJsonStrict(*optPropose, "领取结果");
            } catch (const std::exception &) {
                return {503, {{"error", {{"code", "database_unavailable"},
                                         {"message", "领取未提交"}}}}};
            }
            if (!jsApply.value("ok", false)) {
                // 本轮竞选失败（任务已被其他 Worker 领取或状态已变）：继续找下一个
                // QUEUED 任务，而不是把"未领到"误报为系统错误。
                continue;
            }
            const Json jsClaimed = jsApply.value("response", Json::object());
            // 领取幂等记录由 applyClaimConversion 在同一次 apply 内写入；
            // 此处不本地直写，避免两步提交在崩溃时分叉。
            return {200, jsClaimed};
        }
        if (!page.m_bHasMore || page.m_vIds.empty()) {
            break;
        }
        strAfter = page.m_vIds.back();
    }
    // 无可领取任务：204（与既有契约一致）。
    EngineResult resEmpty;
    resEmpty.m_nStatus = 204;
    resEmpty.m_jsBody = Json();
    return resEmpty;
}

EngineResult DistributedEngine::heartbeatConversion(const std::string &strProjectId,
                                                    const std::string &strTaskId,
                                                    const std::string &strWorkerId,
                                                    int nProgress) {
    invalidateConversionCounts(strProjectId);
    const auto optRaw = m_meta->getConversion(strTaskId);
    if (!optRaw.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "转换任务不存在"}}}}};
    }
    Json js = parseJsonStrict(*optRaw, "task");
    if (stringOrEmpty(js, "project_id") != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "转换任务不存在"}}}}};
    }
    if (stringOrEmpty(js, "state") != "RUNNING" || stringOrEmpty(js, "worker_id") != strWorkerId) {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "任务不在运行状态或由其他 Worker 持有"}}}}};
    }
    js["progress"] = nProgress;
    // 心跳同时续租：刷新租约到期时间，维护循环据此判定租约是否失效。
    // server_now_ms 与到期时间同源，Worker 只做差值，见 claim 处的说明。
    const int64_t i64ServerNowMs = static_cast<int64_t>(std::chrono::duration_cast<
        std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count());
    js["lease_expires_ms"] =
        i64ServerNowMs + static_cast<int64_t>(m_config.m_nConversionLeaseSeconds) * 1000;
    js["server_now_ms"] = i64ServerNowMs;
    // 心跳进度经 Raft 提交落盘，结果以 apply 为准。
    const auto optPropose =
        commit(cmd::encodeTransitionConversion(strProjectId, strTaskId, dumpJson(js)));
    if (!optPropose.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "心跳未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optPropose, "transition_conversion 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "心跳未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        return {409, {{"error", {{"code", stringOrEmpty(jsApply, "code")},
                                 {"message", stringOrEmpty(jsApply, "message")}}}}};
    }
    return {200, jsApply.value("response", Json::object())};
}

EngineResult DistributedEngine::completeConversion(const std::string &strProjectId,
                                                   const std::string &strTaskId,
                                                   const std::string &strWorkerId,
                                                   const std::string &strResultPackageId,
                                                   int nResultVersion,
                                                   const std::string &strConverterVersion) {
    invalidateConversionCounts(strProjectId);
    if (nResultVersion < 1) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "result_version 必须为正整数"}}}}};
    }
    const auto optRaw = m_meta->getConversion(strTaskId);
    if (!optRaw.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "转换任务不存在"}}}}};
    }
    Json js = parseJsonStrict(*optRaw, "task");
    if (stringOrEmpty(js, "state") != "RUNNING" || stringOrEmpty(js, "worker_id") != strWorkerId) {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "任务不在运行状态或由其他 Worker 持有"}}}}};
    }
    // 结果版本必须存在、属本项目且已发布。这里的预检只做快速失败，
    // 真正的裁决在状态机内：applyTransitionConversion 在同一事务复核归属与状态，
    // 避免并发发布或跨项目结果包绕过校验。
    const auto optResultPkg = readPackageMetaStrict(*m_meta, strResultPackageId);
    if (!optResultPkg.has_value() ||
        packageFromJson(*optResultPkg).m_strProjectId != strProjectId) {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "结果版本不存在、未发布或已删除"}}}}};
    }
    const auto optVersion = m_meta->getPackageVersion(strResultPackageId,
                                                       static_cast<uint64_t>(nResultVersion));
    if (!optVersion.has_value()) {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "结果版本不存在、未发布或已删除"}}}}};
    }
    if (versionFromJson(*optVersion).m_strState != "PUBLISHED") {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "结果版本不存在、未发布或已删除"}}}}};
    }
    js["state"] = "SUCCEEDED";
    js["progress"] = 100;
    js["result_package_id"] = strResultPackageId;
    js["result_version"] = nResultVersion;
    js["converter_version"] = strConverterVersion;
    js["completed_at"] = nowRfc3339();
    // 质检任务在完成时核验报告；结论指标只在报告通过核验且任务落盘后累计一次。
    const bool bQualityTask = js.value("parameters", Json::object()).contains("workflow_round");
    // 故障注入只覆盖新版 QC 模式；旧版 workflow_round 任务与普通转换任务不命中。
    const bool bAnnotatedQualityTask =
        js.value("quality_mode", std::string()) ==
        workflow::kQualityModeAnnotatedMultimodalV1;
    // 本次完成回报是否落在"问题集合超过审核上限"这一条带外结论上。只有它是新语义：
    // 普通核验失败与成功路径的命令形状与升级前逐字节一致。
    bool bExceedReviewLimit = false;
    if (bQualityTask) {
        // 本次回报的转换器版本在核验前冻结进调用参数：不能用任务记录里的旧值，
        // 否则第三腿永远自证一致。
        try {
            js["quality_result"] = verifyWorkflowQc(js, strResultPackageId,
                                                    static_cast<uint64_t>(nResultVersion),
                                                    strConverterVersion);
        }
        catch (const workflow::QcReviewLimitError &errLimit) {
            // 需处理问题超过审核上限：不是普通报告无效，流转进入待人工确认且禁止重试。
            //
            // 这条命令额外带 quality_issue_set_exceeded_review_limit：apply 据此把"超限"
            // 与普通 FAILED 区分开，只补写精确的 error_code 进流转投影（旧日志没有该字段，
            // 重放形状不变）。该字段不改终态、不改取消裁决、不改 HTTP 结果。
            bExceedReviewLimit = true;
            js["state"] = "FAILED";
            js["error_code"] = "quality_issues_exceed_review_limit";
            js["error"] = std::string("需人工处理的问题超过审核上限（") +
                          std::to_string(errLimit.m_u64MustHandleCount) +
                          " > 5000），不允许重试原输入；请更换配置、合并区间或人工拆分";
        }
        catch (const std::exception &errReport) {
            js["state"] = "FAILED";
            js["error_code"] = "quality_report_invalid";
            js["error"] = std::string("检查报告核验失败：") + errReport.what();
            // 报告不可用即进入 QC_FAILED；无论提交是否成功，核验失败事件都已发生。
            workflow::recordQualityQcFailed();
        }
    }

    // 完成经 Raft 提交落盘，结果以 apply 为准。
    //
    // 成功清上一代失败事实是新语义，只在质检任务上请求该字段。
    //
    // - 字段缺省的旧日志继续按旧规则重放：历史回放兼容只保证“同一日志在升级前后得到同一
    //   记录”，不等于证明新旧二进制混跑安全。
    // - 命令版本门控只说明全体成员接受这一版本号，不保证每个 cv=10 成员都实现了
    //   `clear_stale_failure`（旧 cv=10 构建不认识该字段）。因此混跑窗口内同一日志仍可能
    //   被两侧重放出不同流转：混跑风险未闭环，本改动不提供任何混跑安全保证，升级与部署
    //   方案需另行裁决。
    const bool bClearStaleFailure = bQualityTask;
    // 血缘投影在提交前物化：成功后至多携带 conversion + QC 两条已核验事实，由 cv26 apply
    // 在同一写批复核并写 outbox。任何投影失败都在提交前返回，不产生"业务成功但事实丢失"。
    Json vLineageFacts = Json::array();
    lineage::AtomicOutboxGateState lineageGate;
    std::string strLineageGateError;
    if (!lineage::readAtomicOutboxGate(*m_meta, lineageGate, strLineageGateError)) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", strLineageGateError}}}}};
    }
    // §11.1：enabled=false 时不执行新的血缘处理/不累积 outbox；marker 仍要求成功转换
    // 使用精确 cv45。失败/心跳/回收不是生产者，保持历史 cv 与形状。
    const bool bSuccess = stringOrEmpty(js, "state") == "SUCCEEDED";
    const bool bLineageEnabled = lineageGate.m_bEnabled;
    try {
        if (bLineageEnabled && bSuccess) {
            Json jsConversionFact;
            std::string strConversionError;
            bool bConversionReportPresent = false;
            const bool bConversionReady = prepareLineageConversionFact(
                strProjectId, js, strResultPackageId, static_cast<uint64_t>(nResultVersion),
                jsConversionFact, bConversionReportPresent, strConversionError);
            if (bConversionReady) {
                vLineageFacts.push_back(std::move(jsConversionFact));
            } else if (bConversionReportPresent) {
                // 结果版本确实带有 conversion/report.json，但不可读/不一致/投影失败：
                // 不能静默丢掉生产事实，提交前拒绝（QC 任务同样处理）。
                logWarn("engine.lineage_conversion_projection_failed",
                        {{"task_id", strTaskId}, {"error", strConversionError}});
                return {503, {{"error", {{"code", "lineage_projection_unavailable"},
                                         {"message", "转换成功但血缘投影失败，未提交完成回报"}}}}};
            } else {
                // 权威 Manifest 证明没有适用 report：合法普通转换可成功，不伪造 fact。
                logWarn("engine.lineage_conversion_projection_not_applicable",
                        {{"task_id", strTaskId}, {"error", strConversionError}});
            }
            if (bQualityTask && js.contains("quality_result") &&
                js["quality_result"].is_object()) {
                Json jsQcFact;
                std::string strQcError;
                if (!prepareLineageQcFact(strProjectId, js, js["quality_result"], jsQcFact,
                                          strQcError)) {
                    logWarn("engine.lineage_qc_projection_failed",
                            {{"task_id", strTaskId}, {"error", strQcError}});
                    return {503, {{"error", {{"code", "lineage_projection_unavailable"},
                                             {"message", "质检成功但血缘投影失败，未提交完成回报"}}}}};
                }
                vLineageFacts.push_back(std::move(jsQcFact));
            }
        }
    } catch (const std::exception &errorLineage) {
        logWarn("engine.lineage_projection_error",
                {{"task_id", strTaskId}, {"error", errorLineage.what()}});
        return {503, {{"error", {{"code", "lineage_projection_unavailable"},
                                 {"message", "血缘投影异常，未提交完成回报"}}}}};
    }
    // 注入点必须早于本次操作的所有持久化写入（含补偿性血缘投影）：命令未提交即退出。
    if (bAnnotatedQualityTask) qualityWriteFailpointBeforeCommit("complete");
    const uint64_t u64TransitionCv =
        bSuccess ? (lineageGate.m_bMarker ? cmd::kAtomicOutboxCommandVersion
                                         : cmd::kStateConsistencyCommandVersion)
                 : uint64_t{0};
    const auto optPropose =
        commit(cmd::encodeTransitionConversion(
            strProjectId, strTaskId, dumpJson(js), false, -1, std::string(), -1,
            bClearStaleFailure, bExceedReviewLimit, vLineageFacts, u64TransitionCv));
    if (!optPropose.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "完成回报未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optPropose, "transition_conversion 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "完成回报未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        const std::string strCode = stringOrEmpty(jsApply, "code");
        const std::string strMessage = stringOrEmpty(jsApply, "message");
        // 版本/在途成员门控是"现在不能提交"，不是业务冲突：返回 503 且绝不回退到旧
        // 命令版本重试（旧版本没有 outbox 事实，会重新引入丢失生产事实的窗口）。
        if (strCode == "cluster_version_too_old" ||
            strCode == "predecessor_conf_in_flight" ||
            strCode == "node_not_member" ||
            strCode == "lineage_projection_required" ||
            strCode == lineage::kAtomicOutboxRequiredCode) {
            return {503, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
        }
        return {409, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
    }
    Metrics::instance().increment("sp_conversions_succeeded_total");
    // 迟到结果指标不在这里计：本入口在接收转发结果的 Follower 上同样会执行，计在这里
    // 会把一次迟到结果记到 Follower 头上。归属统一在真正完成 propose 的节点上结算
    // （engine_adminqueue.cpp 的本地 commit 与 engine_rpc_backend.cpp 的 onPropose）。
    // 注意：上面的 sp_conversions_succeeded_total 语义与位置保持不变。
    if (bQualityTask && js.contains("quality_result"))
        workflow::recordQualityReportOutcome(js["quality_result"]);
    // outbox 已与任务同批落盘；这里仅做一次兼容性即时排空（失败保留 outbox，由扫描重试）。
    if (bLineageEnabled && !vLineageFacts.empty()) {
        try {
            (void)drainLineageOutbox(strProjectId);
        } catch (const std::exception &errorDrain) {
            logWarn("engine.lineage_outbox_drain_after_commit_failed",
                    {{"task_id", strTaskId}, {"error", errorDrain.what()}});
        }
    }
    return {200, jsApply.value("response", Json::object())};
}

EngineResult DistributedEngine::failConversion(const std::string &strProjectId,
                                               const std::string &strTaskId,
                                               const std::string &strWorkerId,
                                               const std::string &strError) {
    invalidateConversionCounts(strProjectId);
    const auto optRaw = m_meta->getConversion(strTaskId);
    if (!optRaw.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "转换任务不存在"}}}}};
    }
    Json js = parseJsonStrict(*optRaw, "task");
    if (stringOrEmpty(js, "state") != "RUNNING" || stringOrEmpty(js, "worker_id") != strWorkerId) {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "任务不在运行状态或由其他 Worker 持有"}}}}};
    }
    // 已请求停止的任务记为 CANCELED。
    // conversion_cancel_resolution 启用后，终态由状态机按当前记录的 cancel_requested 裁决，
    // 命令一律按 FAILED 提交：这样 worker 归属、租约与结果包校验路径与失败回报一致。
    // 改发 CANCELED 会让 apply 的归属校验因目标不是 RUNNING/SUCCEEDED/FAILED 而被跳过。
    // 标记未启用时保持既有行为：Leader 预读决定命令里的状态，apply 只按命令落盘。
    const bool bCancelResolutionEnabled = m_meta->conversionCancelResolutionEnabled();
    const bool bCanceled = !bCancelResolutionEnabled && js.value("cancel_requested", false);
    js["state"] = bCanceled ? "CANCELED" : "FAILED";
    js["error"] = bCanceled ? Json(nullptr) : Json(strError);
    js["completed_at"] = nowRfc3339();
    // 失败回报经 Raft 提交落盘，结果以 apply 为准。
    const auto optPropose =
        commit(cmd::encodeTransitionConversion(strProjectId, strTaskId, dumpJson(js)));
    if (!optPropose.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "失败回报未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optPropose, "transition_conversion 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "失败回报未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        return {409, {{"error", {{"code", stringOrEmpty(jsApply, "code")},
                                 {"message", stringOrEmpty(jsApply, "message")}}}}};
    }
    // 响应与指标按 apply 的实际最终记录分类，不用 Leader 预读时的 bCanceled。
    // 取消可能在预读之后、apply 之前提交，两者会分叉：记录是 CANCELED 而指标记成失败。
    const Json jsFinal = jsApply.value("response", Json::object());
    const bool bFinalCanceled = stringOrEmpty(jsFinal, "state") == "CANCELED";
    Metrics::instance().increment(bFinalCanceled ? "sp_conversions_canceled_total"
                                                 : "sp_conversions_failed_total");
    return {200, jsFinal};
}
}  // namespace engine
}  // namespace sp
