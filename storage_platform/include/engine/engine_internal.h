#pragma once

/**
 * @file engine_internal.h
 * @brief 引擎实现文件之间共享的无状态 helper。
 *
 * 约束：
 *   - 只放无状态、可跨实现文件复用的函数；DistributedEngine 成员在
 *     `distributed_engine.h` 里声明。
 *   - 时间戳由 Leader 在命令里带入。这里的取时函数只供 Leader 或网关侧填充命令使用，
 *     apply 内不读时钟。
 *   - 幂等记录与命令版本的判定必须与 apply 侧共用同一实现，避免两处对同一条命令的理解
 *     不一致。
 */

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/stream.h"

#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/timeutil.h"
#include "engine/command.h"
#include "engine/keycodec.h"
#include "engine/lineage_adapters.h"
#include "engine/metastate.h"
#include "engine/types.h"

namespace sp {
namespace engine {

constexpr int nMaxPackageVersion = 2147483647;
// 管理列表一次请求的全量排序输入上限。
constexpr size_t kMaxAdminListScanEntries = 100000;
// peer 命令版本刷新间隔（§5.8.4）。
constexpr int64_t kVersionRefreshIntervalMs = 1000;
// scrub 单页条目上限（配合独立带宽限速）。
constexpr size_t kScrubPageEntries = 128;
// 单条 delete_chunks_v2 的条目上限。
constexpr size_t kDeleteChunksBatchMax = 128;

// 分块正文实现：把引擎的按范围读取闭包包装为 ChunkedBody，供接入层逐块拉取。
class ObjectRangeBody : public ChunkedBody {
public:
    explicit ObjectRangeBody(std::function<bool(uint64_t, uint64_t, std::string &)> fnRead)
        : m_fnRead(std::move(fnRead)) {}

    bool readRange(uint64_t u64Offset, uint64_t u64Length, std::string &strOut) override {
        strOut.clear();
        return m_fnRead(u64Offset, u64Length, strOut);
    }

private:
    std::function<bool(uint64_t, uint64_t, std::string &)> m_fnRead;
};

/**
 * @brief 取命令 JSON 的 cv 字段；缺省或非法取值回落到基线。
 *
 * apply 侧与 RPC 提交侧必须使用同一判定，避免两处对"旧命令"的理解不一致。
 */
inline uint64_t commandVersionOf(const Json &jsCommand) {
    const auto iterCv = jsCommand.find("cv");
    if (iterCv == jsCommand.end()) {
        return cmd::kCommandVersionBaseline;
    }
    if (iterCv->is_number_unsigned()) {
        return iterCv->get<uint64_t>();
    }
    if (iterCv->is_number_integer()) {
        const int64_t i64Cv = iterCv->get<int64_t>();
        if (i64Cv > 0) {
            return static_cast<uint64_t>(i64Cv);
        }
    }
    return cmd::kCommandVersionBaseline;
}

/**
 * @brief 组装 apply 结果 JSON：ok、code、message、response 四个字段。
 *
 * @param bFirstExecution 可选；只在首个执行分支为 true，随外层 envelope 追加
 *        `first_execution`。
 * @param bRecheckCreated 可选；复检命令新建代次时为 true，随外层 envelope 追加
 *        `recheck_created`。
 * @param bLateResult 可选；迟到/错任务的完成回报为 true，随外层 envelope 追加
 *        `late_result`。三个标记都**不进入** `response`：既不改回给客户端的业务正文，
 *        也不会被写进幂等记录而在重放时重复出现（重放会重复计指标）。
 */
inline std::string applyResult(bool bOk, const std::string &strCode,
                               const std::string &strMessage, const Json &jsResponse,
                               std::optional<bool> bFirstExecution = std::nullopt,
                               std::optional<bool> bRecheckCreated = std::nullopt,
                               std::optional<bool> bLateResult = std::nullopt) {
    Json js = {{"ok", bOk},
               {"code", strCode},
               {"message", strMessage},
               {"response", jsResponse}};
    if (bFirstExecution.has_value() && *bFirstExecution) js["first_execution"] = true;
    if (bRecheckCreated.has_value() && *bRecheckCreated) js["recheck_created"] = true;
    if (bLateResult.has_value() && *bLateResult) js["late_result"] = true;
    return dumpJson(js);
}

/** @brief 落盘失败专用封装：额外带 storage_failure=true，供 apply 侧区分业务失败。 */
inline std::string applyStorageFailureResult(const std::string &strMessage) {
    Json js = {{"ok", false},
               {"code", "database_unavailable"},
               {"message", strMessage},
               {"response", Json::object()},
               {"storage_failure", true}};
    return dumpJson(js);
}

/**
 * @brief 读取可空字符串字段。
 * @note 不能用 `js.value(key, "")`：键存在但值为 null 时它会抛异常。
 */
inline std::string stringOrEmpty(const Json &jsObject, const char *szKey) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || iterField->is_null()) {
        return std::string();
    }
    return iterField->is_string() ? iterField->get<std::string>() : std::string();
}

// ---- 领取能力匹配（docs/ai-annotation-qc-p1-p2-implementation-plan.md §5.1） ----
//
// Leader 过滤与 apply 复核共用这一份实现：两处对"匹配"的理解必须一致，否则会出现
// Leader 放行而 apply 拒绝的假失败，或 apply 放行而 Leader 永不投递的饥饿任务。

/**
 * @brief Worker 某个字符串能力列表是否包含要求值。
 * @return 字段缺失、非数组或列表不含该值时返回 false。
 */
inline bool capabilityListContains(const Json &jsCapabilities, const char *szField,
                                   const std::string &strRequired) {
    const auto iterField = jsCapabilities.find(szField);
    if (iterField == jsCapabilities.end() || !iterField->is_array()) {
        return false;
    }
    for (const Json &jsItem : *iterField) {
        if (jsItem.is_string() && jsItem.get<std::string>() == strRequired) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Worker 的 converters 列表是否包含该转换器。
 * @param strVersion 任务要求的版本；空串表示任务未要求版本，不比较 Worker 声明的版本。
 * @note 同名的多个条目逐个比较，避免第一条版本不符就漏掉后面的正确声明。
 */
inline bool converterCapabilityContains(const Json &jsCapabilities, const std::string &strName,
                                        const std::string &strVersion) {
    const auto iterField = jsCapabilities.find("converters");
    if (iterField == jsCapabilities.end() || !iterField->is_array()) {
        return false;
    }
    for (const Json &jsItem : *iterField) {
        std::string strItemName;
        std::string strItemVersion;
        if (jsItem.is_string()) {
            strItemName = jsItem.get<std::string>();
        } else if (jsItem.is_object()) {
            strItemName = stringOrEmpty(jsItem, "name");
            strItemVersion = stringOrEmpty(jsItem, "version");
        } else {
            continue;
        }
        if (strItemName != strName) {
            continue;
        }
        if (!strVersion.empty() && strItemVersion != strVersion) {
            continue;
        }
        return true;
    }
    return false;
}

/**
 * @brief 单条转换器要求是否被 Worker 覆盖。
 * @note 兼容字符串（只要求 name）与 `{name, version}` 两种任务形状。
 */
inline bool requiredConverterMatches(const Json &jsCapabilities,
                                     const Json &jsRequiredConverter) {
    if (jsRequiredConverter.is_string()) {
        return converterCapabilityContains(jsCapabilities,
                                           jsRequiredConverter.get<std::string>(), "");
    }
    if (!jsRequiredConverter.is_object()) {
        return false;
    }
    return converterCapabilityContains(jsCapabilities, stringOrEmpty(jsRequiredConverter, "name"),
                                       stringOrEmpty(jsRequiredConverter, "version"));
}

/**
 * @brief 判断 Worker 能力声明是否覆盖任务冻结的能力要求。
 * @param jsRequired     任务记录的 `required_capabilities`；缺失或非对象表示旧任务。
 * @param jsCapabilities Worker 声明的能力集合；null/缺省表示未声明能力的旧 Worker。
 * @return 覆盖返回 true；任务带要求而 Worker 未声明、或任一条目不匹配返回 false。
 * @note 比较是区分大小写的精确字符串匹配。converter 按 name 匹配，任务给出非空 version
 *       时才比较版本。空 required 列表不构成要求，但"键存在"仍要求 Worker 显式声明能力。
 */
inline bool conversionCapabilitiesMatch(const Json &jsRequired, const Json &jsCapabilities) {
    if (!jsRequired.is_object()) {
        return true;  // 旧任务形状：没有能力要求，任何 Worker 可领。
    }
    if (!jsCapabilities.is_object()) {
        return false;  // 任务有要求但 Worker 是未声明能力的旧 Worker。
    }
    const auto iterConverter = jsRequired.find("converter");
    if (iterConverter != jsRequired.end() && !iterConverter->is_null() &&
        !requiredConverterMatches(jsCapabilities, *iterConverter)) {
        return false;
    }
    // 任务侧若把转换器要求写成数组（多转换器），逐条要求全部覆盖。
    const auto iterConverters = jsRequired.find("converters");
    if (iterConverters != jsRequired.end() && iterConverters->is_array()) {
        for (const Json &jsItem : *iterConverters) {
            if (!requiredConverterMatches(jsCapabilities, jsItem)) {
                return false;
            }
        }
    }
    constexpr const char *kListFields[] = {"modes", "report_schema_versions",
                                           "qc_rule_versions", "extractor_versions",
                                           "config_contract_versions"};
    for (const char *szField : kListFields) {
        const auto iterField = jsRequired.find(szField);
        if (iterField == jsRequired.end() || iterField->is_null()) {
            continue;
        }
        if (!iterField->is_array()) {
            return false;  // 形态异常的任务要求不能按"无要求"放行。
        }
        for (const Json &jsItem : *iterField) {
            if (!jsItem.is_string() ||
                !capabilityListContains(jsCapabilities, szField, jsItem.get<std::string>())) {
                return false;
            }
        }
    }
    return true;
}

// 取路径最后一个 '/' 之后的部分；无 '/' 时返回原串（标注 basename 兜底匹配）。
inline std::string basenameOf(const std::string &strPath) {
    const size_t nPos = strPath.find_last_of('/');
    return nPos == std::string::npos ? strPath : strPath.substr(nPos + 1);
}

// 版本记录（versions 的等价表示）。
struct VersionStore {
    std::string m_strPackageId;
    uint64_t m_u64Version = 0;
    uint64_t m_u64ExpectedParent = 0;
    std::string m_strState;
    std::string m_strNote;
    std::string m_strManifestDigest;
    std::optional<Json> m_optSource;
    std::optional<Json> m_optManifest;
    std::string m_strCreatedAt;
    std::optional<std::string> m_strPublishedAt;
    std::optional<std::string> m_strDeletedAt;
};

inline Json versionToJson(const VersionStore &version, uint64_t u64Latest,
                          bool bIncludeManifest = true) {
    Json jsSource = nullptr;
    if (version.m_optSource.has_value()) {
        jsSource = *version.m_optSource;
    }
    Json jsManifest = nullptr;
    if (version.m_optManifest.has_value()) {
        jsManifest = *version.m_optManifest;
    }
    Json jsOut = {{"package_id", version.m_strPackageId},
                  {"version", version.m_u64Version},
                  {"state", version.m_strState},
                  {"expected_parent_version", version.m_u64ExpectedParent},
                  {"latest_version", u64Latest},
                  {"note", version.m_strNote},
                  {"source", jsSource},
                  {"created_at", version.m_strCreatedAt},
                  {"published_at", version.m_strPublishedAt.has_value()
                                       ? Json(*version.m_strPublishedAt)
                                       : Json(nullptr)},
                  {"deleted_at", version.m_strDeletedAt.has_value()
                                     ? Json(*version.m_strDeletedAt)
                                     : Json(nullptr)},
                  {"manifest_digest", version.m_strManifestDigest.empty()
                                          ? Json(nullptr)
                                          : Json(version.m_strManifestDigest)}};
    if (bIncludeManifest) {
        jsOut["manifest"] = jsManifest;
    }
    return jsOut;
}

inline VersionStore versionFromJson(const std::string &strJson) {
    VersionStore version;
    Json js;
    try {
        js = parseJsonStrict(strJson, "VersionStore");
    } catch (const std::exception &) {
        return version;
    }
    version.m_strPackageId = stringOrEmpty(js, "package_id");
    version.m_u64Version = js.value("version", 0ULL);
    version.m_u64ExpectedParent = js.value("expected_parent_version", 0ULL);
    version.m_strState = stringOrEmpty(js, "state");
    version.m_strNote = stringOrEmpty(js, "note");
    version.m_strManifestDigest = stringOrEmpty(js, "manifest_digest");
    version.m_strCreatedAt = stringOrEmpty(js, "created_at");
    if (js.contains("source") && !js["source"].is_null()) {
        version.m_optSource = js["source"];
    }
    if (js.contains("manifest") && !js["manifest"].is_null()) {
        version.m_optManifest = js["manifest"];
    }
    if (js.contains("published_at") && !js["published_at"].is_null()) {
        version.m_strPublishedAt = js["published_at"].get<std::string>();
    }
    if (js.contains("deleted_at") && !js["deleted_at"].is_null()) {
        version.m_strDeletedAt = js["deleted_at"].get<std::string>();
    }
    return version;
}

// 数据包元数据（packages 的等价表示）。
struct PackageStore {
    std::string m_strPackageId;
    std::string m_strProjectId;
    uint64_t m_u64NextVersion = 1;
    uint64_t m_u64LatestVersion = 0;
    std::string m_strCreatedAt;
};

inline std::string packageToJson(const PackageStore &packageEntry) {
    return dumpJson({{"package_id", packageEntry.m_strPackageId},
                     {"project_id", packageEntry.m_strProjectId},
                     {"next_version", packageEntry.m_u64NextVersion},
                     {"latest_version", packageEntry.m_u64LatestVersion},
                     {"created_at", packageEntry.m_strCreatedAt}});
}

inline PackageStore packageFromJson(const std::string &strJson) {
    PackageStore packageEntry;
    Json js;
    try {
        js = parseJsonStrict(strJson, "PackageStore");
    } catch (const std::exception &) {
        return packageEntry;
    }
    packageEntry.m_strPackageId = stringOrEmpty(js, "package_id");
    packageEntry.m_strProjectId = stringOrEmpty(js, "project_id");
    packageEntry.m_u64NextVersion = js.value("next_version", 1ULL);
    packageEntry.m_u64LatestVersion = js.value("latest_version", 0ULL);
    packageEntry.m_strCreatedAt = stringOrEmpty(js, "created_at");
    return packageEntry;
}

// 读取 package/<id>/meta 并校验记录里的 package_id 恰等于期望值。
inline std::optional<std::string> readPackageMetaStrict(MetaState &meta,
                                                       const std::string &strPackageId) {
    if (strPackageId.empty()) {
        return std::nullopt;
    }
    const auto optRaw = meta.getPackageMeta(strPackageId);
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    if (packageFromJson(*optRaw).m_strPackageId != strPackageId) {
        return std::nullopt;
    }
    return optRaw;
}

/**
 * @brief 取版本记录里源版本清单引用的 Blob 集合，作为 carry 的授权范围。
 *
 * - 血缘来自实际输入版本的清单，不从可伪造的 `source.package_id` 推断。
 * - 查询只依赖状态机，发布 apply 会重新执行；缺失、坏记录、跨项目、非 PUBLISHED 输入
 *   一律返回空集合。
 * - 只把坏 JSON 视为无授权；存储读取异常必须上抛，否则各节点会提交不同的业务裁决。
 */
inline std::set<std::string> sourceBlobIds(MetaState &meta, const VersionStore &version,
                                          const std::string &strProjectId) {
    std::set<std::string> setBlobs;
    if (!version.m_optSource.has_value() || !version.m_optSource->is_object()) {
        return setBlobs;
    }
    // 只将坏 JSON 视为无授权；存储读取异常必须上抛，防止各节点提交不同业务裁决。
    try {
        const Json &jsSource = *version.m_optSource;
        const std::string strSourceId = jsSource.at("package_id").get<std::string>();
        if (!jsSource.at("version").is_number_integer()) {
            return setBlobs;
        }
        const int64_t i64Version = jsSource.at("version").get<int64_t>();
        if (i64Version <= 0 || i64Version > nMaxPackageVersion) {
            return setBlobs;
        }
        const auto optPackage = readPackageMetaStrict(meta, strSourceId);
        if (!optPackage.has_value()) {
            return setBlobs;
        }
        const PackageStore packageSource = packageFromJson(*optPackage);
        if (packageSource.m_strPackageId != strSourceId ||
            packageSource.m_strProjectId != strProjectId) {
            return setBlobs;
        }
        const auto optRaw = meta.getPackageVersion(strSourceId, static_cast<uint64_t>(i64Version));
        if (!optRaw.has_value()) {
            return setBlobs;
        }
        const VersionStore source = versionFromJson(*optRaw);
        if (source.m_strPackageId != strSourceId ||
            source.m_u64Version != static_cast<uint64_t>(i64Version) ||
            source.m_strState != "PUBLISHED" || !source.m_optManifest.has_value() ||
            !source.m_optManifest->at("entries").is_array()) {
            return setBlobs;
        }
        for (const Json &jsEntry : source.m_optManifest->at("entries")) {
            const std::string strBlob = jsEntry.at("blob_id").get<std::string>();
            if (!strBlob.empty()) {
                setBlobs.insert(strBlob);
            }
        }
    } catch (const Json::exception &) {
        setBlobs.clear();
    } catch (const Error &) {
        setBlobs.clear();
    }
    return setBlobs;
}

// ---- 幂等辅助（apply 分派与标注实现共用）----
inline std::string idempotencyTenant(const Json &jsCmd) {
    const std::string strTenant = stringOrEmpty(jsCmd, "idempotency_tenant");
    return strTenant.empty() ? stringOrEmpty(jsCmd, "project_id") : strTenant;
}

inline bool idempotencyConflict(MetaState &meta, const Json &jsCmd) {
    const std::string strTenant = idempotencyTenant(jsCmd);
    const std::string strKey = stringOrEmpty(jsCmd, "idempotency_key");
    const std::string strFingerprint = stringOrEmpty(jsCmd, "idempotency_fingerprint");
    if (strTenant.empty() || strKey.empty() || strFingerprint.empty()) {
        return false;
    }
    const auto optCached = meta.getIdempotencyRecord(strTenant, strKey);
    if (!optCached.has_value()) {
        return false;
    }
    const std::string strStored = stringOrEmpty(*optCached, "fingerprint");
    return !strStored.empty() && strStored != strFingerprint;
}

inline std::optional<Json> idempotentReplay(MetaState &meta, const Json &jsCmd) {
    const std::string strTenant = idempotencyTenant(jsCmd);
    const std::string strKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (strTenant.empty() || strKey.empty()) {
        return std::nullopt;
    }
    const auto optCached = meta.getIdempotency(strTenant, strKey);
    if (!optCached.has_value()) {
        return std::nullopt;
    }
    Json jsCached;
    try {
        jsCached = parseJsonStrict(optCached->second, "idempotency replay");
    } catch (const std::exception &) {
        return Json::object();
    }
    return jsCached;
}

inline std::string scopeIdempotencyKey(const std::string &strOp, const std::string &strResource,
                                      const std::string &strClientKey) {
    if (strClientKey.empty()) {
        return std::string();
    }
    return strOp + "|" + strResource + "|" + strClientKey;
}

inline std::string idempotencyFingerprint(const Json &jsInputs) {
    return sha256Hex(canonicalJson(jsInputs));
}

inline std::string withIdempotencyFingerprint(const std::string &strCommand,
                                              const std::string &strFingerprint) {
    if (strFingerprint.empty()) {
        return strCommand;
    }
    Json js;
    try {
        js = parseJsonStrict(strCommand, "command");
    } catch (const std::exception &) {
        return strCommand;
    }
    if (!js.contains("idempotency_key") || !js["idempotency_key"].is_string() ||
        js["idempotency_key"].get<std::string>().empty()) {
        return strCommand;
    }
    js["idempotency_fingerprint"] = strFingerprint;
    return dumpJson(js);
}

inline void appendIdempotencyWrite(std::vector<MetaState::RawWrite> &vWrites, const Json &jsCmd,
                                   const std::string &strResponse) {
    const std::string strTenant = stringOrEmpty(jsCmd, "idempotency_tenant");
    const std::string strKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (strTenant.empty() || strKey.empty()) {
        return;
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strTenant, strKey),
        dumpJson({{"status", jsCmd.value("idempotency_status", 201)},
                  {"response", strResponse},
                  {"fingerprint", stringOrEmpty(jsCmd, "idempotency_fingerprint")},
                  {"created_at_ms", jsCmd.value("idempotency_created_at_ms", int64_t{0})},
                  {"tenant", strTenant},
                  {"key", strKey}})));
}

inline std::string nowRfc3339() { return formatRfc3339(nowUtc()); }

/** @brief 提交结果是否为提交侧门控拒绝（cluster_version_too_old，§5.8.4 第一防线）。 */
inline bool isClusterVersionRejection(const std::string &strResult) {
    try {
        const Json js = parseJsonStrict(strResult, "commit result");
        return js.is_object() && js.value("code", std::string()) == "cluster_version_too_old";
    } catch (const std::exception &) {
        return false;
    }
}

/** @brief 封装 Blob 回收的结果码，并按需附上原因与保护者字段。 */
inline constexpr char kBlobGcDeleted[] = "deleted";
inline constexpr char kBlobGcAlreadyDeleted[] = "already_deleted";
inline constexpr char kBlobGcStillReferenced[] = "still_referenced";
inline constexpr char kBlobGcSourceChanged[] = "source_changed";

inline std::string blobGcResult(const std::string &strResult, const std::string &strObjectId,
                                const std::string &strReason = std::string(),
                                const std::string &strProtectedBy = std::string()) {
    Json jsResponse = {{"result", strResult}, {"object_id", strObjectId}};
    if (!strReason.empty()) {
        jsResponse["reason"] = strReason;
    }
    if (!strProtectedBy.empty()) {
        jsResponse["protected_by"] = strProtectedBy;
    }
    return applyResult(true, "ok", strReason, jsResponse);
}

// 当前 epoch 毫秒。仅在 Leader 侧用于填充命令携带的时间戳（apply 内不读时钟）。
inline int64_t epochMsNow() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// 幂等记录需要创建时间做保留期判定；时间由 Leader 放进命令（apply 内不读时钟）。
inline std::string withIdempotencyCreatedAt(const std::string &strCommand, int64_t i64NowMs) {
    Json js;
    try {
        js = parseJsonStrict(strCommand, "command");
    } catch (const std::exception &) {
        return strCommand;
    }
    if (!js.contains("idempotency_key") || !js["idempotency_key"].is_string() ||
        js["idempotency_key"].get<std::string>().empty()) {
        return strCommand;
    }
    js["idempotency_created_at_ms"] = i64NowMs;
    return dumpJson(js);
}

/**
 * @brief 从已发布 Manifest 解析线上反馈原始包映射（调用引擎对象记录，不读文件）。
 *
 * 只把已提交且属于当前项目的 Blob 元数据交给纯适配器；普通包不产生映射。
 */
inline lineage::OnlineFeedbackStatus resolveOnlineFeedbackManifestFromState(
    MetaState &meta, const std::string &strProjectId, const Json &jsVersionManifest,
    lineage::AdapterContext &ctx, lineage::OnlineFeedbackSource &source,
    std::string &strError) {
    return lineage::resolveOnlineFeedbackPackageContext(
        strProjectId, jsVersionManifest,
        [&meta](const std::string &strBlobId, lineage::BlobFact &fact) {
            const auto optRecord = meta.getObject(strBlobId);
            if (!optRecord.has_value()) {
                return false;
            }
            fact.m_strProjectId = optRecord->m_strTenant;
            fact.m_strSha256 = optRecord->m_strSha256;
            fact.m_bCommitted = optRecord->m_eState == ObjectState::kCommitted;
            return true;
        },
        ctx, source, strError);
}

inline std::string taskJson(const TaskRecord &record, const std::string &strProjectId,
                            const std::string &strSourcePackage, int nSourceVersion,
                            const std::string &strConverter, const Json &jsParameters,
                            const std::string &strConverterVersion, const std::string &strError,
                            int nProgress, const std::string &strState,
                            const std::string &strCreatedAt, const std::string &strStartedAt,
                            const std::string &strCompletedAt) {
    return dumpJson({{"task_id", record.m_strTaskId},
                     {"project_id", strProjectId},
                     {"source_package_id", strSourcePackage},
                     {"source_version", nSourceVersion},
                     {"converter", strConverter},
                     {"converter_version", strConverterVersion},
                     {"parameters", jsParameters},
                     {"state", strState},
                     {"progress", nProgress},
                     {"attempts", record.m_u64Generation},
                     {"worker_id", record.m_strOwnerNode},
                     {"cancel_requested", false},
                     {"result_package_id", nullptr},
                     {"result_version", nullptr},
                     {"error", strError.empty() ? Json(nullptr) : Json(strError)},
                     {"created_at", strCreatedAt},
                     {"started_at", strStartedAt.empty() ? Json(nullptr) : Json(strStartedAt)},
                     {"completed_at",
                      strCompletedAt.empty() ? Json(nullptr) : Json(strCompletedAt)}});
}

/**
 * @brief 血缘复核队列有界轮转选择结果。
 *
 * m_vProjects 是本轮选中的项目；m_strNextAfterKey 是下一轮扫描游标（空表示回到起点）。
 */
struct LineageReviewScan {
    std::vector<std::string> m_vProjects;
    std::string m_strNextAfterKey;
};

/**
 * @brief 从一段 (review 键, 值) 中选出至多 nMaxProjects 个仍有等待项的项目。
 *
 * 纯函数，供 `lineageReviewSweep` 与聚焦单测共用：跳过 non-object/无法解析/legacy
 * CONSUMED 墓碑，并只把 `items` 为**非空数组**的队列当作未结清；state/items 的类型先
 * 检查，单个畸形字段只跳过该键。若达到上限提前停止，游标停在最后一个已扫描键；
 * 若整页被截断但未凑满，也停在页尾；否则清空游标回到起点。
 */
LineageReviewScan selectLineageReviewProjects(
    const std::vector<std::pair<std::string, std::string>> &vEntries, size_t nMaxProjects,
    bool bPageTruncated);

/** @brief 血缘 outbox 有界轮转选择结果；与复核队列扫描独立。 */
struct LineageOutboxScan {
    std::vector<std::string> m_vProjects;
    std::string m_strNextAfterKey;
};

/**
 * @brief 从一段 (outbox 键, 值) 中选出至多 nMaxProjects 个仍有未 ACK 条目的项目。
 *
 * 键形如 `lineage/outbox/<seg(project)>/<outbox_id>`。跳过 non-object/无法解析/`acked=true`
 * 以及缺少对象 `fact` 的条目；类型先检查，单个畸形字段只跳过自身。游标推进规则与
 * `selectLineageReviewProjects` 相同。
 */
LineageOutboxScan selectLineageOutboxProjects(
    const std::vector<std::pair<std::string, std::string>> &vEntries, size_t nMaxProjects,
    bool bPageTruncated);

}  // namespace engine
}  // namespace sp
