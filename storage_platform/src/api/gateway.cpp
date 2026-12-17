/**
 * @file gateway.cpp
 * @brief 把 HTTP 请求翻译为 StorageEngine 调用，并把结果写回响应。
 *
 * 约束：
 *   - 网关只做协议翻译与受信构造，不直接读写 RocksDB 键。
 *   - 被移除节点的业务失败统一改写为 503 node_not_member，属终态，客户端不再重试。
 *   - 查询串重复参数一律取第一个出现的值。
 *   - 租约剩余时间由服务端计算并附带，客户端不用本机墙钟推 TTL。
 */

#include "api/gateway.h"

#include "engine/request_authorization.h"
#include "common/permissions.h"

#include "http/router.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>

#include <openssl/crypto.h>

#include "common/ai_openai_catalog.h"
#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/netaddr.h"
#include "common/pathcheck.h"
#include "common/timeutil.h"
#include "engine/ai_config.h"
#include "engine/ai_worker_scope.h"
#include "engine/command.h"
#include "engine/engine_factory.h"
#include "http/request.h"

namespace sp {
namespace {

// 把服务端算出的剩余租期附到带 expires_at 的租约对象上（§8.1）。
//
// - 剩余 = 该响应对应的最终 expires_at（引擎写入状态机后回给客户端的期限）减服务器
//   此刻时间；客户端不再用本机墙钟推 TTL。
// - 两处都用服务端同一时钟，expires_at 是秒精度，误差只会让剩余偏小，客户端据此把
//   续租排得更早，方向保守。
// - 期限缺失或不可解析时不写字段：宁可不带（客户端按固定间隔处理），也不能给一个
//   会被 parseLeaseRemaining 当成精确剩余的假数字。
void attachLeaseRemaining(Json &jsLeaseHolder) {
    if (!jsLeaseHolder.is_object()) {
        return;
    }
    const auto iterExpires = jsLeaseHolder.find("expires_at");
    if (iterExpires == jsLeaseHolder.end() || !iterExpires->is_string()) {
        return;
    }
    const std::optional<TimePoint> optExpires = parseRfc3339(iterExpires->get<std::string>());
    if (!optExpires.has_value()) {
        return;
    }
    const int64_t i64RemainingMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(*optExpires - nowUtc()).count();
    // §8.1：字段是"非负整数"；服务端自己算出的值不可能为负，夹到 0 只为不发出非法值。
    jsLeaseHolder["lease_remaining_ms"] = i64RemainingMs > 0 ? i64RemainingMs : int64_t{0};
}

int queryInt(const RequestContext &ctxRequest, const std::string &strKey, int nFallback);

// 从查询串构造包列表过滤条件；未知键忽略。
engine::PackageQuery parseQuery(const RequestContext &ctxRequest) {
    engine::PackageQuery query;
    const auto mapParams = ctxRequest.queryParams();
    // 重复查询参数一律取第一个出现的值。
    //
    // - docs/api.md「查询串」：?limit=10&limit=20 取 10；既有调用依赖该规则，也与
    //   queryValue、queryInt 取首值的口径一致。
    // - multimap 的等键迭代顺序就是出现顺序，因此"已设置则跳过"即首值胜出。
    // - 若某个键改成直接覆盖（最后值胜出），它的语义会与 limit、cursor 矛盾，客户端可借
    //   重复参数改变过滤条件。
    bool bLimitSeen = false;
    bool bIncludeTotalSeen = false;
    for (const auto &[strKey, strValue] : mapParams) {
        if (strKey == "device") {
            if (!query.m_optDevice.has_value()) {
                query.m_optDevice = strValue;
            }
        } else if (strKey == "task") {
            if (!query.m_optTask.has_value()) {
                query.m_optTask = strValue;
            }
        } else if (strKey == "from") {
            if (!query.m_optFrom.has_value()) {
                query.m_optFrom = strValue;
            }
        } else if (strKey == "to") {
            if (!query.m_optTo.has_value()) {
                query.m_optTo = strValue;
            }
        } else if (strKey == "limit") {
            // 与 versions/conversions 一致，范围 1..200（api.md 的分页上限）。
            // 非数字/越界抛 400，避免 limit=0 返回空页、超大 limit 一次取回全量。
            if (!bLimitSeen) {
                query.m_nLimit = queryInt(ctxRequest, "limit", query.m_nLimit);
                bLimitSeen = true;
            }
        } else if (strKey == "cursor") {
            if (!query.m_optCursor.has_value()) {
                query.m_optCursor = strValue;
            }
        } else if (strKey == "include_total") {
            if (!bIncludeTotalSeen) {
                query.m_bIncludeTotal = strValue == "1";
                bIncludeTotalSeen = true;
            }
        } else if (strKey.starts_with("tags.")) {
            // 同一个 tag 键重复时也首值胜出（emplace 不覆盖已有键）。
            query.m_mapTags.emplace(strKey.substr(5), strValue);
        }
    }
    return query;
}

// 解析分页参数 limit：缺省用 nFallback，取值必须落在 1..200。
int queryInt(const RequestContext &ctxRequest, const std::string &strKey, int nFallback) {
    const auto optValue = ctxRequest.m_request.queryValue(strKey);
    if (!optValue.has_value()) {
        return nFallback;
    }
    const uint64_t u64Value = parseUint64(*optValue, strKey);
    if (u64Value == 0 || u64Value > 200) {
        throw err::invalidRequest(strKey + " 必须在 1..200 之间");
    }
    return static_cast<int>(u64Value);
}

// 读取无符号整数并先按业务上限校验，再做 int 转换。
//
// - 直接 static_cast<int>(requireUint64(...)) 会把超范围的 uint64 折成另一个有效整数
//   （例如 2^32+1 变成 1），随后才做的业务检查就失去了意义。版本号/进度等 int 字段
//   必须先按原类型校验上限，再转换。
uint64_t requireUint64AtMost(const Json &jsObject, const std::string &strKey,
                             const std::string &strWhat, uint64_t u64Max) {
    const uint64_t u64Value = requireUint64(jsObject, strKey, strWhat);
    if (u64Value > u64Max) {
        throw err::invalidRequest(strWhat + "." + strKey + " 超出允许的取值范围");
    }
    return u64Value;
}

// 主动学习检查的严格查询参数：只允许固定五项，且每项恰好出现一次。
// 复用 queryParams() 保留的重复键，不用 queryValue()（后者会静默取首值）。
struct ActiveLearningInspectQuery {
    std::string m_strPackageId;
    int m_nVersion = 0;
    std::string m_strManifestDigest;
    std::string m_strPath;
    std::string m_strSha256;
};

ActiveLearningInspectQuery parseActiveLearningInspectQuery(const RequestContext &ctxRequest) {
    const auto mapParams = ctxRequest.queryParams();
    std::map<std::string, std::string> mapValues;
    for (const auto &[strKey, strValue] : mapParams) {
        if (strKey != "package_id" && strKey != "version" && strKey != "manifest_digest" &&
            strKey != "path" && strKey != "sha256") {
            throw err::invalidRequest("未知查询参数: " + strKey);
        }
        if (!mapValues.emplace(strKey, strValue).second) {
            throw err::invalidRequest("查询参数不能重复: " + strKey);
        }
    }
    for (const char *szRequired :
         {"package_id", "version", "manifest_digest", "path", "sha256"}) {
        if (!mapValues.contains(szRequired)) {
            throw err::invalidRequest(std::string("缺少查询参数: ") + szRequired);
        }
    }
    const uint64_t u64Version =
        parsePositiveUint64(mapValues.at("version"), "version");
    if (u64Version > 2147483647ULL) {
        throw err::invalidRequest("version 超出范围");
    }
    ActiveLearningInspectQuery query;
    query.m_strPackageId = mapValues.at("package_id");
    query.m_nVersion = static_cast<int>(u64Version);
    query.m_strManifestDigest = mapValues.at("manifest_digest");
    query.m_strPath = mapValues.at("path");
    query.m_strSha256 = mapValues.at("sha256");
    // 路径/ID/摘要的详细格式校验由引擎完成；这里只拒绝明显空值与超长参数，
    // 避免把巨大查询串带进引擎。
    if (query.m_strPath.empty() || query.m_strPath.size() > 1024) {
        throw err::invalidRequest("path 必须是 1–1024 字节");
    }
    if (query.m_strPackageId.empty() || query.m_strManifestDigest.empty() ||
        query.m_strSha256.empty()) {
        throw err::invalidRequest("查询参数不能为空");
    }
    return query;
}

// 管理端点分页（§5.9.3）：与业务端点同一契约（1..200，越界/非数字 400）。
int adminLimit(const RequestContext &ctxRequest) {
    return queryInt(ctxRequest, "limit", 50);
}

// ---- 主动学习人工工作流（docs/active-learning-workflow-contract.md）----
//
// 网关只做协议翻译与形状校验：权限、CSRF、幂等去重与状态/版本裁决分别在接入层与引擎
// apply 内完成。操作名是固定枚举，由路由决定，客户端不能自选 op 或路径动作。
constexpr std::size_t kActiveLearningMaxRequestBodyBytes = 256U * 1024U;
constexpr std::size_t kActiveLearningMaxReasonBytes = 4096;
constexpr std::size_t kActiveLearningMaxIdBytes = 128;
constexpr std::size_t kActiveLearningMaxKindBytes = 64;
constexpr std::size_t kActiveLearningMaxCursorBytes = 512;
constexpr std::size_t kActiveLearningMaxGroups = 64;
constexpr std::size_t kActiveLearningMaxRefs = 32;

struct WorkflowQuery {
    int m_nLimit = 50;
    std::optional<std::string> m_optCursor;
    std::optional<uint64_t> m_optRevision;
};

// 写请求体上限：按实际收到的字节数计（溢写时取临时文件大小），不信任 Content-Length。
std::size_t bufferedBodyBytes(const RequestContext &ctxRequest) {
    if (!ctxRequest.m_bBodySpilled) {
        return ctxRequest.m_strBody.size();
    }
    std::error_code resEc;
    const auto u64Size = std::filesystem::file_size(ctxRequest.m_pathBodySpill, resEc);
    return resEc ? std::numeric_limits<std::size_t>::max()
                 : static_cast<std::size_t>(u64Size);
}

// AI 模型目录的请求体：路由声明为 kStreamed，密钥不会经过可溢写的缓冲路径。
// 读取前接入层已按 m_u64MaxBody 校验 Content-Length；这里再按实际字节数兜底。
std::string readBoundedStreamedBody(const RequestContext &ctxRequest, std::size_t nMaxBytes) {
    if (ctxRequest.m_pBodyReader != nullptr) {
        const uint64_t u64Remaining = ctxRequest.m_pBodyReader->remaining();
        if (u64Remaining == 0) throw err::invalidRequest("请求体不能为空");
        if (u64Remaining > nMaxBytes) throw err::requestTooLarge("请求体超过上限");
        std::string strBody;
        strBody.reserve(static_cast<std::size_t>(u64Remaining));
        std::array<char, 512> arrBuffer{};
        while (true) {
            const std::size_t nRead =
                ctxRequest.m_pBodyReader->read(arrBuffer.data(), arrBuffer.size());
            if (nRead == 0) break;
            if (nRead > nMaxBytes || strBody.size() > nMaxBytes - nRead) {
                throw err::requestTooLarge("请求体超过上限");
            }
            strBody.append(arrBuffer.data(), nRead);
        }
        if (strBody.empty()) throw err::invalidRequest("请求体不能为空");
        return strBody;
    }
    // 纯翻译单测可能只填 m_strBody；路由本身仍是 kStreamed，生产路径不会走到这里。
    if (ctxRequest.m_bBodySpilled || ctxRequest.m_strBody.empty()) {
        throw err::invalidRequest("请求体不能为空");
    }
    if (ctxRequest.m_strBody.size() > nMaxBytes) throw err::requestTooLarge("请求体超过上限");
    return ctxRequest.m_strBody;
}

// 只用于内存中的短秘密（本次请求的 API Key）；不写日志、不进响应。
void secureClear(std::string &strValue) {
    if (!strValue.empty()) OPENSSL_cleanse(strValue.data(), strValue.size());
    strValue.clear();
}

/** @brief 作用域结束时擦除内存中的密钥副本，异常路径也不会漏擦。 */
class SecureString {
public:
    SecureString() = default;
    ~SecureString() { secureClear(m_strValue); }
    SecureString(const SecureString &) = delete;
    SecureString &operator=(const SecureString &) = delete;

    std::string &value() { return m_strValue; }

private:
    std::string m_strValue;
};

// 身份/状态只由服务端从会话与路径给出：请求体出现这些顶层字段即拒绝，避免覆盖项目、
// 操作者、评审人、计划身份或返回名单。允许的字段集合另由各操作的 checkFields 收紧。
bool isActiveLearningReservedField(const std::string &strKey) {
    static const std::vector<std::string> vReserved = {
        "project_id", "project", "tenant_id", "tenant",
        "user_id", "username", "operator_id", "operator", "reviewer_id", "reviewer",
        "actor", "author", "session", "session_digest", "token",
        "plan_id", "feedback_id", "status", "state", "created_at", "updated_at",
        "timestamp", "revision", "permissions", "can_write", "role",
        "return_list", "selection"};
    return std::find(vReserved.begin(), vReserved.end(), strKey) != vReserved.end();
}

void rejectActiveLearningIdentityOverrides(const Json &jsBody) {
    for (auto iterField = jsBody.begin(); iterField != jsBody.end(); ++iterField) {
        if (isActiveLearningReservedField(iterField.key())) {
            throw err::invalidRequest("请求体不得包含服务端身份字段: " + iterField.key());
        }
    }
}

// artifact 固定形状 {package_id, version, manifest_digest, path, sha256}：只做格式与
// 形状校验，是否已发布、是否属于当前项目、实际字节摘要由引擎核对。
Json canonicalFixedArtifact(const Json &jsBody, const std::string &strWhat) {
    const auto iterArtifact = jsBody.find("artifact");
    if (iterArtifact == jsBody.end()) {
        throw err::invalidRequest(strWhat + " 缺少字段: artifact");
    }
    if (!iterArtifact->is_object()) {
        throw err::invalidRequest(strWhat + ".artifact 必须是 JSON 对象");
    }
    checkFields(*iterArtifact,
                {"package_id", "version", "manifest_digest", "path", "sha256"},
                {"package_id", "version", "manifest_digest", "path", "sha256"},
                strWhat + ".artifact");
    const std::string strPackageId =
        requireString(*iterArtifact, "package_id", 64, strWhat + ".artifact");
    validateId(strPackageId);
    const uint64_t u64Version = requireUint64(*iterArtifact, "version", strWhat + ".artifact");
    if (u64Version == 0 || u64Version > 2147483647ULL) {
        throw err::invalidRequest(strWhat + ".artifact.version 超出范围");
    }
    const std::string strManifestDigest =
        requireString(*iterArtifact, "manifest_digest", 64, strWhat + ".artifact");
    validateHash(strManifestDigest);
    const std::string strPath = requireString(*iterArtifact, "path", 1024, strWhat + ".artifact");
    if (strPath.empty()) {
        throw err::invalidRequest(strWhat + ".artifact.path 不能为空");
    }
    validateManifestPath(strPath);
    const std::string strSha256 =
        requireString(*iterArtifact, "sha256", 64, strWhat + ".artifact");
    validateHash(strSha256);
    return Json{{"package_id", strPackageId},
                {"version", u64Version},
                {"manifest_digest", strManifestDigest},
                {"path", strPath},
                {"sha256", strSha256}};
}

std::string requireActiveLearningReason(const Json &jsBody, const std::string &strKey,
                                        const std::string &strWhat) {
    const std::string strReason =
        requireString(jsBody, strKey, kActiveLearningMaxReasonBytes, strWhat);
    if (strReason.empty()) {
        throw err::invalidRequest(strWhat + "." + strKey + " 不能为空");
    }
    return strReason;
}

// expected_revision 的两种固定语义：创建必须为 0；其余写操作必须是正整数。
uint64_t requireActiveLearningExpectedRevision(const Json &jsBody, const std::string &strWhat,
                                               bool bMustBeZero) {
    const uint64_t u64Revision = requireUint64(jsBody, "expected_revision", strWhat);
    if (bMustBeZero && u64Revision != 0) {
        throw err::invalidRequest(strWhat + ".expected_revision 必须为 0");
    }
    if (!bMustBeZero && u64Revision == 0) {
        throw err::invalidRequest(strWhat + ".expected_revision 必须是正整数");
    }
    return u64Revision;
}

void requireActiveLearningObjectArray(const Json &jsBody, const std::string &strKey,
                                      std::size_t nMaxEntries, const std::string &strWhat) {
    const auto iterField = jsBody.find(strKey);
    if (iterField == jsBody.end()) {
        throw err::invalidRequest(strWhat + " 缺少字段: " + strKey);
    }
    if (!iterField->is_array() || iterField->size() > nMaxEntries) {
        throw err::invalidRequest(strWhat + "." + strKey + " 必须是数组且不超过 " +
                                  std::to_string(nMaxEntries) + " 条");
    }
    for (const Json &jsItem : *iterField) {
        if (!jsItem.is_object()) {
            throw err::invalidRequest(strWhat + "." + strKey + " 的条目必须是对象");
        }
    }
}

void rejectUnsupportedActiveLearningConditions(const Json &jsBody,
                                               const std::string &strWhat) {
    if (!jsBody.contains("groups") || !jsBody["groups"].is_array()) return;
    for (std::size_t nIndex = 0; nIndex < jsBody["groups"].size(); ++nIndex) {
        const Json &jsGroup = jsBody["groups"][nIndex];
        if (jsGroup.is_object() &&
            (jsGroup.contains("condition_id") || jsGroup.contains("condition_ref") ||
             jsGroup.contains("condition_target"))) {
            throw err::invalidRequest(strWhat + ".groups[" + std::to_string(nIndex) +
                                      "] 暂不支持条件级额度；当前范围是 task_id×scene_id");
        }
    }
}

void copyRecollectionProposalRef(const Json &jsBody, Json &jsOut,
                                 const std::string &strWhat) {
    const auto iterRef = jsBody.find("proposal_ref");
    if (iterRef == jsBody.end()) return;
    const std::string strField = strWhat + ".proposal_ref";
    if (!iterRef->is_object()) throw err::invalidRequest(strField + " 必须是 JSON 对象");
    checkFields(*iterRef, {"preview", "proposal_digest"}, {"preview", "proposal_digest"},
                strField);
    if (!iterRef->at("preview").is_object()) {
        throw err::invalidRequest(strField + ".preview 必须是 JSON 对象");
    }
    validateHash(requireString(*iterRef, "proposal_digest", 64, strField));
    jsOut["proposal_ref"] = *iterRef;
}

Json validateActiveLearningWrite(const std::string &strOperation, const Json &jsBody,
                                 const std::string &strWhat) {
    if (!jsBody.is_object()) {
        throw err::invalidRequest(strWhat + " 必须是 JSON 对象");
    }
    rejectActiveLearningIdentityOverrides(jsBody);

    if (strOperation == "feedback-register" || strOperation == "inventory-freeze") {
        checkFields(jsBody, {"artifact", "review_reason"}, {"artifact", "review_reason"},
                    strWhat);
        return Json{{"artifact", canonicalFixedArtifact(jsBody, strWhat)},
                    {"review_reason", requireActiveLearningReason(jsBody, "review_reason",
                                                                  strWhat)}};
    }
    if (strOperation == "plan-create") {
        checkFields(jsBody,
                    {"expected_revision", "inventory_id", "feedback_refs", "groups",
                     "proposal_ref"},
                    {"expected_revision", "inventory_id", "feedback_refs", "groups"}, strWhat);
        const uint64_t u64Revision =
            requireActiveLearningExpectedRevision(jsBody, strWhat, true);
        const std::string strInventoryId =
            requireString(jsBody, "inventory_id", kActiveLearningMaxIdBytes, strWhat);
        if (strInventoryId.empty()) {
            throw err::invalidRequest(strWhat + ".inventory_id 不能为空");
        }
        requireActiveLearningObjectArray(jsBody, "feedback_refs", kActiveLearningMaxRefs,
                                         strWhat);
        requireActiveLearningObjectArray(jsBody, "groups", kActiveLearningMaxGroups, strWhat);
        rejectUnsupportedActiveLearningConditions(jsBody, strWhat);
        Json jsOut{{"expected_revision", u64Revision},
                   {"inventory_id", strInventoryId},
                   {"feedback_refs", jsBody["feedback_refs"]},
                   {"groups", jsBody["groups"]}};
        copyRecollectionProposalRef(jsBody, jsOut, strWhat);
        return jsOut;
    }
    if (strOperation == "plan-revise") {
        checkFields(jsBody,
                    {"expected_revision", "change_reason", "inventory_id", "feedback_refs",
                     "groups", "proposal_ref"},
                    {"expected_revision", "change_reason"}, strWhat);
        const uint64_t u64Revision =
            requireActiveLearningExpectedRevision(jsBody, strWhat, false);
        Json jsOut{{"expected_revision", u64Revision},
                   {"change_reason", requireActiveLearningReason(jsBody, "change_reason",
                                                                 strWhat)}};
        bool bHasContent = false;
        if (jsBody.contains("inventory_id")) {
            const std::string strInventoryId =
                requireString(jsBody, "inventory_id", kActiveLearningMaxIdBytes, strWhat);
            if (strInventoryId.empty()) {
                throw err::invalidRequest(strWhat + ".inventory_id 不能为空");
            }
            jsOut["inventory_id"] = strInventoryId;
            bHasContent = true;
        }
        if (jsBody.contains("feedback_refs")) {
            requireActiveLearningObjectArray(jsBody, "feedback_refs", kActiveLearningMaxRefs,
                                             strWhat);
            jsOut["feedback_refs"] = jsBody["feedback_refs"];
            bHasContent = true;
        }
        if (jsBody.contains("groups")) {
            requireActiveLearningObjectArray(jsBody, "groups", kActiveLearningMaxGroups,
                                             strWhat);
            rejectUnsupportedActiveLearningConditions(jsBody, strWhat);
            jsOut["groups"] = jsBody["groups"];
            bHasContent = true;
        }
        copyRecollectionProposalRef(jsBody, jsOut, strWhat);
        if (!bHasContent && !jsOut.contains("proposal_ref")) {
            throw err::invalidRequest(strWhat + " 至少包含一项新草稿内容");
        }
        return jsOut;
    }
    if (strOperation == "plan-confirm" || strOperation == "plan-cancel") {
        checkFields(jsBody, {"expected_revision", "reason"},
                    {"expected_revision", "reason"}, strWhat);
        const uint64_t u64Revision =
            requireActiveLearningExpectedRevision(jsBody, strWhat, false);
        return Json{{"expected_revision", u64Revision},
                     {"reason", requireActiveLearningReason(jsBody, "reason", strWhat)}};
    }
    if (strOperation == "recollection-recheck") {
        checkFields(jsBody, {"expected_revision", "kind", "record_seq", "reason"},
                    {"expected_revision", "kind", "record_seq", "reason"}, strWhat);
        const uint64_t u64RecordSeq = requireUint64(jsBody, "record_seq", strWhat);
        if (u64RecordSeq == 0) {
            throw err::invalidRequest(strWhat + ".record_seq 必须是正整数");
        }
        return Json{{"expected_revision", requireActiveLearningExpectedRevision(jsBody, strWhat, false)},
                    {"record_seq", u64RecordSeq},
                    {"reason", requireActiveLearningReason(jsBody, "reason", strWhat)}};
    }
    if (strOperation == "plan-record") {
        // declared/content 只是执行方的审计声明与交接附文：原样交给引擎存档，
        // 不参与"合格示范/已训练使用"判定；不得携带项目、操作者或状态覆盖。
        checkFields(jsBody,
                    {"expected_revision", "kind", "reason", "artifact", "handover", "declared",
                     "content"},
                    {"expected_revision", "kind", "reason"}, strWhat);
        const uint64_t u64Revision =
            requireActiveLearningExpectedRevision(jsBody, strWhat, false);
        const std::string strKind =
            requireString(jsBody, "kind", kActiveLearningMaxKindBytes, strWhat);
        if (strKind.empty()) {
            throw err::invalidRequest(strWhat + ".kind 不能为空");
        }
        Json jsOut{{"expected_revision", u64Revision},
                   {"kind", strKind},
                   {"reason", requireActiveLearningReason(jsBody, "reason", strWhat)}};
        if (jsBody.contains("artifact")) {
            jsOut["artifact"] = canonicalFixedArtifact(jsBody, strWhat);
        }
        if (jsBody.contains("handover")) {
            if (!jsBody["handover"].is_object()) {
                throw err::invalidRequest(strWhat + ".handover 必须是 JSON 对象");
            }
            jsOut["handover"] = jsBody["handover"];
        }
        for (const char *szAuditField : {"declared", "content"}) {
            if (jsBody.contains(szAuditField)) {
                jsOut[szAuditField] = jsBody[szAuditField];
            }
        }
        if (!jsBody.contains("artifact") && !jsBody.contains("handover")) {
            throw err::invalidRequest(strWhat + " 缺少固定证据: artifact 或 handover");
        }
        return jsOut;
    }
    throw err::internal("未知主动学习操作: " + strOperation);
}

// 读查询：只允许当前操作声明的键，重复或未知键一律 400；limit 统一 1..200。
WorkflowQuery parseWorkflowQuery(const RequestContext &ctxRequest, bool bAllowPaging,
                                 bool bAllowRevision, bool bRevisionRequired) {
    WorkflowQuery query;
    const auto mapParams = ctxRequest.queryParams();
    bool bLimitSeen = false;
    bool bCursorSeen = false;
    bool bRevisionSeen = false;
    for (const auto &[strKey, strValue] : mapParams) {
        if (strKey == "limit" && bAllowPaging) {
            if (bLimitSeen) {
                throw err::invalidRequest("查询参数不能重复: limit");
            }
            const uint64_t u64Limit = parseUint64(strValue, "limit");
            if (u64Limit == 0 || u64Limit > 200) {
                throw err::invalidRequest("limit 必须在 1..200 之间");
            }
            query.m_nLimit = static_cast<int>(u64Limit);
            bLimitSeen = true;
        } else if (strKey == "cursor" && bAllowPaging) {
            if (bCursorSeen) {
                throw err::invalidRequest("查询参数不能重复: cursor");
            }
            if (strValue.empty() || strValue.size() > kActiveLearningMaxCursorBytes) {
                throw err::invalidRequest("cursor 必须是 1–512 字节");
            }
            validateText(strValue, kActiveLearningMaxCursorBytes, "cursor");
            query.m_optCursor = strValue;
            bCursorSeen = true;
        } else if (strKey == "revision" && bAllowRevision) {
            if (bRevisionSeen) {
                throw err::invalidRequest("查询参数不能重复: revision");
            }
            query.m_optRevision = parsePositiveUint64(strValue, "revision");
            bRevisionSeen = true;
        } else {
            throw err::invalidRequest("未知查询参数: " + strKey);
        }
    }
    if (bRevisionRequired && !bRevisionSeen) {
        throw err::invalidRequest("缺少查询参数: revision");
    }
    return query;
}

void validateCollectionTransferId(const std::string &strId) {
    const auto fnAlphaNumeric = [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9');
    };
    if (strId.empty() || strId.size() > 64 || !fnAlphaNumeric(strId.front()) ||
        !std::all_of(strId.begin(), strId.end(), [&](char ch) {
            return fnAlphaNumeric(ch) || ch == '-' || ch == '_';
        })) {
        throw err::invalidRequest("transfer_id 必须为 1–64 位 ASCII 字母、数字、- 或 _，并以字母或数字开头");
    }
}

// 执行单固定引用只接受 {execution_order_id, revision, sha256} 精确形状；身份、
// 修订与摘要由引擎再与存储记录逐字比对，网关不接受调用方注入额外字段。
Json canonicalCollectionOrderRef(const Json &jsBody) {
    const auto iterRef = jsBody.find("execution_order_ref");
    if (iterRef == jsBody.end()) {
        throw err::invalidRequest("采集任务请求体 缺少字段: execution_order_ref");
    }
    if (!iterRef->is_object()) {
        throw err::invalidRequest("execution_order_ref 必须是 JSON 对象");
    }
    checkFields(*iterRef, {"execution_order_id", "revision", "sha256"},
                {"execution_order_id", "revision", "sha256"}, "execution_order_ref");
    const std::string strOrderId =
        requireString(*iterRef, "execution_order_id", 128, "execution_order_ref");
    validateId(strOrderId);
    const uint64_t u64Revision = requireUint64(*iterRef, "revision", "execution_order_ref");
    if (u64Revision == 0) {
        throw err::invalidRequest("execution_order_ref.revision 必须是正整数");
    }
    const std::string strSha256 = requireString(*iterRef, "sha256", 64, "execution_order_ref");
    validateHash(strSha256);
    return {{"execution_order_id", strOrderId},
            {"revision", u64Revision},
            {"sha256", strSha256}};
}

void validateCollectionBatchId(const std::string &strBatchId) {
    if (strBatchId.empty()) {
        throw err::invalidRequest("batch_id 不能为空");
    }
    validateText(strBatchId, 128, "batch_id");
    for (unsigned char byValue : strBatchId) {
        if (byValue < 0x20 || byValue == 0x7F) {
            throw err::invalidRequest("batch_id 不能包含控制字符");
        }
    }
}

// 计划反馈的 batch_id 只从唯一查询参数读取；重复/未知参数与空值都拒绝。
std::string parseCollectionBatchQuery(const RequestContext &ctxRequest) {
    std::string strBatchId;
    bool bSeen = false;
    for (const auto &[strKey, strValue] : ctxRequest.queryParams()) {
        if (strKey != "batch_id") {
            throw err::invalidRequest("未知查询参数: " + strKey);
        }
        if (bSeen) {
            throw err::invalidRequest("查询参数不能重复: batch_id");
        }
        validateCollectionBatchId(strValue);
        strBatchId = strValue;
        bSeen = true;
    }
    if (!bSeen) {
        throw err::invalidRequest("缺少查询参数: batch_id");
    }
    return strBatchId;
}

// 采集追溯只接受固定查询键：plan_id/revision 必填，limit/cursor 可选。
// 未知键与重复键一律 400，避免用别名或重复参数改变追溯根。
struct CollectionTraceQuery {
    std::string m_strPlanId;
    uint64_t m_u64Revision = 0;
    int m_nLimit = 25;
    std::optional<std::string> m_optCursor;
};

CollectionTraceQuery parseCollectionTraceQuery(const RequestContext &ctxRequest) {
    std::map<std::string, std::string> mapValues;
    for (const auto &[strKey, strValue] : ctxRequest.queryParams()) {
        if (strKey != "plan_id" && strKey != "revision" && strKey != "limit" &&
            strKey != "cursor") {
            throw err::invalidRequest("未知查询参数: " + strKey);
        }
        if (!mapValues.emplace(strKey, strValue).second) {
            throw err::invalidRequest("查询参数不能重复: " + strKey);
        }
    }
    if (!mapValues.contains("plan_id") || !mapValues.contains("revision")) {
        throw err::invalidRequest("缺少查询参数: plan_id/revision");
    }
    CollectionTraceQuery query;
    query.m_strPlanId = mapValues.at("plan_id");
    if (query.m_strPlanId.empty()) {
        throw err::invalidRequest("plan_id 不能为空");
    }
    validateText(query.m_strPlanId, 128, "plan_id");
    query.m_u64Revision =
        parsePositiveUint64(mapValues.at("revision"), "revision");
    if (mapValues.contains("limit")) {
        const uint64_t u64Limit = parseUint64(mapValues.at("limit"), "limit");
        if (u64Limit == 0 || u64Limit > 50) {
            throw err::invalidRequest("limit 必须在 1..50 之间");
        }
        query.m_nLimit = static_cast<int>(u64Limit);
    }
    if (mapValues.contains("cursor")) {
        const std::string &strCursor = mapValues.at("cursor");
        if (strCursor.empty() || strCursor.size() > 512) {
            throw err::invalidRequest("cursor 必须是 1–512 字节");
        }
        validateText(strCursor, 512, "cursor");
        query.m_optCursor = strCursor;
    }
    return query;
}

// 公开 POST 的主动学习来源必须携带审核过的固定计划引用；引擎内部可省略 sha256
// 自行解析，但调用方持久化时不得只提交可变的 {plan_id, revision}。
Json canonicalCollectionPlanSource(const Json &jsBody) {
    const auto iterSource = jsBody.find("source");
    if (iterSource == jsBody.end()) {
        return Json(nullptr);
    }
    if (!iterSource->is_object()) {
        throw err::invalidRequest("source 必须是 JSON 对象");
    }
    checkFields(*iterSource, {"kind", "plan_ref"}, {"kind", "plan_ref"}, "source");
    if (requireString(*iterSource, "kind", 32, "source") != "active_learning") {
        throw err::invalidRequest("source.kind 只支持 active_learning");
    }
    const auto iterPlanRef = iterSource->find("plan_ref");
    if (iterPlanRef == iterSource->end() || !iterPlanRef->is_object()) {
        throw err::invalidRequest("source.plan_ref 必须是 JSON 对象");
    }
    checkFields(*iterPlanRef, {"plan_id", "revision", "sha256"},
                {"plan_id", "revision", "sha256"}, "source.plan_ref");
    const std::string strPlanId =
        requireString(*iterPlanRef, "plan_id", 128, "source.plan_ref");
    if (strPlanId.empty()) {
        throw err::invalidRequest("source.plan_ref.plan_id 不能为空");
    }
    const uint64_t u64Revision =
        requireUint64(*iterPlanRef, "revision", "source.plan_ref");
    if (u64Revision == 0) {
        throw err::invalidRequest("source.plan_ref.revision 必须是正整数");
    }
    const std::string strSha256 =
        requireString(*iterPlanRef, "sha256", 64, "source.plan_ref");
    validateHash(strSha256);
    return {{"kind", "active_learning"},
            {"plan_ref", {{"plan_id", strPlanId},
                          {"revision", u64Revision},
                          {"sha256", strSha256}}}};
}

void validateCollectionAttributionRecordId(const std::string &strId) {
    const auto fnAllowed = [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == ':' ||
               ch == '-';
    };
    if (strId.empty() || strId.size() > 128 ||
        !std::all_of(strId.begin(), strId.end(), fnAllowed)) {
        throw err::invalidRequest(
            "归属记录 ID 必须为 1–128 位 ASCII 字母、数字或 . _ : -");
    }
}

Json canonicalCollectionTaskFixedRef(const Json &jsRef, const char *szIdKey,
                                     const std::string &strWhat) {
    if (!jsRef.is_object()) {
        throw err::invalidRequest(strWhat + " 必须是 JSON 对象");
    }
    checkFields(jsRef, {szIdKey, "revision", "sha256"},
                {szIdKey, "revision", "sha256"}, strWhat);
    const std::string strId = requireString(jsRef, szIdKey, 128, strWhat);
    validateId(strId);
    const uint64_t u64Revision = requireUint64(jsRef, "revision", strWhat);
    if (u64Revision == 0) {
        throw err::invalidRequest(strWhat + ".revision 必须是正整数");
    }
    const std::string strSha256 = requireString(jsRef, "sha256", 64, strWhat);
    validateHash(strSha256);
    return {{szIdKey, strId}, {"revision", u64Revision}, {"sha256", strSha256}};
}

Json canonicalCollectionAttributionSubject(const Json &jsBody) {
    const auto iterSubject = jsBody.find("subject");
    if (iterSubject == jsBody.end() || !iterSubject->is_object()) {
        throw err::invalidRequest("subject 必须是 JSON 对象");
    }
    const std::string strKind = requireString(*iterSubject, "kind", 64, "subject");
    if (strKind == "registered_episode_pin") {
        checkFields(*iterSubject, {"kind", "episode_id", "source_group_id"},
                    {"kind", "episode_id"}, "subject");
        const std::string strEpisodeId =
            requireString(*iterSubject, "episode_id", 512, "subject");
        if (strEpisodeId.empty()) {
            throw err::invalidRequest("subject.episode_id 不能为空");
        }
        Json jsOut = {{"kind", strKind}, {"episode_id", strEpisodeId}};
        if (iterSubject->contains("source_group_id")) {
            const std::string strSource =
                requireString(*iterSubject, "source_group_id", 64, "subject");
            validateHash(strSource);
            jsOut["source_group_id"] = strSource;
        }
        return jsOut;
    }
    if (strKind == "receipt_item") {
        checkFields(*iterSubject, {"kind", "transfer_id", "episode_id", "item_sha256"},
                    {"kind", "transfer_id", "episode_id", "item_sha256"}, "subject");
        const std::string strTransfer =
            requireString(*iterSubject, "transfer_id", 64, "subject");
        validateCollectionTransferId(strTransfer);
        const std::string strEpisodeId =
            requireString(*iterSubject, "episode_id", 512, "subject");
        if (strEpisodeId.empty()) {
            throw err::invalidRequest("subject.episode_id 不能为空");
        }
        const std::string strItemSha =
            requireString(*iterSubject, "item_sha256", 64, "subject");
        validateHash(strItemSha);
        return {{"kind", strKind},
                {"transfer_id", strTransfer},
                {"episode_id", strEpisodeId},
                {"item_sha256", strItemSha}};
    }
    throw err::invalidRequest("subject.kind 只支持 registered_episode_pin/receipt_item");
}

Json canonicalCollectionAttributionReview(const Json &jsBody, bool bCorrection) {
    const auto iterReview = jsBody.find("review");
    if (iterReview == jsBody.end() || !iterReview->is_object()) {
        throw err::invalidRequest("review 必须是 JSON 对象");
    }
    checkFields(*iterReview,
                {"decision", "reason", "resolved_task_ref", "resolved_order_ref",
                 "credit_task_ref"},
                {"decision", "reason"}, "review");
    const std::string strDecision =
        requireString(*iterReview, "decision", 32, "review");
    if (strDecision != "hold" && strDecision != "no_credit" &&
        strDecision != "resolve") {
        throw err::invalidRequest("review.decision 只支持 hold/no_credit/resolve");
    }
    const std::string strReason = requireString(*iterReview, "reason", 4096, "review");
    if (strReason.empty()) {
        throw err::invalidRequest("review.reason 不能为空");
    }
    Json jsReview = {{"decision", strDecision}, {"reason", strReason}};
    bool bHasResolvedTask = false;
    bool bHasResolvedOrder = false;
    bool bHasCredit = false;
    if (iterReview->contains("resolved_task_ref")) {
        jsReview["resolved_task_ref"] = canonicalCollectionTaskFixedRef(
            (*iterReview)["resolved_task_ref"], "collection_task_id",
            "review.resolved_task_ref");
        bHasResolvedTask = true;
    }
    if (iterReview->contains("resolved_order_ref")) {
        jsReview["resolved_order_ref"] = canonicalCollectionTaskFixedRef(
            (*iterReview)["resolved_order_ref"], "execution_order_id",
            "review.resolved_order_ref");
        bHasResolvedOrder = true;
    }
    if (iterReview->contains("credit_task_ref")) {
        jsReview["credit_task_ref"] = canonicalCollectionTaskFixedRef(
            (*iterReview)["credit_task_ref"], "collection_task_id",
            "review.credit_task_ref");
        bHasCredit = true;
    }
    if (bHasResolvedOrder && !bHasResolvedTask) {
        throw err::invalidRequest("review.resolved_order_ref 必须与 resolved_task_ref 一起给出");
    }
    if (strDecision == "resolve") {
        if (!bHasResolvedTask) {
            throw err::invalidRequest("resolve 必须给出 resolved_task_ref");
        }
        if (bCorrection && (!bHasResolvedOrder || !bHasCredit)) {
            throw err::invalidRequest(
                "resolve 必须给出 resolved_task_ref/resolved_order_ref/credit_task_ref");
        }
    } else if (bHasResolvedTask || bHasResolvedOrder || bHasCredit) {
        // cv21 correction 与 cv20 audit-only 都不接受 hold/no_credit 携带任何
        // resolved/credit 引用；这些引用只属于 resolve。
        throw err::invalidRequest("hold/no_credit 不能携带 resolved/credit 引用");
    }
    return jsReview;
}

struct CollectionAttributionQuery {
    int m_nLimit = 50;
    std::optional<std::string> m_optCursor;
    std::optional<std::string> m_optWatermark;
};

void validateAttributionToken(const std::string &strValue, const char *szName) {
    if (strValue.empty()) {
        throw err::invalidRequest(std::string(szName) + " 不能为空");
    }
    validateText(strValue, 512, szName);
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F) {
            throw err::invalidRequest(std::string(szName) + " 不能包含控制字符");
        }
    }
}

CollectionAttributionQuery parseCollectionAttributionQuery(const RequestContext &ctxRequest) {
    CollectionAttributionQuery query;
    bool bLimitSeen = false;
    bool bCursorSeen = false;
    bool bWatermarkSeen = false;
    for (const auto &[strKey, strValue] : ctxRequest.queryParams()) {
        if (strKey == "limit") {
            if (bLimitSeen) {
                throw err::invalidRequest("查询参数不能重复: limit");
            }
            const uint64_t u64Limit = parseUint64(strValue, "limit");
            if (u64Limit == 0 || u64Limit > 200) {
                throw err::invalidRequest("limit 必须在 1..200 之间");
            }
            query.m_nLimit = static_cast<int>(u64Limit);
            bLimitSeen = true;
        } else if (strKey == "cursor") {
            if (bCursorSeen) {
                throw err::invalidRequest("查询参数不能重复: cursor");
            }
            validateAttributionToken(strValue, "cursor");
            query.m_optCursor = strValue;
            bCursorSeen = true;
        } else if (strKey == "expected_watermark") {
            if (bWatermarkSeen) {
                throw err::invalidRequest("查询参数不能重复: expected_watermark");
            }
            validateAttributionToken(strValue, "expected_watermark");
            query.m_optWatermark = strValue;
            bWatermarkSeen = true;
        } else {
            throw err::invalidRequest("未知查询参数: " + strKey);
        }
    }
    if (bCursorSeen && !bWatermarkSeen) {
        throw err::invalidRequest("cursor 必须与 expected_watermark 一起使用");
    }
    return query;
}

Json validateCollectionTaskWrite(const std::string &strOperation, const Json &jsBody) {
    const std::string strWhat = "采集任务请求体";
    if (!jsBody.is_object()) {
        throw err::invalidRequest(strWhat + " 必须是 JSON 对象");
    }
    const auto fnText = [&](const char *szField, std::size_t nMaxBytes) {
        const std::string strText = requireString(jsBody, szField, nMaxBytes, strWhat);
        if (strText.empty()) {
            throw err::invalidRequest(std::string(szField) + " 不能为空");
        }
        return strText;
    };
    const auto fnPositive = [&](const char *szField) {
        const uint64_t u64Value = requireUint64(jsBody, szField, strWhat);
        if (u64Value == 0) {
            throw err::invalidRequest(std::string(szField) + " 必须是正整数");
        }
        return u64Value;
    };
    if (strOperation == "pending-acceptance" || strOperation == "resume" ||
        strOperation == "cancel") {
        // 完成生命周期写操作只接受预期状态版本与必填原因；其余事实由服务端读取，
        // 不接受客户端自填计数或设备状态。
        checkFields(jsBody, {"expected_state_version", "reason"},
                    {"expected_state_version", "reason"}, strWhat);
        const uint64_t u64Version =
            requireUint64(jsBody, "expected_state_version", strWhat);
        if (u64Version == 0) {
            throw err::invalidRequest("expected_state_version 必须是正整数");
        }
        return {{"expected_state_version", u64Version},
                {"reason", fnText("reason", 4096)}};
    }
    if (strOperation == "create") {
        const std::vector<std::string> vFields = {
            "task_id", "scene_id", "instruction", "target_count", "owner_id", "reason",
            "source"};
        const std::vector<std::string> vRequired = {
            "task_id", "scene_id", "instruction", "target_count", "owner_id", "reason"};
        checkFields(jsBody, vFields, vRequired, strWhat);
        const uint64_t u64Target = fnPositive("target_count");
        // docs/api.md：target_count 取值 1–512，与单任务最多登记 512 次尝试同一上限。
        if (u64Target > 512) {
            throw err::invalidRequest("target_count 必须在 1..512 之间");
        }
        Json jsOut = {{"task_id", fnText("task_id", 128)},
                      {"scene_id", fnText("scene_id", 128)},
                      {"instruction", fnText("instruction", 4096)},
                      {"target_count", u64Target},
                      {"owner_id", fnText("owner_id", 128)},
                      {"reason", fnText("reason", 4096)}};
        const Json jsSource = canonicalCollectionPlanSource(jsBody);
        if (!jsSource.is_null()) {
            jsOut["source"] = jsSource;
        }
        return jsOut;
    }
    if (strOperation == "return-import") {
        checkFields(jsBody, {"artifact"}, {"artifact"}, strWhat);
        return {{"artifact", canonicalFixedArtifact(jsBody, strWhat)}};
    }
    if (strOperation == "plan-feedback") {
        // 结项闭包不可变；反馈不推进任务状态，也不接受 expected_state_version。
        checkFields(jsBody, {"batch_id", "artifact", "reason"},
                    {"batch_id", "artifact", "reason"}, strWhat);
        const std::string strBatchId = fnText("batch_id", 128);
        validateCollectionBatchId(strBatchId);
        return {{"batch_id", strBatchId},
                {"artifact", canonicalFixedArtifact(jsBody, strWhat)},
                {"reason", fnText("reason", 4096)}};
    }
    if (strOperation == "record-attribution-difference" ||
        strOperation == "record-attribution-correction") {
        // 人工归属纠正只接受固定 subject 与 hold/no_credit/resolve 评审，不接受
        // actual/qualification/credit 计数覆盖。cv21 correction 的 resolve 还必须
        // 同时给出原始 resolved refs 与当前 credit_task_ref。
        checkFields(jsBody,
                    {"expected_state_version", "record_id", "supersedes_record_id",
                     "subject", "review"},
                    {"expected_state_version", "record_id", "subject", "review"}, strWhat);
        const uint64_t u64Version = requireUint64(jsBody, "expected_state_version", strWhat);
        if (u64Version == 0) {
            throw err::invalidRequest("expected_state_version 必须是正整数");
        }
        const std::string strRecordId = fnText("record_id", 128);
        validateCollectionAttributionRecordId(strRecordId);
        Json jsOut = {
            {"expected_state_version", u64Version},
            {"record_id", strRecordId},
            {"subject", canonicalCollectionAttributionSubject(jsBody)},
            {"review", canonicalCollectionAttributionReview(
                           jsBody, strOperation == "record-attribution-correction")}};
        if (jsBody.contains("supersedes_record_id")) {
            const std::string strSupersedes = fnText("supersedes_record_id", 128);
            validateCollectionAttributionRecordId(strSupersedes);
            jsOut["supersedes_record_id"] = strSupersedes;
        }
        return jsOut;
    }

    constexpr char kVersion[] = "expected_state_version";
    Json jsOut = {{kVersion, fnPositive(kVersion)}};
    if (strOperation == "issue") {
        checkFields(jsBody, {kVersion, "execution_order_id", "transfer_id"},
                    {kVersion, "execution_order_id", "transfer_id"}, strWhat);
        jsOut["execution_order_id"] = fnText("execution_order_id", 128);
        validateId(jsOut["execution_order_id"].get<std::string>());
        const std::string strTransfer = fnText("transfer_id", 64);
        validateCollectionTransferId(strTransfer);
        jsOut["transfer_id"] = strTransfer;
    } else if (strOperation == "assign") {
        checkFields(jsBody, {kVersion, "operator_id", "robot_id", "allocated_count",
                            "planned_start_at", "planned_end_at"},
                    {kVersion, "operator_id", "robot_id", "allocated_count"}, strWhat);
        jsOut["operator_id"] = fnText("operator_id", 128);
        jsOut["robot_id"] = fnText("robot_id", 128);
        jsOut["allocated_count"] = fnPositive("allocated_count");
        for (const char *szField : {"planned_start_at", "planned_end_at"}) {
            if (jsBody.contains(szField) && !jsBody[szField].is_null()) {
                jsOut[szField] = fnText(szField, 64);
            }
        }
    } else if (strOperation == "register") {
        checkFields(jsBody, {kVersion, "execution_order_id", "artifact"},
                    {kVersion, "execution_order_id", "artifact"}, strWhat);
        jsOut["execution_order_id"] = fnText("execution_order_id", 128);
        jsOut["artifact"] = canonicalFixedArtifact(jsBody, strWhat);
    } else if (strOperation == "order-revise") {
        // 执行单身份只取路径；正文不得自行指定 execution_order_id 或其他身份字段。
        checkFields(jsBody, {kVersion, "execution_order_ref", "operator_id", "robot_id",
                             "allocated_count", "planned_start_at", "planned_end_at",
                             "reason"},
                    {kVersion, "execution_order_ref", "operator_id", "robot_id",
                     "allocated_count", "reason"}, strWhat);
        jsOut["execution_order_ref"] = canonicalCollectionOrderRef(jsBody);
        jsOut["operator_id"] = fnText("operator_id", 128);
        jsOut["robot_id"] = fnText("robot_id", 128);
        jsOut["allocated_count"] = fnPositive("allocated_count");
        for (const char *szField : {"planned_start_at", "planned_end_at"}) {
            if (jsBody.contains(szField) && !jsBody[szField].is_null()) {
                jsOut[szField] = fnText(szField, 64);
            }
        }
        jsOut["reason"] = fnText("reason", 4096);
    } else if (strOperation == "cancel-request") {
        checkFields(jsBody, {kVersion, "execution_order_ref", "request_id", "reason"},
                    {kVersion, "execution_order_ref", "request_id", "reason"}, strWhat);
        jsOut["execution_order_ref"] = canonicalCollectionOrderRef(jsBody);
        const std::string strRequestId = fnText("request_id", 64);
        validateCollectionTransferId(strRequestId);
        jsOut["request_id"] = strRequestId;
        jsOut["reason"] = fnText("reason", 4096);
    } else if (strOperation == "cancel-confirm") {
        checkFields(jsBody, {kVersion, "execution_order_ref", "request_id",
                             "cancel_record_id", "producer", "occurred_at", "reason"},
                    {kVersion, "execution_order_ref", "request_id", "cancel_record_id",
                     "producer", "occurred_at", "reason"}, strWhat);
        jsOut["execution_order_ref"] = canonicalCollectionOrderRef(jsBody);
        const std::string strRequestId = fnText("request_id", 64);
        validateCollectionTransferId(strRequestId);
        jsOut["request_id"] = strRequestId;
        jsOut["cancel_record_id"] = fnText("cancel_record_id", 256);
        const auto iterProducer = jsBody.find("producer");
        if (iterProducer == jsBody.end() || !iterProducer->is_object()) {
            throw err::invalidRequest("producer 必须是 JSON 对象");
        }
        checkFields(*iterProducer, {"component", "version"}, {"component", "version"},
                    "producer");
        jsOut["producer"] = {
            {"component", requireString(*iterProducer, "component", 128, "producer")},
            {"version", requireString(*iterProducer, "version", 64, "producer")}};
        const std::string strOccurredAt = fnText("occurred_at", 64);
        if (!parseRfc3339(strOccurredAt).has_value()) {
            throw err::invalidRequest("occurred_at 必须是带时区的 RFC 3339");
        }
        jsOut["occurred_at"] = strOccurredAt;
        jsOut["reason"] = fnText("reason", 4096);
    } else if (strOperation == "dispose") {
        checkFields(jsBody, {kVersion, "execution_order_id", "disposition", "reason"},
                    {kVersion, "execution_order_id", "disposition", "reason"}, strWhat);
        jsOut["execution_order_id"] = fnText("execution_order_id", 128);
        jsOut["disposition"] = fnText("disposition", 32);
        jsOut["reason"] = fnText("reason", 4096);
    } else if (strOperation == "close") {
        checkFields(jsBody, {kVersion, "reason", "accept_shortfall"},
                    {kVersion, "reason"}, strWhat);
        jsOut["reason"] = fnText("reason", 4096);
        if (jsBody.contains("accept_shortfall")) {
            if (!jsBody["accept_shortfall"].is_boolean()) {
                throw err::invalidRequest("accept_shortfall 必须是布尔值");
            }
            if (jsBody["accept_shortfall"] == true) jsOut["accept_shortfall"] = true;
        }
    } else if (strOperation == "reopen" ||
               strOperation == "activate" || strOperation == "discard-revision") {
        checkFields(jsBody, {kVersion, "reason"}, {kVersion, "reason"}, strWhat);
        jsOut["reason"] = fnText("reason", 4096);
    } else if (strOperation == "revise") {
        // 修订只能改任务要求字段；空修订会让“新版本”没有语义，直接 400。
        checkFields(jsBody,
                    {kVersion, "reason", "task_id", "scene_id", "instruction",
                     "target_count", "owner_id"},
                    {kVersion, "reason"}, strWhat);
        jsOut["reason"] = fnText("reason", 4096);
        bool bChanged = false;
        for (const char *szField : {"task_id", "scene_id", "owner_id"}) {
            if (jsBody.contains(szField)) {
                jsOut[szField] = fnText(szField, 128);
                bChanged = true;
            }
        }
        if (jsBody.contains("instruction")) {
            jsOut["instruction"] = fnText("instruction", 4096);
            bChanged = true;
        }
        if (jsBody.contains("target_count")) {
            const uint64_t u64Target = fnPositive("target_count");
            if (u64Target > 512) {
                throw err::invalidRequest("target_count 必须在 1..512 之间");
            }
            jsOut["target_count"] = u64Target;
            bChanged = true;
        }
        if (!bChanged) {
            throw err::invalidRequest("revise 至少需要修改一个任务字段");
        }
    } else {
        checkFields(jsBody, {kVersion}, {kVersion}, strWhat);  // confirm、refresh
    }
    return jsOut;
}

// 领取能力集合的结构校验：只翻译形状，匹配规则留在引擎。
//
// - converters 是 `{name, version}` 对象数组，name 必填、version 可省略；模式、报告格式、
//   规则、提取器与配置契约版本是字符串数组，原样交给引擎做区分大小写的精确匹配。
// - 未知字段忽略：能力声明会随 Worker 升级扩展，多出来的字段不改变已知字段的含义。
// - 条目上限 128、单项 128 字节：能力集合只用于调度匹配，不承载正文。
Json parseClaimCapabilities(const Json &jsCapabilities) {
    if (!jsCapabilities.is_object()) {
        throw err::invalidRequest("capabilities 必须是 JSON 对象");
    }
    constexpr size_t kMaxEntries = 128;
    constexpr size_t kMaxEntryBytes = 128;
    Json jsOut = Json::object();
    if (const auto iterConverters = jsCapabilities.find("converters");
        iterConverters != jsCapabilities.end()) {
        if (!iterConverters->is_array() || iterConverters->size() > kMaxEntries) {
            throw err::invalidRequest("capabilities.converters 必须是数组且不超过 128 条");
        }
        Json jsList = Json::array();
        for (const Json &jsItem : *iterConverters) {
            if (!jsItem.is_object()) {
                throw err::invalidRequest("capabilities.converters 的条目必须是对象");
            }
            Json jsEntry = {{"name", requireString(jsItem, "name", kMaxEntryBytes,
                                                   "capabilities.converters")}};
            if (const auto iterVersion = jsItem.find("version");
                iterVersion != jsItem.end() && !iterVersion->is_null()) {
                jsEntry["version"] = requireString(jsItem, "version", kMaxEntryBytes,
                                                   "capabilities.converters");
            }
            jsList.push_back(jsEntry);
        }
        jsOut["converters"] = jsList;
    }
    for (const char *szField : {"modes", "report_schema_versions", "qc_rule_versions",
                                "extractor_versions", "config_contract_versions"}) {
        const auto iterField = jsCapabilities.find(szField);
        if (iterField == jsCapabilities.end()) {
            continue;
        }
        if (!iterField->is_array() || iterField->size() > kMaxEntries) {
            throw err::invalidRequest(std::string("capabilities.") + szField +
                                      " 必须是数组且不超过 128 条");
        }
        Json jsList = Json::array();
        for (const Json &jsItem : *iterField) {
            if (!jsItem.is_string()) {
                throw err::invalidRequest(std::string("capabilities.") + szField +
                                          " 的条目必须是字符串");
            }
            const std::string strValue = jsItem.get<std::string>();
            validateText(strValue, kMaxEntryBytes, std::string("capabilities.") + szField);
            jsList.push_back(strValue);
        }
        jsOut[szField] = jsList;
    }
    return jsOut;
}

}  // namespace

engine::EngineResult normalizeEngineFailure(const engine::EngineResult &result) {
    // 只认错误体里的业务码，不按状态或措辞匹配。
    //
    // - 引擎在不同写方法上把 commit() 的业务失败包成 EngineResult 时用的状态并不统一
    //   （409 与 503 都可能）。
    // - 客户端依赖的是 code（docs/api.md 错误表按 code 分类，不按 message）。
    if (!result.m_jsBody.is_object() || !result.m_jsBody.contains("error") ||
        !result.m_jsBody["error"].is_object()) {
        return result;
    }
    const Json &jsError = result.m_jsBody["error"];
    const auto iterCode = jsError.find("code");
    if (iterCode == jsError.end() || !iterCode->is_string() ||
        iterCode->get<std::string>() != kNodeNotMemberCode) {
        return result;
    }
    // 对外固定为 503 与契约正文，措辞由网关统一，不由引擎各方法决定。
    // 被移除节点是终态，客户端据此停止重试并交运维处理；liveness/readiness 的边界见
    // docs/api.md。
    engine::EngineResult resOut = result;
    resOut.m_nStatus = 503;
    resOut.m_jsBody = Json{{"error", {{"code", kNodeNotMemberCode},
                                      {"message", kNodeNotMemberMessage}}}};
    return resOut;
}

void requireAdminSession(const RequestContext &ctxRequest) {
    // 无有效用户会话（Cookie 与程序会话都没解析成功）即 401。
    // 旧项目令牌不属于用户会话（m_bWebSession 为假），管理端点天然不接受它。
    if (!ctxRequest.m_bWebSession) {
        throw err::unauthorized("需要管理员用户会话");
    }
    // 有会话但非管理员即 403（初判；apply 会再复核当前角色与禁用/撤销状态）。
    if (!ctxRequest.m_infoSession.m_bAdmin) {
        throw err::forbidden("需要管理员权限");
    }
}

EngineGateway::EngineGateway(const Config &pConfig) : m_config(pConfig) {
    // 唯一存储后端：经工厂装配，网关不直接依赖 DistributedEngine 实现。
    m_upEngine = engine::createStorageEngine(m_config);
}

// 可测性构造（见头文件说明）：接管调用方传入的引擎，不经工厂。只多一条注入
// 路径，公开构造与所有对外行为、HTTP 契约均不变。
EngineGateway::EngineGateway(const Config &pConfig,
                             std::unique_ptr<engine::StorageEngine> upEngine)
    : m_config(pConfig), m_upEngine(std::move(upEngine)) {}

EngineGateway::~EngineGateway() { stop(); }

bool EngineGateway::start() { return m_upEngine->start(); }

void EngineGateway::stop() {
    if (m_upEngine != nullptr) {
        m_upEngine->stop();
    }
}

bool EngineGateway::ready(std::string &strDetail) {
    if (m_upEngine == nullptr) {
        strDetail = "引擎未启动";
        return false;
    }
    return m_upEngine->ready(strDetail);
}

std::optional<uint64_t> EngineGateway::stagingBytes() {
    if (m_upEngine == nullptr) {
        return std::nullopt;
    }
    const engine::EngineResult result = m_upEngine->collectMetrics();
    if (result.m_nStatus != 200 || !result.m_jsBody.is_object() ||
        !result.m_jsBody.contains("staging_bytes")) {
        return std::nullopt;
    }
    const Json &jsStaging = result.m_jsBody["staging_bytes"];
    if (!jsStaging.is_number_unsigned()) {
        return std::nullopt;  // 引擎已明确表示"本次采集失败"（null）。
    }
    return jsStaging.get<uint64_t>();
}

void EngineGateway::respond(RequestContext &ctxRequest,
                            const engine::EngineResult &resultEngine) {
    // 协议翻译：被移除节点的业务失败在这里统一成 503（其它码原样透传）。
    const engine::EngineResult result = normalizeEngineFailure(resultEngine);
    // 直接返回的 EngineResult 与异常出口都只在此处计量一次。
    // 否则写入未达多数派等正常错误返回会漏计，压测中的失败响应数与 Prometheus
    // 计数器会明显不一致。
    if (result.m_nStatus >= 400) {
        std::string strCode;
        std::string strMessage;
        if (result.m_jsBody.is_object()) {
            const auto iterError = result.m_jsBody.find("error");
            if (iterError != result.m_jsBody.end() && iterError->is_object()) {
                const auto iterCode = iterError->find("code");
                const auto iterMessage = iterError->find("message");
                if (iterCode != iterError->end() && iterCode->is_string())
                    strCode = iterCode->get<std::string>();
                if (iterMessage != iterError->end() && iterMessage->is_string())
                    strMessage = iterMessage->get<std::string>();
            }
        }
        if (result.m_nStatus == 507) {
            Metrics::instance().increment("sp_write_rejected_capacity_total");
        } else if (strCode == "database_unavailable") {
            Metrics::instance().increment("sp_db_unavailable_total");
        }
        if (result.m_nStatus >= 500) {
            logWarn("http.request_failed", {{"request_id", ctxRequest.m_strRequestId},
                {"route", ctxRequest.m_strRouteName}, {"code", strCode},
                {"message", strMessage}});
        }
    }
    ctxRequest.m_resResponse.m_nStatus = result.m_nStatus;
    ctxRequest.m_resResponse.m_bHeadOnly = result.m_bHeadOnly;
    if (result.m_optBody.has_value()) {
        // 非 JSON 正文（blob 字节）：直接写出，不设 JSON Content-Type。
        ctxRequest.m_resResponse.m_strBody = *result.m_optBody;
        ctxRequest.m_resResponse.setHeader("Content-Type", "application/octet-stream");
    } else if (result.m_spChunked != nullptr) {
        // 分块流式正文：不整段入内存，接入层按块拉取写出。
        ctxRequest.m_resResponse.m_spChunked = result.m_spChunked;
        ctxRequest.m_resResponse.setHeader("Content-Type", "application/octet-stream");
    } else if (result.m_nStatus == 204) {
        ctxRequest.m_resResponse.m_strBody.clear();
    } else {
        ctxRequest.m_resResponse.m_strBody =
            result.m_jsBody.is_null() ? std::string() : dumpJson(result.m_jsBody);
        ctxRequest.m_resResponse.setHeader("Content-Type", "application/json; charset=utf-8");
    }
    // 真实正文长度（HEAD 也要）：有它才能写正确的 Content-Length，SDK 据此校验下载。
    ctxRequest.m_resResponse.m_optChunkedLength = result.m_optChunkedLength;
    // 引擎返回的附加响应头（ETag/Content-Range/Accept-Ranges 等）。
    for (const auto &[strName, strValue] : result.m_vHeaders) {
        ctxRequest.m_resResponse.setHeader(strName, strValue);
    }
}

std::string EngineGateway::pathParam(const RequestContext &ctxRequest,
                                     const std::string &strKey) const {
    // 路径参数由路由匹配阶段填入；缺失说明路由模板与读取处不一致。
    const auto iterParam = ctxRequest.m_mapPathParams.find(strKey);
    if (iterParam == ctxRequest.m_mapPathParams.end()) {
        throw err::invalidRequest("路径缺少参数: " + strKey);
    }
    return iterParam->second;
}

// 解析路径参数为 int；超过 int 上限即 400。
int EngineGateway::pathInt(const RequestContext &ctxRequest, const std::string &strKey) const {
    const uint64_t u64Value = parseUint64(pathParam(ctxRequest, strKey), strKey);
    if (u64Value > 2147483647ULL) {
        throw err::invalidRequest(strKey + " 超出范围");
    }
    return static_cast<int>(u64Value);
}

uint64_t EngineGateway::requireUint64Path(const RequestContext &ctxRequest,
                                          const std::string &strKey,
                                          const std::string &strWhat) const {
    // episode 序号允许 0 且可能超出 int；用无符号解析，越界交给业务层判空。
    return parseUint64(pathParam(ctxRequest, strKey), strWhat);
}

bool EngineGateway::isClusterVoter() const {
    return m_upEngine->isClusterVoter();
}

void EngineGateway::authenticate(RequestContext &ctxRequest, bool bRequireWrite) {
    const std::string strAuthorization =
        ctxRequest.m_request.headerOr("authorization", std::string());
    // 引擎接受裸令牌（内部按摘要查表）；这里剥离 Bearer 前缀并校验十六进制格式。
    const std::string strPrefix = "Bearer ";
    if (strAuthorization.size() <= strPrefix.size() ||
        strAuthorization.compare(0, strPrefix.size(), strPrefix) != 0) {
        throw err::unauthorized("缺少 Bearer 令牌");
    }
    const std::string strToken = strAuthorization.substr(strPrefix.size());
    for (char cChar : strToken) {
        const bool bHex = (cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f');
        if (!bHex) {
            throw err::unauthorized("令牌格式不合法");
        }
    }
    // 与 respond() 同一映射：鉴权是每个业务请求的第一道出口，被移除节点也必须得到 503。
    const engine::EngineResult result =
        normalizeEngineFailure(m_upEngine->authenticate(strToken, bRequireWrite));
    if (result.m_nStatus != 200) {
        throw Error(result.m_nStatus, result.m_jsBody["error"].value("code", "unauthorized"),
                    result.m_jsBody["error"].value("message", "鉴权失败"));
    }
    ctxRequest.m_strProjectId = result.m_jsBody.value("project_id", "");
    ctxRequest.m_bCanWrite = result.m_jsBody.value("can_write", false);
    ctxRequest.m_strTokenFingerprint = result.m_jsBody.value("token_fingerprint", "");
}

void EngineGateway::runMaintenance() {
    for (const char *szDomain :
         {"uploads", "gc", "sessions", "repair", "snapshot", "ai"}) {
        runMaintenanceDomain(szDomain);
    }
}

void EngineGateway::runMaintenanceDomain(const std::string &strDomain) {
    if (m_upEngine == nullptr) {
        return;
    }
    if (strDomain == "uploads") {
        m_upEngine->recoverAssembling(256);
        m_upEngine->expireStaleUploads(256);
        m_upEngine->cleanupTemporaryDirs(256);
    } else if (strDomain == "gc") {
        m_upEngine->purgeDeletedVersions(256);
        m_upEngine->reclaimOrphans(256);
        m_upEngine->auditChunkRefs(256);
    } else if (strDomain == "sessions") {
        m_upEngine->sweepLoginAttempts(256);
        m_upEngine->sweepIdempotency(256);
        // §8：死会话（过期或撤销）不回收会永久留在状态机并进入快照。
        m_upEngine->sweepWebSessions(256);
        m_upEngine->recoverExpiredLeases(256);
        // §5.9.4：管理记录保留期回收（Leader 门控、有界批、经 Raft）。
        // adminop/ 只按日志压缩边界删：未压缩到的记录即使很旧也保留。admin_audit/ 只在
        // ADMIN_AUDIT_RETENTION_DAYS > 0 时按显式保留期删（默认不回收）。
        m_upEngine->reclaimAdminOpRecords(256);
        m_upEngine->pruneAdminAuditRecords(256);
    } else if (strDomain == "repair") {
        m_upEngine->repairMissingReplicas(256);
    } else if (strDomain == "snapshot") {
        m_upEngine->maybeSnapshot();
    } else if (strDomain == "ai") {
        // 既有 cv27 过期 CAS：仅 Leader、单激活项目、单任务页、无重试/网络。
        m_upEngine->expireAiTasks(64);
    }
}

void EngineGateway::refreshRuntimeMetrics() {
    if (m_upEngine == nullptr) {
        return;
    }
    // 引擎自身的运行时指标（Raft 角色、任期、apply lag 等）以 gauge 发布，供 /metrics
    // 暴露。网关只做协议翻译，只消费契约里的 EngineResult，不读引擎内部键。
    // 与 runMaintenance 独立：本函数只读且幂等，可由 1-5 秒的轻量循环高频调用。
    const auto resMetrics = m_upEngine->collectMetrics();
    if (resMetrics.m_nStatus == 200) {
        Metrics::instance().setGauge("sp_raft_term",
                                     resMetrics.m_jsBody.value("term", 0ULL));
        Metrics::instance().setGauge("sp_raft_commit_index",
                                     resMetrics.m_jsBody.value("commit_index", 0ULL));
        Metrics::instance().setGauge("sp_raft_applied_index",
                                     resMetrics.m_jsBody.value("applied_index", 0ULL));
        Metrics::instance().setGauge("sp_raft_apply_lag",
                                     resMetrics.m_jsBody.value("apply_lag", 0ULL));
        Metrics::instance().setGauge("sp_raft_is_leader",
                                     resMetrics.m_jsBody.value("role", std::string()) == "leader"
                                         ? 1
                                         : 0);
        const auto iterFiles = resMetrics.m_jsBody.find("staging_files");
        Metrics::instance().setGauge("sp_staging_files_sample_valid",
            iterFiles != resMetrics.m_jsBody.end() && iterFiles->is_number_unsigned() ? 1 : 0);
        if (iterFiles != resMetrics.m_jsBody.end() && iterFiles->is_number_unsigned()) {
            Metrics::instance().setGauge("sp_staging_files", iterFiles->get<uint64_t>());
        }
        Metrics::instance().setGauge("sp_storage_metrics_sample_age_ms",
            resMetrics.m_jsBody.value("sample_age_ms", int64_t{-1}));
        const auto iterBudget = resMetrics.m_jsBody.find("write_budget_reserved_bytes");
        const bool bBudgetValid = iterBudget != resMetrics.m_jsBody.end() && iterBudget->is_number_unsigned();
        Metrics::instance().setGauge("sp_write_budget_sample_valid", bBudgetValid ? 1 : 0);
        if (bBudgetValid) {
            Metrics::instance().setGaugeDouble("sp_write_budget_reserved_bytes",
                static_cast<double>(iterBudget->get<uint64_t>()));
        }
    } else {
        Metrics::instance().setGauge("sp_write_budget_sample_valid", 0);
    }
}

namespace {

// 取出引擎放在错误 JSON 的 audit 字段里的审计上下文（§8.5）。
//
// - 只保留字符串值，交给调用方写审计。
// - 这些字段不会进入响应体：响应只由 code 与 message 组装。
std::vector<std::pair<std::string, std::string>> auditFieldsOf(const nlohmann::json &jsError) {
    std::vector<std::pair<std::string, std::string>> vOut;
    if (jsError.is_object() && jsError.contains("audit") && jsError["audit"].is_object()) {
        for (const auto &[strKey, jsValue] : jsError["audit"].items()) {
            if (jsValue.is_string()) {
                vOut.emplace_back(strKey, jsValue.get<std::string>());
            }
        }
    }
    return vOut;
}

}  // namespace

void EngineGateway::throwIfError(const engine::EngineResult &resultEngine) {
    // 与 respond() 同一映射：Web 会话/账号接口经异常出口，也必须拿到 503 + 契约正文。
    const engine::EngineResult result = normalizeEngineFailure(resultEngine);
    if (result.m_nStatus == 200 || result.m_nStatus == 204) {
        return;
    }
    const std::string strCode =
        result.m_jsBody.contains("error")
            ? result.m_jsBody["error"].value("code", "internal_error")
            : "internal_error";
    const std::string strMessage =
        result.m_jsBody.contains("error")
            ? result.m_jsBody["error"].value("message", "引擎错误")
            : "引擎错误";
    Error errorResult(result.m_nStatus, strCode, strMessage);
    // 429/锁定需要透传 Retry-After（引擎在 headers 中给出）。
    for (const auto &[strName, strValue] : result.m_vHeaders) {
        if (strName == "Retry-After") {
            errorResult.m_optHeader = std::make_pair(strName, strValue);
        }
    }
    // 审计上下文取自原始结果：规范化只替换对外正文，不改变 §8.5 的字段提取。
    errorResult.m_vAudit =
        auditFieldsOf(resultEngine.m_jsBody.contains("error") ? resultEngine.m_jsBody["error"]
                                                              : Json::object());
    throw errorResult;
}

WebAuthLogin EngineGateway::login(const std::string &strUsername, const std::string &strPassword,
                                  const std::string &strClient, const std::string &strClientIp) {
    const engine::EngineResult result =
        m_upEngine->webLogin(strUsername, strPassword, strClient, strClientIp);
    throwIfError(result);
    WebAuthLogin resLogin;
    resLogin.m_jsPublic = result.m_jsBody;
    // 会话明文由引擎放在 session_token；调用方按 client 决定写 Cookie 或正文。
    resLogin.m_strSessionPlain = result.m_jsBody.value("session_token", "");
    return resLogin;
}

std::optional<WebSessionInfo> EngineGateway::resolveSession(
    const std::string &strSessionPlaintext, const std::string &strProjectId, bool bTouch) {
    const std::string strDigest = tokenDigest(strSessionPlaintext);
    const engine::EngineResult result = m_upEngine->webSession(strDigest, strProjectId, bTouch);
    if (result.m_nStatus == 401) {
        // 仅"会话过期"需要抛错，客户端据此清理 Cookie 并回登录页。
        // 未知会话返回 nullopt，让调用方回退到旧 Token 路径（shadow 窗口）。
        const std::string strCode = result.m_jsBody["error"].value("code", "unauthorized");
        if (strCode == "session_expired") {
            Error errorExpired(401, strCode,
                               result.m_jsBody["error"].value("message", "会话已过期"));
            errorExpired.m_vAudit = auditFieldsOf(result.m_jsBody["error"]);
            throw errorExpired;
        }
        return std::nullopt;
    }
    if (result.m_nStatus != 200) {
        throwIfError(result);
        return std::nullopt;
    }
    WebSessionInfo session;
    session.m_strUserId = result.m_jsBody.value("user_id", "");
    session.m_strUsername = result.m_jsBody.value("username", "");
    session.m_strDisplayName = result.m_jsBody.value("display_name", "");
    // 管理员角色（§5.9.3）：管理端点的权限初判依据，apply 仍会复核当前状态。
    session.m_bAdmin = result.m_jsBody.value("admin", false);
    session.m_strProjectId = result.m_jsBody.value("project_id", "");
    session.m_bCanWrite = result.m_jsBody.value("can_write", false);
    session.m_jsPermissions = result.m_jsBody.value("permissions", Json::array());
    session.m_strDigest = strDigest;
    session.m_strFingerprint = result.m_jsBody.value("session_fingerprint", "");
    session.m_strCsrfDigest = result.m_jsBody.value("csrf_digest", "");
    session.m_strScope = result.m_jsBody.value("scope", "");
    session.m_strExpiresAt = result.m_jsBody.value("expires_at", "");
    session.m_strKind = result.m_jsBody.value("session_kind", "browser");
    session.m_jsProjects = result.m_jsBody.value("projects", Json::array());
    return session;
}

void EngineGateway::touchSession(const std::string &strSessionPlaintext) {
    // 引擎在 webSession 读取时按需刷新 last_seen_at；此处无需额外动作。
    (void)strSessionPlaintext;
}

void EngineGateway::renewCsrf(const WebSessionInfo &session, const std::string &strNewCsrfPlain) {
    const std::string strCsrfDigest = tokenDigest(strNewCsrfPlain);
    const engine::EngineResult result =
        m_upEngine->webRenewCsrf(session.m_strDigest, strCsrfDigest);
    throwIfError(result);
}

Json EngineGateway::selectProject(const WebSessionInfo &session, const std::string &strProjectId) {
    const engine::EngineResult result =
        m_upEngine->webSelectProject(session.m_strDigest, strProjectId);
    throwIfError(result);
    return result.m_jsBody;
}

void EngineGateway::logout(const std::string &strSessionDigest) {
    const engine::EngineResult result = m_upEngine->webLogout(strSessionDigest);
    throwIfError(result);
}

Json EngineGateway::projectsForSession(const WebSessionInfo &session) {
    return session.m_jsProjects;
}

bool EngineGateway::authReady(std::string &strDetail) {
    // 引擎就绪即可开展账号会话（会话状态在 Raft 状态机内）。
    return ready(strDetail);
}

namespace {

// 已在命令体内自带全局 admin request_authorization 的 AI 管理写路由。
// 这些精确路由必须豁免通用注入，否则工作流/项目权限开启时 commit 会用所选会话项目
// 覆盖命令内的空 project_id，apply 随即以“管理员授权上下文非法”拒绝。
// annotation-preview-rebind 等没有命令内授权，故意不在此列。
bool aiManagementCommandOwnsAuthorization(const std::string &strRouteName) {
    return strRouteName == "PUT /v1/admin/ai/openai-config" ||
           strRouteName == "POST /v1/admin/features/ai" ||
           strRouteName == "POST /v1/admin/ai-workers" ||
           strRouteName == "PUT /v1/admin/ai-workers/{id}" ||
           strRouteName == "PUT /v1/admin/projects/{id}/ai-activation" ||
           strRouteName == "PUT /v1/admin/projects/{id}/ai-qc-activation" ||
           strRouteName == "POST /v1/admin/projects/{id}/ai-activation/disable" ||
           strRouteName == "POST /v1/admin/projects/{id}/ai-qc-activation/disable" ||
           strRouteName == "POST /v1/admin/ai-workers/{id}/credential" ||
           strRouteName == "POST /v1/admin/ai-workers/{id}/credential/revoke";
}

}  // namespace

void EngineGateway::handle(RequestContext &ctxRequest) {
    std::optional<engine::RequestAuthorization> optAuthorization;
    // AI 准入/执行命令与管理命令自带受信身份对象；不注入通用 request_authorization，
    // 避免把 ai.execute 误映射为项目权限、覆盖命令内的专用 worker 身份，或把管理命令
    // 的全局 admin 作用域改写为所选会话项目。后者在工作流/项目权限开启时会让 commit
    // 覆盖命令内 project_id="" 的授权，apply 随即以“管理员授权上下文非法”拒绝。
    //
    // 只豁免已核实“命令体内自带授权”的精确路由；annotation-preview-rebind 等没有
    // 命令内授权的路由继续走通用注入。
    const std::string &strRouteName = ctxRequest.m_strRouteName;
    const bool bCommandOwnsAuthorization =
        strRouteName == "POST /v1/ai-tasks" ||
        strRouteName == "POST /v1/ai-tasks/{id}/claim" ||
        strRouteName == "POST /v1/ai-tasks/{id}/windows/{window}/begin-call" ||
        strRouteName == "POST /v1/ai-tasks/{id}/windows/{window}/result" ||
        aiManagementCommandOwnsAuthorization(strRouteName);
    if (!bCommandOwnsAuthorization && ctxRequest.m_bWebSession &&
        ctxRequest.m_request.m_strMethod != "GET" &&
        ctxRequest.m_request.m_strMethod != "HEAD") {
        engine::RequestAuthorization authorization;
        authorization.m_pEngine = m_upEngine.get();
        authorization.m_strProject = ctxRequest.m_strProjectId;
        authorization.m_strUser = ctxRequest.m_infoSession.m_strUserId;
        authorization.m_strSessionDigest = ctxRequest.m_infoSession.m_strDigest;
        // 初判权限来自路由表声明（handlers.cpp 注册处），不按路径子串猜测。
        // 权限值为 "engine" 时表示由引擎按操作逐个判定（quality 与 training 族）。
        authorization.m_strPermission =
            ctxRequest.m_pRoute != nullptr && ctxRequest.m_pRoute->m_strRequiredPermission == "engine"
                ? std::string() : (ctxRequest.m_pRoute != nullptr ? ctxRequest.m_pRoute->m_strRequiredPermission : "data.manage");
        const std::string &strRoute = ctxRequest.m_strRouteName;
        // 只有这两条路由的权限取决于请求体（转换器类型、领取用途），按精确路由名覆盖。
        // 请求体只在初判处读取，最终裁决在引擎 apply。
        if (strRoute == "POST /v1/conversions" &&
            ctxRequest.parseBodyJson("转换请求体").value("converter", "") == "lerobot-event-qc") {
            authorization.m_strPermission = "quality.review";  // 质检转换的领取按审核权限
        }
        if (strRoute == "POST /v1/packages/{id}/annotation/episodes/{episode}/claim") {
            const Json jsBody = ctxRequest.bodyPresent() ? ctxRequest.parseBodyJson("领取请求体") : Json::object();
            authorization.m_strPurpose = jsBody.value("purpose", "annotation");
            if (authorization.m_strPurpose != "annotation" && authorization.m_strPurpose != "review") throw err::invalidRequest("领取用途只能为标注或审核");
            authorization.m_strPermission = authorization.m_strPurpose == "review" ? "quality.review" : "annotation.edit";
        }
        optAuthorization = authorization;
    }
    engine::RequestAuthorizationScope scopeAuthorization(std::move(optAuthorization));
    try {
        // 请求体此时已装载，可按转换器/领取用途完成细粒度初判；apply 仍复核撤权竞态。
        if (engine::s_optRequestAuthorization.has_value() && !ctxRequest.m_infoSession.m_bAdmin) {
            const std::string &strPermission = engine::s_optRequestAuthorization->m_strPermission;
            const bool bAllowed = strPermission.empty() || (strPermission == "annotation.lease"
                ? (hasProjectPermission(ctxRequest.m_infoSession.m_jsPermissions, "annotation.edit") ||
                   hasProjectPermission(ctxRequest.m_infoSession.m_jsPermissions, "quality.review"))
                : hasProjectPermission(ctxRequest.m_infoSession.m_jsPermissions, strPermission));
            if (!bAllowed) throw err::forbidden("当前项目没有执行此操作的权限");
        }
        dispatch(ctxRequest);
    } catch (const Error &errorRequest) {
        engine::EngineResult result{errorRequest.m_nStatus,
            {{"error", {{"code", errorRequest.m_strCode}, {"message", errorRequest.what()},
                         {"request_id", ctxRequest.m_strRequestId}}}}};
        if (errorRequest.m_optHeader.has_value()) {
            result.m_vHeaders.push_back(*errorRequest.m_optHeader);
        }
        respond(ctxRequest, result);
    }
}

void EngineGateway::dispatch(RequestContext &ctxRequest) {
    const std::string &strName = ctxRequest.m_strRouteName;

    // 管理端点（§5.9.3）：权限初判（requireAdminSession）已在认证阶段由路由的
    // AuthMode::kAdminSession 完成，此处只做协议翻译与受信构造。
    if (handleQcWorkerReadiness(ctxRequest)) return;
    if (handleAi(ctxRequest)) return;
    if (handleLineage(ctxRequest)) return;
    if (handleWorkflow(ctxRequest)) return;
    if (handleActiveLearning(ctxRequest)) return;
    if (handleCollectionTasks(ctxRequest)) return;
    if (strName.find("/v1/admin/") != std::string::npos && handleAdmin(ctxRequest)) {
        return;
    }
    if (handleUploads(ctxRequest) || handleBlobs(ctxRequest) ||
        handlePackages(ctxRequest) || handleConversions(ctxRequest) ||
        handleAnnotations(ctxRequest)) {
        return;
    }
    throw err::internal("网关缺少路由处理器: " + strName);
}

bool EngineGateway::handleQcWorkerReadiness(RequestContext &ctxRequest) {
    if (ctxRequest.m_strRouteName != "POST /v1/quality/worker-heartbeat") return false;
    const Json jsBody = validateQcWorkerHeartbeatBody(ctxRequest);
    respond(ctxRequest, m_upEngine->qcWorkerReadinessHeartbeat(
                            ctxRequest.m_infoSession.m_strDigest, jsBody));
    return true;
}

bool EngineGateway::handleActiveLearning(RequestContext &ctxRequest) {
    const std::string &strName = ctxRequest.m_strRouteName;
    const bool bCapability = strName == "GET /v1/active-learning/capability";
    const bool bInspect = strName == "GET /v1/active-learning/feedback/inspect";
    if (bCapability || bInspect) {
        // 会话必须已选当前项目；管理员也不能用请求参数覆盖项目。
        if (ctxRequest.m_strProjectId.empty()) {
            throw err::projectRequired("会话尚未选择项目");
        }
        // data.read 是业务读权限：管理员按管理员身份放行，其余按当前项目显式权限判定。
        if (!ctxRequest.m_infoSession.m_bAdmin &&
            !hasProjectPermission(ctxRequest.m_infoSession.m_jsPermissions, "data.read")) {
            throw err::forbidden("当前项目没有执行此操作的权限");
        }
        if (ctxRequest.bodyPresent() || ctxRequest.m_request.m_bHasBody) {
            throw err::invalidRequest("该接口不接受请求体");
        }

        if (bCapability) {
            respond(ctxRequest, m_upEngine->activeLearningCapability(ctxRequest.m_strProjectId));
            return true;
        }

        const ActiveLearningInspectQuery query = parseActiveLearningInspectQuery(ctxRequest);
        respond(ctxRequest, m_upEngine->inspectActiveLearningFeedback(
                                ctxRequest.m_strProjectId, query.m_strPackageId, query.m_nVersion,
                                query.m_strManifestDigest, query.m_strPath, query.m_strSha256));
        return true;
    }

    if (strName == "POST /v1/active-learning/recollection-preview") {
        (void)parseWorkflowQuery(ctxRequest, false, false, false);
        if (!ctxRequest.bodyPresent() ||
            bufferedBodyBytes(ctxRequest) > kActiveLearningMaxRequestBodyBytes) {
            throw err::invalidRequest("复采预览请求体缺失或超过上限");
        }
        respond(ctxRequest, m_upEngine->activeLearningRequest(
                                ctxRequest.m_strProjectId,
                                ctxRequest.m_infoSession.m_strUserId,
                                ctxRequest.m_infoSession.m_strDigest, "recollection-preview",
                                ctxRequest.parseBodyJson("复采预览请求体"), ""));
        ctxRequest.m_resResponse.setHeader("Cache-Control", "private, no-store");
        return true;
    }

    // 工作流路由 -> 固定操作名。路径动作不进入输入，客户端不能自选 op。
    std::string strOperation;
    bool bWrite = false;
    bool bHasPlanId = false;
    bool bIsList = false;
    bool bAllowRevision = false;
    bool bRevisionRequired = false;
    if (strName == "POST /v1/active-learning/feedback") {
        strOperation = "feedback-register";
        bWrite = true;
    } else if (strName == "GET /v1/active-learning/feedback") {
        strOperation = "feedback-list";
        bIsList = true;
    } else if (strName == "POST /v1/active-learning/inventories") {
        strOperation = "inventory-freeze";
        bWrite = true;
    } else if (strName == "GET /v1/active-learning/inventories") {
        strOperation = "inventory-list";
        bIsList = true;
    } else if (strName == "POST /v1/active-learning/plans") {
        strOperation = "plan-create";
        bWrite = true;
    } else if (strName == "GET /v1/active-learning/plans") {
        strOperation = "plan-list";
        bIsList = true;
    } else if (strName == "GET /v1/active-learning/plans/{plan_id}/export") {
        strOperation = "plan-export";
        bHasPlanId = true;
        bAllowRevision = true;
        bRevisionRequired = true;
    } else if (strName == "GET /v1/active-learning/plans/{plan_id}") {
        strOperation = "plan-get";
        bHasPlanId = true;
        bAllowRevision = true;
    } else if (strName == "POST /v1/active-learning/plans/{plan_id}/revisions") {
        strOperation = "plan-revise";
        bWrite = true;
        bHasPlanId = true;
    } else if (strName == "POST /v1/active-learning/plans/{plan_id}/confirm") {
        strOperation = "plan-confirm";
        bWrite = true;
        bHasPlanId = true;
    } else if (strName == "POST /v1/active-learning/plans/{plan_id}/cancel") {
        strOperation = "plan-cancel";
        bWrite = true;
        bHasPlanId = true;
    } else if (strName == "POST /v1/active-learning/plans/{plan_id}/records") {
        strOperation = "plan-record";
        bWrite = true;
        bHasPlanId = true;
    } else {
        return false;
    }

    // 项目一律取认证上下文；读操作也要当前项目，避免跨项目寻址。
    if (ctxRequest.m_strProjectId.empty()) {
        throw err::projectRequired("会话尚未选择项目");
    }

    if (bWrite) {
        // 只接受用户会话（Cookie 或程序会话）；旧项目令牌不能执行工作流写入。
        if (!ctxRequest.m_bWebSession) {
            throw err::unauthorized("需要用户会话");
        }
        if (!ctxRequest.m_bCanWrite) {
            throw err::forbidden("当前项目没有写权限");
        }
        if (!ctxRequest.m_infoSession.m_bAdmin &&
            !hasProjectPermission(ctxRequest.m_infoSession.m_jsPermissions, "data.manage")) {
            throw err::forbidden("当前项目没有执行此操作的权限");
        }
    } else if (!ctxRequest.m_infoSession.m_bAdmin &&
               !hasProjectPermission(ctxRequest.m_infoSession.m_jsPermissions, "data.read")) {
        throw err::forbidden("当前项目没有执行此操作的权限");
    }

    std::string strPlanId;
    if (bHasPlanId) {
        strPlanId = pathParam(ctxRequest, "plan_id");
        if (strPlanId.empty() || strPlanId.size() > kActiveLearningMaxIdBytes) {
            throw err::invalidRequest("plan_id 必须是 1–128 字节");
        }
        validateText(strPlanId, kActiveLearningMaxIdBytes, "plan_id");
    }

    Json jsInput = Json::object();
    std::string strKey;
    if (bWrite) {
        // 写操作的查询串只制造歧义：动作、项目、操作者、版本都必须来自路径/会话/正文。
        (void)parseWorkflowQuery(ctxRequest, false, false, false);
        if (!ctxRequest.bodyPresent()) {
            throw err::invalidRequest("请求体不能为空");
        }
        if (bufferedBodyBytes(ctxRequest) > kActiveLearningMaxRequestBodyBytes) {
            throw err::invalidRequest("请求体超过上限");
        }
        const std::string strWhat = "主动学习请求体";
        const Json jsBody = ctxRequest.parseBodyJson(strWhat);
        if (strOperation == "plan-record" && jsBody.is_object()) {
            const auto iterKind = jsBody.find("kind");
            if (iterKind != jsBody.end() && *iterKind == "recollection_recheck") {
                strOperation = "recollection-recheck";
            }
        }
        jsInput = validateActiveLearningWrite(strOperation, jsBody, strWhat);
        if (bHasPlanId) {
            jsInput["plan_id"] = strPlanId;
        }
        strKey = ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
    } else {
        if (ctxRequest.bodyPresent() || ctxRequest.m_request.m_bHasBody) {
            throw err::invalidRequest("该接口不接受请求体");
        }
        const WorkflowQuery query = parseWorkflowQuery(
            ctxRequest, bIsList, bAllowRevision, bRevisionRequired);
        if (bIsList) {
            jsInput["limit"] = query.m_nLimit;
            if (query.m_optCursor.has_value()) {
                jsInput["cursor"] = *query.m_optCursor;
            }
        } else {
            if (bHasPlanId) {
                jsInput["plan_id"] = strPlanId;
            }
            if (query.m_optRevision.has_value()) {
                jsInput["revision"] = *query.m_optRevision;
            }
        }
    }

    // plan-export 的导出 JSON 与可选的 Content-Disposition/Content-Type 均由引擎放在
    // EngineResult 中，respond() 原样透传响应头，网关不自行拼文件名。
    respond(ctxRequest, m_upEngine->activeLearningRequest(
                            ctxRequest.m_strProjectId, ctxRequest.m_infoSession.m_strUserId,
                            ctxRequest.m_infoSession.m_strDigest, strOperation, jsInput,
                            strKey));
    return true;
}

bool EngineGateway::handleCollectionTasks(RequestContext &ctxRequest) {
    const std::string &strRoute = ctxRequest.m_strRouteName;
    if (!strRoute.starts_with("GET /v1/collection-tasks") &&
        !strRoute.starts_with("POST /v1/collection-tasks")) return false;
    static const std::pair<const char *, const char *> s_vOperations[] = {
        {"GET /v1/collection-tasks/capability", "capability"},
        {"GET /v1/collection-tasks", "list"},
        {"GET /v1/collection-tasks/{id}", "get"},
        {"GET /v1/collection-tasks/{id}/handovers", "handover-list"},
        {"GET /v1/collection-tasks/{id}/returns", "return-list"},
        {"GET /v1/collection-tasks/{id}/handovers/{transfer_id}", "handover-get"},
        {"GET /v1/collection-tasks/{id}/returns/{transfer_id}", "return-get"},
        {"GET /v1/collection-tasks/{id}/revisions", "revision-list"},
        {"GET /v1/collection-tasks/{id}/closures/{closure_id}/export", "closure-export"},
        {"GET /v1/collection-tasks/{id}/observation/export", "observation-export"},
        {"GET /v1/collection-tasks/{id}/orders/{order_id}/revisions", "order-revision-list"},
        {"GET /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback/template",
         "plan-feedback-template"},
        {"GET /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback",
         "plan-feedback-get"},
        {"GET /v1/collection-tasks/{id}/assignment-differences",
         "assignment-differences"},
        {"POST /v1/collection-tasks", "create"},
        {"POST /v1/collection-tasks/{id}/confirm", "confirm"},
        {"POST /v1/collection-tasks/{id}/orders", "assign"},
        {"POST /v1/collection-tasks/{id}/episodes", "register"},
        {"POST /v1/collection-tasks/{id}/refresh", "refresh"},
        {"POST /v1/collection-tasks/{id}/dispositions", "dispose"},
        {"POST /v1/collection-tasks/{id}/close", "close"},
        {"POST /v1/collection-tasks/{id}/reopen", "reopen"},
        {"POST /v1/collection-tasks/{id}/pending-acceptance", "pending-acceptance"},
        {"POST /v1/collection-tasks/{id}/resume", "resume"},
        {"POST /v1/collection-tasks/{id}/cancel", "cancel"},
        {"POST /v1/collection-tasks/{id}/handovers", "issue"},
        {"POST /v1/collection-tasks/{id}/returns", "return-import"},
        {"POST /v1/collection-tasks/{id}/revisions", "revise"},
        {"POST /v1/collection-tasks/{id}/revisions/{revision}/activate", "activate"},
        {"POST /v1/collection-tasks/{id}/revisions/{revision}/discard", "discard-revision"},
        {"POST /v1/collection-tasks/{id}/orders/{order_id}/revisions", "order-revise"},
        {"POST /v1/collection-tasks/{id}/orders/{order_id}/cancel-request", "cancel-request"},
        {"POST /v1/collection-tasks/{id}/orders/{order_id}/cancel-confirm", "cancel-confirm"},
        {"POST /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback",
         "plan-feedback"},
        {"POST /v1/collection-tasks/{id}/assignment-differences",
         "record-attribution-difference"},
        {"POST /v1/collection-tasks/{id}/attribution-corrections",
         "record-attribution-correction"},
    };
    std::string strOperation;
    for (const auto &[szRoute, szOperation] : s_vOperations) {
        if (strRoute == szRoute) {
            strOperation = szOperation;
            break;
        }
    }
    if (strOperation.empty()) return false;

    const bool bWrite = strRoute.starts_with("POST ");
    if (ctxRequest.m_strProjectId.empty()) {
        throw err::projectRequired("会话尚未选择项目");
    }
    if (!ctxRequest.m_bWebSession) throw err::unauthorized("需要用户会话");
    // 浏览器在共享 Cookie 的其他标签页切换项目后，旧页面不可读写新项目。
    // 仅将此头作为预期值，不允许其覆盖会话项目。
    const std::string strExpectedProject = ctxRequest.m_request.headerOr("x-project-id", std::string());
    if (!strExpectedProject.empty() && strExpectedProject != ctxRequest.m_strProjectId) {
        throw err::notFound("对象不存在");
    }
    if ((bWrite && !ctxRequest.m_bCanWrite) ||
        (!ctxRequest.m_infoSession.m_bAdmin &&
         !hasProjectPermission(ctxRequest.m_infoSession.m_jsPermissions,
                               bWrite ? "data.manage" : "data.read"))) {
        throw err::forbidden("当前项目没有执行此操作的权限");
    }

    const bool bList = strOperation == "list";
    const bool bTransfers = strOperation == "handover-list" || strOperation == "return-list";
    const bool bPlanFeedbackRead =
        strOperation == "plan-feedback-template" || strOperation == "plan-feedback-get";
    const bool bAttributionRead = strOperation == "assignment-differences";
    const bool bObservationExport = strOperation == "observation-export";
    // 详情可选择指定 revision；其它读写端点不接受 revision 查询参数。计划反馈与
    // 归属列表各有独立查询契约，由专用解析器处理。
    const bool bAllowRevision = strOperation == "get";
    const WorkflowQuery query = (bPlanFeedbackRead || bAttributionRead ||
                                 bObservationExport)
        ? WorkflowQuery{}
        : parseWorkflowQuery(ctxRequest, bList || bTransfers, bAllowRevision, false);
    Json jsInput = Json::object();
    std::string strKey;
    if (bWrite) {
        if (!ctxRequest.bodyPresent() || bufferedBodyBytes(ctxRequest) > 16384U) {
            throw err::invalidRequest("采集任务请求体不能为空或超过 16 KiB");
        }
        jsInput = validateCollectionTaskWrite(strOperation, ctxRequest.parseBodyJson("采集任务请求体"));
        strKey = ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
    } else if (ctxRequest.bodyPresent() || ctxRequest.m_request.m_bHasBody) {
        throw err::invalidRequest("该接口不接受请求体");
    }
    if (bList) {
        jsInput["limit"] = query.m_nLimit;
        if (query.m_optCursor.has_value()) jsInput["cursor"] = *query.m_optCursor;
    } else if (strOperation != "capability" && strOperation != "create") {
        const std::string strTaskId = pathParam(ctxRequest, "id");
        validateId(strTaskId);
        jsInput["collection_task_id"] = strTaskId;
        if (bTransfers) {
            jsInput["limit"] = query.m_nLimit;
            if (query.m_optCursor.has_value()) jsInput["cursor"] = *query.m_optCursor;
        }
        if (bObservationExport) {
            const auto mapParams = ctxRequest.queryParams();
            if (mapParams.size() != 1 ||
                mapParams.find("expected_state_version") == mapParams.end()) {
                throw err::invalidRequest(
                    "observation export 只接受 expected_state_version 查询参数");
            }
            const uint64_t u64Version = parsePositiveUint64(
                mapParams.find("expected_state_version")->second,
                "expected_state_version");
            jsInput["expected_state_version"] = u64Version;
        } else if (strOperation == "handover-get" || strOperation == "return-get") {
            const std::string strTransfer = pathParam(ctxRequest, "transfer_id");
            validateCollectionTransferId(strTransfer);
            jsInput["transfer_id"] = strTransfer;
        } else if (strOperation == "activate" || strOperation == "discard-revision") {
            const int nRevision = pathInt(ctxRequest, "revision");
            if (nRevision <= 0) {
                throw err::invalidRequest("revision 必须是正整数");
            }
            jsInput["revision"] = static_cast<uint64_t>(nRevision);
        } else if (strOperation == "closure-export" ||
                   strOperation == "plan-feedback-template" ||
                   strOperation == "plan-feedback-get" ||
                   strOperation == "plan-feedback") {
            const std::string strClosureId = pathParam(ctxRequest, "closure_id");
            validateId(strClosureId);
            jsInput["closure_id"] = strClosureId;
        } else if (strOperation == "order-revision-list" ||
                   strOperation == "order-revise" ||
                   strOperation == "cancel-request" ||
                   strOperation == "cancel-confirm") {
            const std::string strOrderId = pathParam(ctxRequest, "order_id");
            validateId(strOrderId);
            jsInput["execution_order_id"] = strOrderId;
        } else if (strOperation == "get" && query.m_optRevision.has_value()) {
            jsInput["revision"] = *query.m_optRevision;
        }
        if (bPlanFeedbackRead) {
            jsInput["batch_id"] = parseCollectionBatchQuery(ctxRequest);
        }
        if (bAttributionRead) {
            const CollectionAttributionQuery attribution =
                parseCollectionAttributionQuery(ctxRequest);
            jsInput["limit"] = attribution.m_nLimit;
            if (attribution.m_optCursor.has_value()) {
                jsInput["cursor"] = *attribution.m_optCursor;
            }
            if (attribution.m_optWatermark.has_value()) {
                jsInput["expected_watermark"] = *attribution.m_optWatermark;
            }
        }
    }
    respond(ctxRequest, m_upEngine->collectionTaskRequest(
                            ctxRequest.m_strProjectId, ctxRequest.m_infoSession.m_strUserId,
                            ctxRequest.m_infoSession.m_strDigest, strOperation, strKey, jsInput));
    return true;
}

bool EngineGateway::handleUploads(RequestContext &ctxRequest) {
    const std::string &strName = ctxRequest.m_strRouteName;
    const std::string &strProject = ctxRequest.m_strProjectId;

    if (strName == "GET /v1/uploads/options") {
        respond(ctxRequest, {200, {{"part_size", m_config.m_u64PartSize}}});
        return true;
    }

    if (strName == "POST /v1/uploads") {
        const Json jsBody = ctxRequest.parseBodyJson("创建上传请求体");
        const std::string strKey = ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
        // filename 是可选展示元数据（api.md）：缺失/空串都合法，旧客户端不受影响。
        const auto optFilename = optionalString(jsBody, "filename", 255, "创建上传请求体");
        // 上传者身份只用于列表回显（谁传的），权限仍由每次请求的项目授权裁决。
        const std::string strUploadedById = ctxRequest.m_bWebSession
                                                ? ctxRequest.m_infoSession.m_strUserId
                                                : ctxRequest.m_strTokenFingerprint;
        std::string strUploadedByName = "项目令牌";
        if (ctxRequest.m_bWebSession) {
            strUploadedByName = ctxRequest.m_infoSession.m_strUsername;
            if (strUploadedByName.empty()) {
                strUploadedByName = ctxRequest.m_infoSession.m_strDisplayName;
            }
        }
        respond(ctxRequest, m_upEngine->createUpload(
                                strProject, requireUint64(jsBody, "size", "创建上传请求体"),
                                requireString(jsBody, "sha256", 64, "创建上传请求体"),
                                optFilename.value_or(""), strUploadedById, strUploadedByName,
                                strKey));
        return true;
    }
    if (strName == "GET /v1/uploads") {
        // 项目内上传记录（只读）；limit 复用统一分页校验（1..200），state 为空表示不过滤。
        respond(ctxRequest, m_upEngine->listUploads(
                                strProject, queryInt(ctxRequest, "limit", 50),
                                ctxRequest.m_request.queryValue("cursor").value_or(""),
                                ctxRequest.m_request.queryValue("state").value_or("")));
        return true;
    }
    if (strName == "GET /v1/uploads/{id}") {
        respond(ctxRequest, m_upEngine->getUpload(strProject, pathParam(ctxRequest, "id")));
        return true;
    }
    if (strName == "PUT /v1/uploads/{id}/parts/{number}") {
        if (ctxRequest.m_pBodyReader != nullptr) {
            const uint64_t u64Length = ctxRequest.m_pBodyReader->remaining();
            respond(ctxRequest, m_upEngine->putPartStream(
                                    strProject, pathParam(ctxRequest, "id"),
                                    pathInt(ctxRequest, "number"), u64Length,
                                    [pReader = ctxRequest.m_pBodyReader](char *pBuffer,
                                                                           size_t nSize) {
                                        return pReader->read(pBuffer, nSize);
                                    },
                                    ctxRequest.m_request.headerOr("x-content-sha256", std::string())));
        } else {
            respond(ctxRequest, m_upEngine->putPart(
                                    strProject, pathParam(ctxRequest, "id"),
                                    pathInt(ctxRequest, "number"), ctxRequest.m_strBody.data(),
                                    ctxRequest.m_strBody.size(),
                                    ctxRequest.m_request.headerOr("x-content-sha256", std::string())));
        }
        return true;
    }
    if (strName == "POST /v1/uploads/{id}/complete") {
        respond(ctxRequest, m_upEngine->completeUpload(strProject, pathParam(ctxRequest, "id")));
        return true;
    }
    if (strName == "DELETE /v1/uploads/{id}") {
        respond(ctxRequest, m_upEngine->deleteUpload(strProject, pathParam(ctxRequest, "id")));
        return true;
    }
    return false;
}

bool EngineGateway::handleBlobs(RequestContext &ctxRequest) {
    const std::string &strName = ctxRequest.m_strRouteName;
    const std::string &strProject = ctxRequest.m_strProjectId;

    if (strName == "GET /v1/blobs/{id}" || strName == "HEAD /v1/blobs/{id}") {
        const bool bHead = ctxRequest.m_request.m_strMethod == "HEAD";
        const std::string strAiTaskId =
            ctxRequest.m_request.headerOr("x-ai-task-id", std::string());
        const std::string strAiLeaseToken =
            ctxRequest.m_request.headerOr("x-ai-lease-token", std::string());
        if (!strAiTaskId.empty() || !strAiLeaseToken.empty()) {
            // 任一 AI 头出现即只走任务+租约范围读取；绝不回落到普通项目读权限。
            if (strAiTaskId.empty() || strAiLeaseToken.empty()) {
                throw err::invalidRequest("X-AI-Task-ID 与 X-AI-Lease-Token 必须同时提供");
            }
            respond(ctxRequest, m_upEngine->aiReadTaskScopedBlob(
                                    strProject, strAiTaskId, strAiLeaseToken,
                                    pathParam(ctxRequest, "id"),
                                    ctxRequest.m_request.headerOr("range", std::string()),
                                    ctxRequest.m_request.headerOr("if-none-match", std::string()),
                                    ctxRequest.m_request.headerOr("if-range", std::string()),
                                    bHead, ctxRequest.m_infoSession.m_strUserId,
                                    ctxRequest.m_infoSession.m_strDigest));
            return true;
        }
        respond(ctxRequest, m_upEngine->readBlob(
                                strProject, pathParam(ctxRequest, "id"),
                                ctxRequest.m_request.headerOr("range", std::string()),
                                ctxRequest.m_request.headerOr("if-none-match", std::string()),
                                ctxRequest.m_request.headerOr("if-range", std::string()), bHead));
        return true;
    }
    return false;
}

bool EngineGateway::handlePackages(RequestContext &ctxRequest) {
    const std::string &strName = ctxRequest.m_strRouteName;
    const std::string &strProject = ctxRequest.m_strProjectId;

    if (strName == "POST /v1/feedback/episodes/reserve") {
        // 预留/接管请求体只做协议转发；每个字段的语义与有界校验在引擎内完成，避免网关
        // 与状态机对同一身份产生两套理解。Idempotency-Key 可省略：权威幂等是 episode
        // 索引本身，不依赖 IDEMPOTENCY_TTL_SECONDS。
        const Json jsBody = ctxRequest.parseBodyJson("反馈预留请求体");
        const std::string strKey = ctxRequest.m_request.headerOr("idempotency-key",
                                                                 std::string());
        if (!strKey.empty()) {
            validateIdempotencyKey(strKey);
        }
        respond(ctxRequest, m_upEngine->reserveFeedbackRaw(strProject, jsBody, strKey));
        return true;
    }
    if (strName == "POST /v1/packages") {
        const std::string strKey = ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
        respond(ctxRequest, m_upEngine->createPackage(strProject, strKey));
        return true;
    }
    if (strName == "POST /v1/packages/{id}/versions") {
        const Json jsBody = ctxRequest.parseBodyJson("创建版本请求体");
        const std::string strKey = ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
        std::optional<Json> optSource;
        if (jsBody.contains("source")) {
            optSource = jsBody["source"];
        }
        respond(ctxRequest, m_upEngine->createVersion(
                                strProject, pathParam(ctxRequest, "id"), strKey,
                                static_cast<int>(requireUint64AtMost(
                                    jsBody, "expected_parent_version", "创建版本请求体",
                                    2147483647ULL)),
                                optSource, jsBody.value("note", "")));
        return true;
    }
    if (strName == "PUT /v1/packages/{id}/versions/{version}/manifest") {
        respond(ctxRequest, m_upEngine->setManifest(
                                strProject, pathParam(ctxRequest, "id"),
                                pathInt(ctxRequest, "version"),
                                ctxRequest.parseBodyJson("设置清单请求体")));
        return true;
    }
    if (strName == "POST /v1/packages/{id}/versions/{version}/publish") {
        const Json jsBody = ctxRequest.parseBodyJson("发布请求体");
        const std::string strKey = ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
        respond(ctxRequest, m_upEngine->publishVersion(
                                strProject, pathParam(ctxRequest, "id"),
                                pathInt(ctxRequest, "version"), requireString(jsBody, "manifest_digest", 64, "发布请求体"),
                                strKey));
        return true;
    }
    if (strName == "GET /v1/summary") {
        respond(ctxRequest, m_upEngine->projectSummary(strProject));
        return true;
    }
    if (strName == "GET /v1/packages") {
        respond(ctxRequest, m_upEngine->listPackages(strProject, parseQuery(ctxRequest)));
        return true;
    }
    if (strName == "GET /v1/packages/{id}/versions") {
        respond(ctxRequest, m_upEngine->listVersions(
                                strProject, pathParam(ctxRequest, "id"),
                                queryInt(ctxRequest, "limit", 50),
                                ctxRequest.m_request.queryValue("cursor").value_or(""),
                                ctxRequest.m_bCanWrite));
        return true;
    }
    if (strName == "GET /v1/packages/{id}/versions/{version}") {
        respond(ctxRequest, m_upEngine->getVersion(strProject, pathParam(ctxRequest, "id"),
                                                      pathInt(ctxRequest, "version")));
        return true;
    }
    if (strName == "DELETE /v1/packages/{id}/versions/{version}") {
        respond(ctxRequest, m_upEngine->deleteVersion(strProject, pathParam(ctxRequest, "id"),
                                                        pathInt(ctxRequest, "version")));
        return true;
    }
    return false;
}

bool EngineGateway::handleConversions(RequestContext &ctxRequest) {
    const std::string &strName = ctxRequest.m_strRouteName;
    const std::string &strProject = ctxRequest.m_strProjectId;
    if (strName == "POST /v1/conversions") {
        const Json jsBody = ctxRequest.parseBodyJson("创建转换任务请求体");
        const std::string strKey = ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
        Json jsParams = Json::object();
        if (jsBody.contains("parameters")) {
            // parameters 必须是 JSON 对象，且序列化后不超过 256 KiB。
            if (!jsBody["parameters"].is_object()) {
                throw err::invalidRequest("parameters 必须是 JSON 对象");
            }
            if (dumpJson(jsBody["parameters"]).size() > 256 * 1024) {
                throw err::invalidRequest("parameters 序列化后超过 256 KiB");
            }
            jsParams = jsBody["parameters"];
        }
        respond(ctxRequest, m_upEngine->createConversion(
                                strProject, strKey, requireString(jsBody, "source_package_id", 32, "创建转换任务请求体"),
                                static_cast<int>(requireUint64AtMost(
                                    jsBody, "source_version", "创建转换任务请求体",
                                    2147483647ULL)),
                                requireString(jsBody, "converter", 128, "创建转换任务请求体"),
                                jsParams));
        return true;
    }
    if (strName == "GET /v1/conversions") {
        respond(ctxRequest, m_upEngine->listConversions(
                                strProject,
                                ctxRequest.m_request.queryValue("state").value_or(""),
                                ctxRequest.m_request.queryValue("package_id").value_or(""),
                                queryInt(ctxRequest, "limit", 50),
                                ctxRequest.m_request.queryValue("cursor").value_or("")));
        return true;
    }
    if (strName == "POST /v1/conversions/claim") {
        const Json jsBody = ctxRequest.bodyPresent() ? ctxRequest.parseBodyJson("领取任务请求体")
                                                       : Json::object();
        std::string strWorker = jsBody.value("worker_id", "");
        if (strWorker.empty()) {
            strWorker = randomId();
        }
        // 能力集合可缺省：缺省/null 表示旧 Worker，只可领取无能力要求的旧任务。
        // 结构与长度在网关校验，是否匹配由引擎在 Leader 过滤与 apply 复核两处裁决。
        Json jsCapabilities;
        if (const auto iterCapabilities = jsBody.find("capabilities");
            iterCapabilities != jsBody.end() && !iterCapabilities->is_null()) {
            jsCapabilities = parseClaimCapabilities(*iterCapabilities);
        }
        respond(ctxRequest,
                m_upEngine->claimConversion(strProject, strWorker, jsCapabilities));
        return true;
    }
    if (strName == "GET /v1/conversions/{id}") {
        respond(ctxRequest, m_upEngine->getConversion(strProject, pathParam(ctxRequest, "id")));
        return true;
    }
    if (strName == "POST /v1/conversions/{id}/cancel") {
        respond(ctxRequest, m_upEngine->cancelConversion(strProject, pathParam(ctxRequest, "id")));
        return true;
    }
    if (strName == "POST /v1/conversions/{id}/heartbeat") {
        const Json jsBody = ctxRequest.parseBodyJson("心跳请求体");
        // progress 取值 0..100：先按原类型校验，再缩窄为 int（否则 2^32+101 会变成 101）。
        const int nProgress = static_cast<int>(requireUint64AtMost(
            jsBody, "progress", "心跳请求体", 100ULL));
        respond(ctxRequest, m_upEngine->heartbeatConversion(
                                strProject, pathParam(ctxRequest, "id"),
                                requireString(jsBody, "worker_id", 128, "请求体"), nProgress));
        return true;
    }
    if (strName == "POST /v1/conversions/{id}/complete") {
        const Json jsBody = ctxRequest.parseBodyJson("完成任务请求体");
        respond(ctxRequest, m_upEngine->completeConversion(
                                strProject, pathParam(ctxRequest, "id"),
                                requireString(jsBody, "worker_id", 128, "请求体"),
                                requireString(jsBody, "result_package_id", 32, "完成任务请求体"),
                                static_cast<int>(requireUint64AtMost(
                                    jsBody, "result_version", "完成任务请求体",
                                    2147483647ULL)),
                                jsBody.value("converter_version", "")));
        return true;
    }
    if (strName == "POST /v1/conversions/{id}/fail") {
        const Json jsBody = ctxRequest.parseBodyJson("失败回报请求体");
        respond(ctxRequest, m_upEngine->failConversion(
                                strProject, pathParam(ctxRequest, "id"),
                                requireString(jsBody, "worker_id", 128, "请求体"), requireString(jsBody, "error", 1024, "失败回报请求体")));
        return true;
    }
    return false;
}

namespace {

// ---- 血缘请求体校验（docs/data-lineage-design.md §11、§9.3）----
//
// 网关只做协议级形状校验：精确字段集合、JSON 类型、分页/枚举/长度上限。
// 摘要与业务 ID 的格式、任务状态机、版本冲突和项目可见性由引擎裁决，这里不重复实现；
// 路径 ID（import/query/conflict/backfill/重建任务）原样交给引擎，不在此解析格式。
constexpr uint64_t kLineageMaxSafeInteger = 9007199254740991ULL;  // schema revision 上限
constexpr size_t kLineageReasonMaxBytes = 512;

// 必填对象：嵌套对象先确认形状，再交给 checkFields 校验字段集合。
void requireLineageObject(const Json &jsValue, const std::string &strWhat) {
    if (!jsValue.is_object()) {
        throw err::invalidRequest(strWhat + " 必须是 JSON 对象");
    }
}

// 必填无符号整数并校验闭区间；类型不符与越界统一 400。
uint64_t requireLineageUint(const Json &jsObject, const std::string &strKey, uint64_t u64Min,
                            uint64_t u64Max, const std::string &strWhat) {
    const uint64_t u64Value = requireUint64(jsObject, strKey, strWhat);
    if (u64Value < u64Min || u64Value > u64Max) {
        throw err::invalidRequest(strWhat + "." + strKey + " 超出允许的取值范围");
    }
    return u64Value;
}

// 必填字符串字段：只校验 JSON 类型；长度/枚举/摘要格式等由引擎裁决。
void requireLineageString(const Json &jsObject, const std::string &strKey,
                          const std::string &strWhat) {
    const auto iterField = jsObject.find(strKey);
    if (iterField == jsObject.end()) {
        throw err::invalidRequest(strWhat + " 缺少字段: " + strKey);
    }
    if (!iterField->is_string()) {
        throw err::invalidRequest(strWhat + " 的字段必须是字符串: " + strKey);
    }
}

// 可选字符串字段：缺失合法，存在但类型不符仍 400。
void optionalLineageString(const Json &jsObject, const std::string &strKey,
                           const std::string &strWhat) {
    const auto iterField = jsObject.find(strKey);
    if (iterField != jsObject.end() && !iterField->is_string()) {
        throw err::invalidRequest(strWhat + " 的字段必须是字符串: " + strKey);
    }
}

// 必填布尔字段。
void requireLineageBool(const Json &jsObject, const std::string &strKey,
                        const std::string &strWhat) {
    const auto iterField = jsObject.find(strKey);
    if (iterField == jsObject.end()) {
        throw err::invalidRequest(strWhat + " 缺少字段: " + strKey);
    }
    if (!iterField->is_boolean()) {
        throw err::invalidRequest(strWhat + " 的字段必须是布尔值: " + strKey);
    }
}

// 必填 reason：1..512 UTF-8 字节；空串不是合法人工理由。
void requireLineageReason(const Json &jsObject, const std::string &strWhat) {
    const std::string strReason =
        requireString(jsObject, "reason", kLineageReasonMaxBytes, strWhat);
    if (strReason.empty()) {
        throw err::invalidRequest(strWhat + ".reason 不能为空");
    }
}

// 严格实体引用（entity_ref）：kind 决定 oneOf 分支，未知 kind 直接 400；因此首版不接受的
// feedback/plan 等扩展引用不会被当成普通对象放行。
void validateLineageEntityRef(const Json &jsRoot, const std::string &strWhat) {
    requireLineageObject(jsRoot, strWhat);
    const std::string strKind = requireString(jsRoot, "kind", 32, strWhat);
    std::vector<std::string> vAllowed;
    std::vector<std::string> vRequired;
    // 带固定版本的引用（package/derived_episode/annotation/qc）与 named/checkpoint 分支的
    // 字段集合不同；annotation/qc 的 digest 必填，package/derived_episode 可选。
    bool bVersioned = false;
    bool bEpisodeIndexed = false;
    bool bDigestRequired = false;
    if (strKind == "package" || strKind == "derived_episode" || strKind == "annotation" ||
        strKind == "qc") {
        bVersioned = true;
        bEpisodeIndexed = strKind != "package";
        bDigestRequired = strKind == "annotation" || strKind == "qc";
        vAllowed = {"kind", "id", "version"};
        vRequired = {"kind", "id", "version"};
        if (bEpisodeIndexed) {
            vAllowed.push_back("episode_index");
            vRequired.push_back("episode_index");
        }
        vAllowed.push_back("digest");
        if (bDigestRequired) {
            vRequired.push_back("digest");
        }
    } else if (strKind == "checkpoint") {
        vAllowed = {"kind", "run_id", "attempt_id", "step", "digest"};
        vRequired = vAllowed;
    } else if (strKind == "episode" || strKind == "run" || strKind == "snapshot" ||
               strKind == "review" || strKind == "evaluation" || strKind == "candidate" ||
               strKind == "release" || strKind == "runtime" || strKind == "deployment" ||
               strKind == "service") {
        vAllowed = {"kind", "id", "digest"};
        vRequired = {"kind", "id"};
    } else {
        throw err::invalidRequest(strWhat + ".kind 非法: " + strKind);
    }
    checkFields(jsRoot, vAllowed, vRequired, strWhat);
    if (strKind == "checkpoint") {
        requireLineageString(jsRoot, "run_id", strWhat);
        requireLineageString(jsRoot, "attempt_id", strWhat);
        requireLineageUint(jsRoot, "step", 0, kLineageMaxSafeInteger, strWhat);
        requireLineageString(jsRoot, "digest", strWhat);
        return;
    }
    requireLineageString(jsRoot, "id", strWhat);
    if (bVersioned) {
        requireLineageUint(jsRoot, "version", 1, kLineageMaxSafeInteger, strWhat);
    }
    if (bEpisodeIndexed) {
        requireLineageUint(jsRoot, "episode_index", 0, kLineageMaxSafeInteger, strWhat);
    }
    if (bDigestRequired) {
        requireLineageString(jsRoot, "digest", strWhat);
    } else {
        optionalLineageString(jsRoot, "digest", strWhat);
    }
}

// import_create：固定来源包版本、根索引/交接清单路径与摘要、transfer 身份。
void validateLineageImportCreate(const Json &jsBody) {
    const std::vector<std::string> vFields = {
        "source_ref", "index_path", "index_sha256", "transfer_manifest_path",
        "transfer_manifest_sha256", "transfer_id"};
    checkFields(jsBody, vFields, vFields, "导入请求体");
    const Json &jsSourceRef = jsBody["source_ref"];
    requireLineageObject(jsSourceRef, "导入请求体.source_ref");
    checkFields(jsSourceRef, {"package_id", "version", "manifest_digest"},
                {"package_id", "version", "manifest_digest"}, "导入请求体.source_ref");
    requireLineageString(jsSourceRef, "package_id", "导入请求体.source_ref");
    // version 是包版本 revision：1 起步，上限沿用 schema 的 2^53-1。
    requireLineageUint(jsSourceRef, "version", 1, kLineageMaxSafeInteger,
                       "导入请求体.source_ref");
    requireLineageString(jsSourceRef, "manifest_digest", "导入请求体.source_ref");
    for (const char *szField : {"index_path", "index_sha256", "transfer_manifest_path",
                                "transfer_manifest_sha256", "transfer_id"}) {
        requireLineageString(jsBody, szField, "导入请求体");
    }
}

// task_action：导入 cancel/retry 与报告 purge 共用；revision 是 CAS 前置条件。
void validateLineageTaskAction(const Json &jsBody) {
    checkFields(jsBody, {"expected_revision", "reason"}, {"expected_revision", "reason"},
                "任务动作请求体");
    requireLineageUint(jsBody, "expected_revision", 1, kLineageMaxSafeInteger, "任务动作请求体");
    requireLineageReason(jsBody, "任务动作请求体");
}

// query_create：trace/impact 共用；方向由路由固定，请求体不带 direction。
void validateLineageQueryCreate(const Json &jsBody) {
    checkFields(jsBody,
                {"root", "purposes", "max_depth", "max_nodes", "max_edges", "limit",
                 "as_of_registration_seq"},
                {"root"}, "查询请求体");
    validateLineageEntityRef(jsBody["root"], "查询请求体.root");
    // purposes 只校验数组形状与 1..8 项；具体用途枚举是否合法由引擎裁决。
    const auto iterPurposes = jsBody.find("purposes");
    if (iterPurposes != jsBody.end()) {
        if (!iterPurposes->is_array()) {
            throw err::invalidRequest("查询请求体.purposes 必须是数组");
        }
        if (iterPurposes->empty() || iterPurposes->size() > 8) {
            throw err::invalidRequest("查询请求体.purposes 必须是 1..8 项");
        }
        for (const Json &jsPurpose : *iterPurposes) {
            if (!jsPurpose.is_string()) {
                throw err::invalidRequest("查询请求体.purposes 的元素必须是字符串");
            }
        }
    }
    // 遍历上限与首屏 limit 的区间取自 schema；缺省值（16/1000/20000/50）由引擎填入。
    if (jsBody.contains("max_depth")) {
        requireLineageUint(jsBody, "max_depth", 1, 32, "查询请求体");
    }
    if (jsBody.contains("max_nodes")) {
        requireLineageUint(jsBody, "max_nodes", 1, 5000, "查询请求体");
    }
    if (jsBody.contains("max_edges")) {
        requireLineageUint(jsBody, "max_edges", 1, 20000, "查询请求体");
    }
    if (jsBody.contains("limit")) {
        requireLineageUint(jsBody, "limit", 1, 200, "查询请求体");
    }
    if (jsBody.contains("as_of_registration_seq")) {
        requireLineageUint(jsBody, "as_of_registration_seq", 0, kLineageMaxSafeInteger,
                           "查询请求体");
    }
}

// conflict_resolution：人工决定只接受 schema 的两个枚举值，不开放自定义动作。
void validateLineageConflictResolution(const Json &jsBody) {
    const std::vector<std::string> vFields = {"expected_revision", "decision",
                                              "selected_record_sha256", "reason"};
    checkFields(jsBody, vFields, vFields, "矛盾处理请求体");
    requireLineageUint(jsBody, "expected_revision", 1, kLineageMaxSafeInteger, "矛盾处理请求体");
    const std::string strDecision = requireString(jsBody, "decision", 32, "矛盾处理请求体");
    if (strDecision != "SELECT_DECLARATION" && strDecision != "REJECT_ALL") {
        throw err::invalidRequest("矛盾处理请求体.decision 非法: " + strDecision);
    }
    // selected_record_sha256 必填但可为 null（REJECT_ALL）；是否必选声明由引擎裁决。
    const Json &jsSelected = jsBody["selected_record_sha256"];
    if (!jsSelected.is_null() && !jsSelected.is_string()) {
        throw err::invalidRequest("矛盾处理请求体.selected_record_sha256 必须是字符串或 null");
    }
    requireLineageReason(jsBody, "矛盾处理请求体");
}

// feature_write：管理端能力开关的 CAS revision 与目标状态。
void validateLineageFeatureWrite(const Json &jsBody) {
    // cv45：atomic_outbox 是可选布尔。缺省或 false 走旧 CAS 语义且不能清除已激活标记；
    // 显式 true 才进入固定激活命令。未知字段仍按旧规则拒绝。
    checkFields(jsBody, {"expected_revision", "enabled", "atomic_outbox"},
                {"expected_revision", "enabled"}, "功能开关请求体");
    requireLineageUint(jsBody, "expected_revision", 0, kLineageMaxSafeInteger, "功能开关请求体");
    requireLineageBool(jsBody, "enabled", "功能开关请求体");
    if (jsBody.contains("atomic_outbox")) {
        requireLineageBool(jsBody, "atomic_outbox", "功能开关请求体");
    }
}

// CV47 Phase A：固定 report Blob gate 激活请求体。只接受 expected CAS，不接受功能名/
// 目标状态/通用 forward 字段。缺省 expected 等价于 absent；exact 必须带原始 marker 值。
void validateLineageReportBlobGateEnable(const Json &jsBody) {
    checkFields(jsBody, {"expected"}, {}, "report Blob gate 激活请求体");
    if (!jsBody.contains("expected")) {
        return;
    }
    if (!jsBody["expected"].is_object()) {
        throw err::invalidRequest("report Blob gate 激活请求体.expected 必须是对象");
    }
    const Json &jsExpected = jsBody["expected"];
    checkFields(jsExpected, {"mode", "value"}, {"mode"}, "report Blob gate 激活请求体.expected");
    const std::string strMode =
        requireString(jsExpected, "mode", 16, "report Blob gate 激活请求体.expected");
    if (strMode != "absent" && strMode != "exact") {
        throw err::invalidRequest("report Blob gate expected.mode 只接受 absent 或 exact");
    }
    if (strMode == "exact") {
        if (!jsExpected.contains("value") || !jsExpected["value"].is_string() ||
            jsExpected["value"].get<std::string>().size() > 512) {
            throw err::invalidRequest("report Blob gate expected.mode=exact 需要 value");
        }
    } else if (jsExpected.contains("value")) {
        throw err::invalidRequest("report Blob gate expected.mode=absent 不接受 value");
    }
}
void validateLineageReportBlobRetireGateEnable(const Json &jsBody) {
    checkFields(jsBody, {"expected"}, {}, "report Blob retire gate 激活请求体");
    if (!jsBody.contains("expected")) {
        return;
    }
    if (!jsBody["expected"].is_object()) {
        throw err::invalidRequest("report Blob retire gate 激活请求体.expected 必须是对象");
    }
    const Json &jsExpected = jsBody["expected"];
    checkFields(jsExpected, {"mode", "value"}, {"mode"}, "report Blob retire gate 激活请求体.expected");
    const std::string strMode =
        requireString(jsExpected, "mode", 16, "report Blob retire gate 激活请求体.expected");
    if (strMode != "absent" && strMode != "exact") {
        throw err::invalidRequest("report Blob retire gate expected.mode 只接受 absent 或 exact");
    }
    if (strMode == "exact") {
        if (!jsExpected.contains("value") || !jsExpected["value"].is_string() ||
            jsExpected["value"].get<std::string>().size() > 512) {
            throw err::invalidRequest("report Blob retire gate expected.mode=exact 需要 value");
        }
    } else if (jsExpected.contains("value")) {
        throw err::invalidRequest("report Blob retire gate expected.mode=absent 不接受 value");
    }
}

// backfill_create：首版只有常量 scope，不接受客户端决定扫描范围。
void validateLineageBackfillCreate(const Json &jsBody) {
    checkFields(jsBody, {"scope"}, {"scope"}, "补登记请求体");
    const std::string strScope = requireString(jsBody, "scope", 64, "补登记请求体");
    if (strScope != "AVAILABLE_HISTORY") {
        throw err::invalidRequest("补登记请求体.scope 只支持 AVAILABLE_HISTORY");
    }
}

// rebuild_create：管理端显式指定目标项目；这是唯一允许出现在请求体里的 project_id。
void validateLineageRebuildCreate(const Json &jsBody) {
    checkFields(jsBody, {"project_id"}, {"project_id"}, "索引重建请求体");
    requireLineageString(jsBody, "project_id", "索引重建请求体");
}

// 血缘写请求统一要求 Idempotency-Key（§9.3）：1..128 个可打印 ASCII 字符。
std::string requireLineageIdempotencyKey(const RequestContext &ctxRequest) {
    const std::string strKey = ctxRequest.m_request.headerOr("idempotency-key", std::string());
    validateIdempotencyKey(strKey);
    return strKey;
}

}  // namespace

bool EngineGateway::handleAi(RequestContext &ctxRequest) {
    const std::string &strName = ctxRequest.m_strRouteName;
    // 纵深防御：这些路由因命令内自带授权而豁免通用注入，但管理员要求不能随之放宽。
    // 即使路由表/认证装配被误改，网关也在触达引擎前再核一次管理员会话。
    if (aiManagementCommandOwnsAuthorization(strName)) {
        requireAdminSession(ctxRequest);
    }
    // AI 能力与任务读取是业务只读：路由表虽声明 data.read，但认证层对 kSession GET
    // 不做项目权限判定。与主动学习一致，这里显式要求当前项目 + data.read；管理员按
    // 管理员身份放行。专用 Worker 的 next-qc 不在本闸门内，仍由其专用会话作用域约束。
    if (strName == "GET /v1/ai/capability" ||
        strName == "GET /v1/ai-tasks/{id}" ||
        strName == "GET /v1/ai-tasks/{id}/result") {
        if (ctxRequest.m_strProjectId.empty()) {
            throw err::projectRequired("会话尚未选择项目");
        }
        if (!ctxRequest.m_infoSession.m_bAdmin &&
            !hasProjectPermission(ctxRequest.m_infoSession.m_jsPermissions, "data.read")) {
            throw err::forbidden("当前项目没有执行此操作的权限");
        }
    }
    if (strName == "GET /v1/ai/capability") {
        // 只报告任务执行未启用；不读配置、不探针、不表示 readiness。
        respond(ctxRequest, m_upEngine->aiCapability(ctxRequest.m_strProjectId));
        return true;
    }
    if (strName == "GET /v1/ai-tasks/next-qc") {
        if (ctxRequest.m_infoSession.m_strKind != engine::ai::kAiWorkerDedicatedSessionKind) {
            throw err::forbidden("AI 质检队列仅供专用 Worker 读取");
        }
        const auto optAfter = ctxRequest.m_request.joinedHeader(engine::ai::kAiWorkerQueueAfterHeader);
        if (optAfter.has_value() && !engine::ai::isAiWorkerScopeId(*optAfter)) {
            throw err::invalidRequest("AI 质检队列游标非法");
        }
        // schema 3 是显式 opt-in：只有新 Worker 才可发现三路同步整集任务；旧发现跳过。
        bool bAllowSyncClaims = false;
        const auto optClaimSchema =
            ctxRequest.m_request.joinedHeader(engine::ai::kAiWorkerClaimSchemaHeader);
        if (optClaimSchema.has_value()) {
            if (*optClaimSchema == "3") {
                bAllowSyncClaims = true;
            } else if (*optClaimSchema != "2") {
                throw err::invalidRequest("X-AI-Claim-Schema 只接受 2 或 3");
            }
        }
        engine::EngineResult result = m_upEngine->aiNextQcTask(
            ctxRequest.m_strProjectId, ctxRequest.m_infoSession.m_strUserId,
            ctxRequest.m_infoSession.m_strDigest, optAfter.value_or(std::string()),
            bAllowSyncClaims);
        if (result.m_nStatus == 204) result.m_jsBody = nullptr;
        result.m_vHeaders.emplace_back("Cache-Control", "no-store");
        respond(ctxRequest, result);
        return true;
    }
    if (strName == "POST /v1/ai-tasks/{id}/claim") {
        if (!ctxRequest.bodyPresent() || bufferedBodyBytes(ctxRequest) > 16384U) {
            throw err::invalidRequest("AI 领取请求体不能为空或超过 16 KiB");
        }
        const Json jsBody = ctxRequest.parseBodyJson("AI 领取请求体");
        // v2 契约：{schema_version:2} → 服务端生成一次性 lease token 并返回冻结描述符。
        // 不带 schema_version 的历史请求继续走 cv27 六键响应（夹具/旧 wire）。
        if (jsBody.contains("schema_version")) {
            respond(ctxRequest, m_upEngine->aiClaimTaskV2(
                                    ctxRequest.m_strProjectId, pathParam(ctxRequest, "id"),
                                    jsBody, ctxRequest.m_infoSession.m_strUserId,
                                    ctxRequest.m_infoSession.m_strDigest));
            return true;
        }
        respond(ctxRequest, m_upEngine->aiClaimTask(
                                ctxRequest.m_strProjectId, pathParam(ctxRequest, "id"),
                                jsBody, ctxRequest.m_infoSession.m_strUserId,
                                ctxRequest.m_infoSession.m_strDigest));
        return true;
    }
    if (strName == "POST /v1/ai-tasks/{id}/windows/{window}/result") {
        if (!ctxRequest.bodyPresent() || bufferedBodyBytes(ctxRequest) > 16384U) {
            throw err::invalidRequest("AI 结果请求体不能为空或超过 16 KiB");
        }
        const Json jsBody = ctxRequest.parseBodyJson("AI 结果请求体");
        respond(ctxRequest, m_upEngine->aiRecordWindowResult(
                                ctxRequest.m_strProjectId, pathParam(ctxRequest, "id"),
                                pathParam(ctxRequest, "window"), jsBody,
                                ctxRequest.m_infoSession.m_strUserId,
                                ctxRequest.m_infoSession.m_strDigest));
        return true;
    }
    if (strName == "POST /v1/ai-tasks/{id}/windows/{window}/begin-call") {
        // 三路同步整集证据体可至 32 KiB；旧 v1 仍严格 16 KiB。仅当显式 schema 3
        // opt-in 时才放宽，路由与 apply 双侧独立校验。
        bool bAllowSyncBody = false;
        const auto optClaimSchema =
            ctxRequest.m_request.joinedHeader(engine::ai::kAiWorkerClaimSchemaHeader);
        if (optClaimSchema.has_value()) {
            if (*optClaimSchema == "3") {
                bAllowSyncBody = true;
            } else if (*optClaimSchema != "2") {
                throw err::invalidRequest("X-AI-Claim-Schema 只接受 2 或 3");
            }
        }
        const std::size_t nMaxBodyBytes = bAllowSyncBody ? 32768U : 16384U;
        if (!ctxRequest.bodyPresent() || bufferedBodyBytes(ctxRequest) > nMaxBodyBytes) {
            throw err::invalidRequest(bAllowSyncBody
                                          ? "AI begin-call 同步请求体不能为空或超过 32 KiB"
                                          : "AI begin-call 请求体不能为空或超过 16 KiB");
        }
        const Json jsBody = ctxRequest.parseBodyJson("AI begin-call 请求体");
        respond(ctxRequest, m_upEngine->aiBeginWindowCall(
                                ctxRequest.m_strProjectId, pathParam(ctxRequest, "id"),
                                pathParam(ctxRequest, "window"), jsBody,
                                ctxRequest.m_infoSession.m_strUserId,
                                ctxRequest.m_infoSession.m_strDigest));
        return true;
    }
    if (strName == "GET /v1/ai-tasks/{id}") {
        respond(ctxRequest,
                m_upEngine->aiGetTask(ctxRequest.m_strProjectId,
                                      pathParam(ctxRequest, "id")));
        return true;
    }
    if (strName == "GET /v1/ai-tasks/{id}/result") {
        respond(ctxRequest,
                m_upEngine->aiGetTaskResult(ctxRequest.m_strProjectId,
                                            pathParam(ctxRequest, "id")));
        return true;
    }
    if (strName == "POST /v1/ai-tasks") {
        if (!ctxRequest.bodyPresent() || bufferedBodyBytes(ctxRequest) > 16384U) {
            throw err::invalidRequest("AI 任务创建请求体不能为空或超过 16 KiB");
        }
        const Json jsBody = ctxRequest.parseBodyJson("AI 任务创建请求体");
        const std::string strKey =
            ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
        respond(ctxRequest, m_upEngine->aiCreateTaskAdmission(
                                ctxRequest.m_strProjectId, jsBody,
                                ctxRequest.m_infoSession.m_strUserId,
                                ctxRequest.m_infoSession.m_strDigest, strKey));
        return true;
    }
    if (strName == "GET /v1/admin/ai/openai-config") {
        respond(ctxRequest, m_upEngine->aiOpenAiConfigGet());
        return true;
    }
    if (strName == "PUT /v1/admin/ai/openai-config") {
        const Json jsBody = ctxRequest.parseBodyJson("OpenAI 配置请求体");
        const AdminRequestContext ctxAdmin = adminContext(ctxRequest, "ai/openai-config");
        respond(ctxRequest, m_upEngine->aiOpenAiConfigPut(
                                ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest,
                                jsBody, ctxAdmin.m_strIdempotencyKey));
        return true;
    }
    if (strName == "POST /v1/admin/ai/openai-models") {
        // 纵深防御：即使路由表/认证装配被误改，也不允许在未认证时发起外部请求。
        requireAdminSession(ctxRequest);

        // 密钥会随请求上行：服务端配了证书则整条监听都是 TLS；否则只允许原始对端
        // 为回环地址（本机反向代理访问 HTTPS Web 属此列）。绝不采信 X-Forwarded-*
        // 或代理提供的客户端 IP，避免直接把明文远端请求伪装成本机。
        const std::string &strPeerIp = ctxRequest.m_strPeerIp;
        const bool bLoopback =
            strPeerIp == "::1" || ipInCidr(strPeerIp, "127.0.0.0/8");
        if (m_config.m_strTlsCert.empty() && !bLoopback) {
            throw Error(422, "ai_model_catalog_requires_tls",
                        "该接口要求平台 HTTPS 或本机回环连接");
        }

        std::string strBody = readBoundedStreamedBody(ctxRequest, 4096U);
        Json jsBody;
        try {
            jsBody = parseJsonStrict(strBody, "AI 模型目录请求体");
        } catch (const Error &) {
            // 解析错误可能带重复键名等原文；本端点固定回安全文案，不重放任何内容。
            secureClear(strBody);
            throw err::invalidRequest("AI 模型目录请求体不是合法 JSON 对象");
        }
        secureClear(strBody);

        // 密钥字段的端点不能用 checkFields：它的未知字段错误会回显字段名，可能把
        // 攻击者塞进键名的秘密带回响应。这里只做固定诊断的精确形状校验。
        if (!jsBody.is_object() || jsBody.size() != 2 ||
            !jsBody.contains("base_url") || !jsBody.contains("api_key")) {
            jsBody.clear();
            throw err::invalidRequest("AI 模型目录请求体必须恰为 base_url/api_key");
        }

        // 先校验 URL，再复制密钥；后续任何异常都不会留下密钥副本。
        const std::string strBaseUrl =
            requireString(jsBody, "base_url", 256, "AI 模型目录请求体");
        std::string strCanonicalBaseUrl;
        if (!engine::ai::normalizeOpenAiBaseUrl(strBaseUrl, strCanonicalBaseUrl)) {
            jsBody.clear();
            throw err::invalidRequest("base_url 只接受官方或已批准的具名端点");
        }

        SecureString strApiKey;
        strApiKey.value() = requireString(jsBody, "api_key", ai_catalog::kMaxApiKeyBytes,
                                          "AI 模型目录请求体");
        jsBody.clear();

        const std::string &strApiKeyRef = strApiKey.value();
        bool bKeyShape = !strApiKeyRef.empty();
        for (unsigned char byValue : strApiKeyRef) {
            if (byValue < 0x21 || byValue > 0x7E) {
                bKeyShape = false;
                break;
            }
        }
        if (!bKeyShape) {
            throw err::invalidRequest("api_key 必须是 1..512 个可见 ASCII 字符");
        }

        const ai_catalog::Result resCatalog =
            ai_catalog::fetchModels(strCanonicalBaseUrl, strApiKeyRef);

        if (resCatalog.m_eStatus != ai_catalog::Status::kOk) {
            switch (resCatalog.m_eStatus) {
                case ai_catalog::Status::kUnsupported:
                    throw Error(501, "ai_model_catalog_unavailable",
                                "服务端未启用模型目录查询");
                case ai_catalog::Status::kInvalidInput:
                    throw err::invalidRequest("模型目录请求参数无效");
                case ai_catalog::Status::kBusy: {
                    Error errorBusy(429, "ai_model_catalog_busy",
                                    "模型目录查询并发超限，请稍后重试");
                    errorBusy.m_optHeader = std::make_pair("Retry-After", "1");
                    throw errorBusy;
                }
                case ai_catalog::Status::kCredentialRejected:
                    // 上游 401/403 不得透传为平台 401/403：Web 客户端会当成会话失效。
                    throw Error(422, "ai_model_catalog_credential_rejected",
                                "上游拒绝了该 API Key，请检查后重试");
                case ai_catalog::Status::kTimeout:
                    throw Error(504, "ai_model_catalog_timeout",
                                "上游模型目录请求超时");
                case ai_catalog::Status::kResponseTooLarge:
                case ai_catalog::Status::kInvalidResponse:
                case ai_catalog::Status::kUpstreamFailure:
                    throw Error(502, "ai_model_catalog_upstream_failed",
                                "上游模型目录请求失败");
                case ai_catalog::Status::kOk:
                    break;
            }
        }

        Json jsModels = Json::array();
        for (const ai_catalog::Model &model : resCatalog.m_vModels) {
            jsModels.push_back({{"id", model.m_strId}});
        }
        engine::EngineResult result{200, {{"models", std::move(jsModels)}}};
        // 目录响应含账户可见的模型清单，禁止任何中间缓存保存。
        result.m_vHeaders.emplace_back("Cache-Control", "no-store");
        respond(ctxRequest, result);
        return true;
    }
    if (strName == "GET /v1/admin/features/ai") {
        respond(ctxRequest, m_upEngine->aiGetFeatures());
        return true;
    }
    if (strName == "POST /v1/admin/features/ai") {
        const Json jsBody = ctxRequest.parseBodyJson("AI 能力开关请求体");
        const AdminRequestContext ctxAdmin = adminContext(ctxRequest, "ai/features");
        respond(ctxRequest, m_upEngine->aiSetFeatures(
                                ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest,
                                jsBody, ctxAdmin.m_strIdempotencyKey));
        return true;
    }
    if (strName == "GET /v1/admin/ai-workers") {
        const std::string strProjectFilter =
            ctxRequest.m_request.queryValue("project_id").value_or(std::string());
        const int nLimit = adminLimit(ctxRequest);
        respond(ctxRequest, m_upEngine->aiListWorkers(strProjectFilter, nLimit));
        return true;
    }
    if (strName == "POST /v1/admin/ai-workers") {
        const Json jsBody = ctxRequest.parseBodyJson("AI Worker 登记请求体");
        const AdminRequestContext ctxAdmin = adminContext(ctxRequest, "ai/workers");
        respond(ctxRequest, m_upEngine->aiRegisterWorker(
                                ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest,
                                jsBody, ctxAdmin.m_strIdempotencyKey));
        return true;
    }
    if (strName == "GET /v1/admin/ai-workers/{id}") {
        respond(ctxRequest, m_upEngine->aiGetWorker(pathParam(ctxRequest, "id")));
        return true;
    }
    if (strName == "PUT /v1/admin/ai-workers/{id}") {
        const Json jsBody = ctxRequest.parseBodyJson("AI Worker 更新请求体");
        const AdminRequestContext ctxAdmin = adminContext(ctxRequest, "ai/workers");
        respond(ctxRequest, m_upEngine->aiUpdateWorker(
                                ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest,
                                pathParam(ctxRequest, "id"), jsBody,
                                ctxAdmin.m_strIdempotencyKey));
        return true;
    }
    if (strName == "GET /v1/admin/projects/{id}/qc-worker-readiness") {
        respond(ctxRequest, m_upEngine->qcWorkerReadinessGet(
                                ctxRequest.m_infoSession.m_strUserId,
                                ctxRequest.m_infoSession.m_strDigest,
                                pathParam(ctxRequest, "id")));
        return true;
    }
    if (strName == "PUT /v1/admin/projects/{id}/qc-worker-readiness") {
        const Json jsBody = ctxRequest.parseBodyJson("QC Worker 就绪登记请求体");
        respond(ctxRequest, m_upEngine->qcWorkerReadinessPut(
                                ctxRequest.m_infoSession.m_strUserId,
                                ctxRequest.m_infoSession.m_strDigest,
                                pathParam(ctxRequest, "id"), jsBody,
                                ctxRequest.m_request.headerOr("idempotency-key",
                                                              std::string())));
        return true;
    }
    const bool bQcActivation = strName == "GET /v1/admin/projects/{id}/ai-qc-activation" ||
                               strName == "PUT /v1/admin/projects/{id}/ai-qc-activation" ||
                               strName == "POST /v1/admin/projects/{id}/ai-qc-activation/disable";
    if (strName == "GET /v1/admin/projects/{id}/ai-activation" ||
        strName == "GET /v1/admin/projects/{id}/ai-qc-activation") {
        respond(ctxRequest,
                m_upEngine->aiProjectActivationGet(pathParam(ctxRequest, "id"), bQcActivation));
        return true;
    }
    if (strName == "GET /v1/admin/projects/{id}/annotation-labels") {
        respond(ctxRequest, m_upEngine->annotationGetLabels(pathParam(ctxRequest, "id")));
        return true;
    }
    if (strName == "PUT /v1/admin/projects/{id}/ai-activation" ||
        strName == "PUT /v1/admin/projects/{id}/ai-qc-activation") {
        const Json jsBody = ctxRequest.parseBodyJson("AI 项目激活请求体");
        const AdminRequestContext ctxAdmin = adminContext(
            ctxRequest, bQcActivation ? "ai/qc-activation" : "ai/activation");
        respond(ctxRequest, m_upEngine->aiProjectActivationPut(
                                ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest,
                                pathParam(ctxRequest, "id"), jsBody,
                                ctxAdmin.m_strIdempotencyKey, bQcActivation));
        return true;
    }
    if (strName == "POST /v1/admin/projects/{id}/ai-activation/disable" ||
        strName == "POST /v1/admin/projects/{id}/ai-qc-activation/disable") {
        const Json jsBody = ctxRequest.parseBodyJson("AI 项目停用请求体");
        const uint64_t u64Expected =
            jsBody.value("expected_revision", std::uint64_t{0});
        const AdminRequestContext ctxAdmin = adminContext(
            ctxRequest, bQcActivation ? "ai/qc-activation" : "ai/activation");
        respond(ctxRequest, m_upEngine->aiProjectActivationDisable(
                                ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest,
                                pathParam(ctxRequest, "id"), u64Expected,
                                ctxAdmin.m_strIdempotencyKey, bQcActivation));
        return true;
    }
    if (strName == "POST /v1/admin/projects/{id}/annotation-preview-rebind") {
        const Json jsBody = ctxRequest.parseBodyJson("标注预览重绑请求体");
        // 封闭字段集：只接受旧绑定 CAS 条件与目标绑定，未知/缺失字段一律 400，
        // 避免把客户端自选路由、URL 或额外身份字段带进引擎。
        const std::string strWhat = "标注预览重绑请求体";
        checkFields(jsBody,
                    {"package_id", "preview_package_id", "expected_preview_version",
                     "expected_index_blob_id", "preview_version"},
                    {"package_id", "preview_package_id", "expected_preview_version",
                     "expected_index_blob_id", "preview_version"},
                    strWhat);
        const std::string strPackageId = requireString(jsBody, "package_id", 64, strWhat);
        const std::string strPreviewPackageId =
            requireString(jsBody, "preview_package_id", 64, strWhat);
        const std::string strExpectedIndexBlobId =
            requireString(jsBody, "expected_index_blob_id", 64, strWhat);
        const uint64_t u64ExpectedPreviewVersion =
            requireUint64(jsBody, "expected_preview_version", strWhat);
        const uint64_t u64PreviewVersion = requireUint64(jsBody, "preview_version", strWhat);
        if (strPackageId.empty() || strPreviewPackageId.empty() ||
            strExpectedIndexBlobId.empty()) {
            throw err::invalidRequest("标注预览重绑请求体的 ID 字段不能为空");
        }
        if (u64ExpectedPreviewVersion == 0 || u64PreviewVersion == 0) {
            throw err::invalidRequest("预览版本必须是正整数");
        }
        // 旧绑定（expected_preview_version + expected_index_blob_id）是 CAS 条件：
        // 重复提交在绑定已变化后得到 409，故本端点不要求 Idempotency-Key。
        respond(ctxRequest, m_upEngine->annotationRebindPreview(
                                pathParam(ctxRequest, "id"), jsBody));
        return true;
    }
    if (strName == "POST /v1/admin/ai-workers/{id}/credential") {
        const Json jsBody = ctxRequest.parseBodyJson("AI Worker 凭据签发请求体");
        const AdminRequestContext ctxAdmin =
            adminContext(ctxRequest, "ai/workers/" + pathParam(ctxRequest, "id") +
                                         "/credential");
        respond(ctxRequest, m_upEngine->aiWorkerCredentialIssue(
                                ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest,
                                pathParam(ctxRequest, "id"), jsBody,
                                ctxAdmin.m_strIdempotencyKey));
        return true;
    }
    if (strName == "POST /v1/admin/ai-workers/{id}/credential/revoke") {
        const Json jsBody = ctxRequest.parseBodyJson("AI Worker 凭据撤销请求体");
        const AdminRequestContext ctxAdmin =
            adminContext(ctxRequest, "ai/workers/" + pathParam(ctxRequest, "id") +
                                         "/credential");
        respond(ctxRequest, m_upEngine->aiWorkerCredentialRevoke(
                                ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest,
                                pathParam(ctxRequest, "id"), jsBody,
                                ctxAdmin.m_strIdempotencyKey));
        return true;
    }
    return false;
}

bool EngineGateway::handleLineage(RequestContext &ctxRequest) {
    const std::string &strRoute = ctxRequest.m_strRouteName;
    // 项目与操作者只取认证结果：导入/查询请求体不接受 project_id，避免用正文覆盖项目边界。
    const std::string &strProject = ctxRequest.m_strProjectId;
    const std::string &strUserId = ctxRequest.m_infoSession.m_strUserId;
    const std::string &strSession = ctxRequest.m_infoSession.m_strDigest;

    // 能力/解析器：只读；能力里的登记水位是当前认证项目的。
    if (strRoute == "GET /v1/lineage/capability") {
        respond(ctxRequest, m_upEngine->lineageCapability(strProject));
        return true;
    }
    if (strRoute == "GET /v1/lineage/parsers") {
        // 解析器注册表全表有界、不分页，也不依赖项目。
        respond(ctxRequest, m_upEngine->lineageListParsers());
        return true;
    }

    // 采集任务只读追溯：路由属于 lineage 命名空间，但数据与一致性语义由采集任务
    // 引擎承接（StorageEngine::collectionTaskRequest），不写通用 lineage 注册表。
    if (strRoute == "GET /v1/lineage/collection-trace") {
        if (ctxRequest.bodyPresent() || ctxRequest.m_request.m_bHasBody) {
            throw err::invalidRequest("该接口不接受请求体");
        }
        const CollectionTraceQuery query = parseCollectionTraceQuery(ctxRequest);
        Json jsInput = {{"plan_id", query.m_strPlanId},
                        {"revision", query.m_u64Revision},
                        {"limit", query.m_nLimit}};
        if (query.m_optCursor.has_value()) {
            jsInput["cursor"] = *query.m_optCursor;
        }
        respond(ctxRequest, m_upEngine->collectionTaskRequest(
                                strProject, strUserId, strSession, "collection-trace",
                                std::string(), jsInput));
        return true;
    }

    // 导入任务：创建是 data.manage 且返回 202；列表/详情/逐项列表只读。
    if (strRoute == "POST /v1/lineage/imports") {
        const Json jsBody = ctxRequest.parseBodyJson("导入请求体");
        validateLineageImportCreate(jsBody);
        const std::string strKey = requireLineageIdempotencyKey(ctxRequest);
        respond(ctxRequest, m_upEngine->lineageCreateImport(strProject, strUserId, strSession,
                                                            jsBody, strKey));
        return true;
    }
    if (strRoute == "GET /v1/lineage/imports") {
        respond(ctxRequest, m_upEngine->lineageListImports(
                                strProject, ctxRequest.m_request.queryValue("state").value_or(""),
                                queryInt(ctxRequest, "limit", 50),
                                ctxRequest.m_request.queryValue("cursor").value_or("")));
        return true;
    }
    if (strRoute == "GET /v1/lineage/imports/{id}") {
        respond(ctxRequest,
                m_upEngine->lineageGetImport(strProject, pathParam(ctxRequest, "id")));
        return true;
    }
    if (strRoute == "GET /v1/lineage/imports/{id}/items") {
        respond(ctxRequest, m_upEngine->lineageListImportItems(
                                strProject, pathParam(ctxRequest, "id"),
                                ctxRequest.m_request.queryValue("status").value_or(""),
                                queryInt(ctxRequest, "limit", 50),
                                ctxRequest.m_request.queryValue("cursor").value_or("")));
        return true;
    }
    // cancel/retry 是两个固定路由：动作由路径决定，不接受客户端自选 action/op。
    if (strRoute == "POST /v1/lineage/imports/{id}/cancel" ||
        strRoute == "POST /v1/lineage/imports/{id}/retry") {
        const Json jsBody = ctxRequest.parseBodyJson("导入任务动作请求体");
        validateLineageTaskAction(jsBody);
        const std::string strKey = requireLineageIdempotencyKey(ctxRequest);
        const std::string strAction = strRoute.ends_with("/cancel") ? "cancel" : "retry";
        respond(ctxRequest, m_upEngine->lineageImportAction(
                                strProject, pathParam(ctxRequest, "id"), strAction, jsBody,
                                strUserId, strSession, strKey));
        return true;
    }

    // trace/impact：方向由路由固定，请求体只描述查询；POST 只要求读权限，但 §9.3 仍要求
    // Idempotency-Key。引擎查询接口没有独立的键参数，这里完成协议校验，报告身份由
    // query_id 固定。
    if (strRoute == "POST /v1/lineage/trace" || strRoute == "POST /v1/lineage/impact") {
        const Json jsBody = ctxRequest.parseBodyJson("查询请求体");
        validateLineageQueryCreate(jsBody);
        const std::string strKey = requireLineageIdempotencyKey(ctxRequest);
        const std::string strDirection = strRoute.ends_with("/trace") ? "TRACE" : "IMPACT";
        respond(ctxRequest, m_upEngine->lineageQuery(strProject, strDirection, jsBody, strUserId,
                                                     strSession, strKey));
        return true;
    }

    // 持久报告：续页只读；导出原样写出报告字节；purge 是 data.manage 且只留墓碑。
    if (strRoute == "GET /v1/lineage/queries/{id}") {
        respond(ctxRequest, m_upEngine->lineageGetQuery(
                                strProject, pathParam(ctxRequest, "id"),
                                queryInt(ctxRequest, "limit", 50),
                                ctxRequest.m_request.queryValue("cursor").value_or("")));
        return true;
    }
    if (strRoute == "GET /v1/lineage/queries/{id}/export") {
        // format 缺省按 json；只接受契约枚举，其它取值 400。
        const std::string strFormat = ctxRequest.m_request.queryValue("format").value_or("json");
        if (strFormat != "json" && strFormat != "csv") {
            throw err::invalidRequest("format 只支持 json 或 csv");
        }
        // 导出正文是固定报告字节（JSON/CSV，无 BOM），引擎放在 EngineResult.m_optBody；
        // respond() 直接写出字节，并透传 m_vHeaders 里的 Content-Type/Content-Disposition/
        // Cache-Control/X-Content-Type-Options，不做 JSON 编码。
        respond(ctxRequest, m_upEngine->lineageExportQuery(strProject, pathParam(ctxRequest, "id"),
                                                           strFormat));
        return true;
    }
    if (strRoute == "POST /v1/lineage/queries/{id}/purge") {
        const Json jsBody = ctxRequest.parseBodyJson("报告清理请求体");
        validateLineageTaskAction(jsBody);
        const std::string strKey = requireLineageIdempotencyKey(ctxRequest);
        respond(ctxRequest, m_upEngine->lineagePurgeQuery(
                                strProject, pathParam(ctxRequest, "id"), jsBody, strUserId,
                                strSession, strKey));
        return true;
    }

    if (strRoute == "GET /v1/lineage/evidence/{id}") {
        respond(ctxRequest,
                m_upEngine->lineageGetEvidence(strProject, pathParam(ctxRequest, "id")));
        return true;
    }
    if (strRoute == "GET /v1/lineage/conflicts") {
        respond(ctxRequest, m_upEngine->lineageListConflicts(
                                strProject, ctxRequest.m_request.queryValue("state").value_or(""),
                                queryInt(ctxRequest, "limit", 50),
                                ctxRequest.m_request.queryValue("cursor").value_or("")));
        return true;
    }
    if (strRoute == "GET /v1/lineage/conflicts/{id}") {
        respond(ctxRequest,
                m_upEngine->lineageGetConflict(strProject, pathParam(ctxRequest, "id")));
        return true;
    }
    if (strRoute == "POST /v1/lineage/conflicts/{id}/resolve") {
        const Json jsBody = ctxRequest.parseBodyJson("矛盾处理请求体");
        validateLineageConflictResolution(jsBody);
        const std::string strKey = requireLineageIdempotencyKey(ctxRequest);
        respond(ctxRequest, m_upEngine->lineageResolveConflict(
                                strProject, pathParam(ctxRequest, "id"), jsBody, strUserId,
                                strSession, strKey));
        return true;
    }

    if (strRoute == "POST /v1/lineage/backfills") {
        const Json jsBody = ctxRequest.parseBodyJson("补登记请求体");
        validateLineageBackfillCreate(jsBody);
        const std::string strKey = requireLineageIdempotencyKey(ctxRequest);
        respond(ctxRequest, m_upEngine->lineageCreateBackfill(strProject, jsBody, strUserId,
                                                              strSession, strKey));
        return true;
    }
    if (strRoute == "GET /v1/lineage/backfills/{id}") {
        respond(ctxRequest,
                m_upEngine->lineageGetBackfill(strProject, pathParam(ctxRequest, "id")));
        return true;
    }

    // 管理端：权限初判由路由的 kAdminSession 完成（非管理员 403、无会话 401），最终裁决在
    // apply。开关是全平台状态；重建在请求体显式指定目标项目，不依赖会话当前项目。
    if (strRoute == "POST /v1/admin/features/lineage") {
        const Json jsBody = ctxRequest.parseBodyJson("功能开关请求体");
        validateLineageFeatureWrite(jsBody);
        const std::string strKey = requireLineageIdempotencyKey(ctxRequest);
        respond(ctxRequest, m_upEngine->lineageSetFeature(strUserId, strSession, jsBody, strKey));
        return true;
    }
    // CV47 Phase A：固定 gate 激活，不走 /admin/features/lineage 的通用功能开关形状。
    if (strRoute == "POST /v1/admin/lineage/report-blob-gate/enable") {
        const Json jsBody = ctxRequest.parseBodyJson("report Blob gate 激活请求体");
        validateLineageReportBlobGateEnable(jsBody);
        const std::string strKey = requireLineageIdempotencyKey(ctxRequest);
        respond(ctxRequest, m_upEngine->lineageEnableReportBlobGate(strUserId, strSession,
                                                                    jsBody, strKey));
        return true;
    }
    if (strRoute == "POST /v1/admin/lineage/report-blob-retire-gate/enable") {
        const Json jsBody = ctxRequest.parseBodyJson("report Blob retire gate 激活请求体");
        validateLineageReportBlobRetireGateEnable(jsBody);
        const std::string strKey = requireLineageIdempotencyKey(ctxRequest);
        respond(ctxRequest,
                m_upEngine->lineageEnableReportBlobRetireGate(strUserId, strSession,
                                                              jsBody, strKey));
        return true;
    }
    if (strRoute == "POST /v1/admin/lineage/rebuilds") {
        const Json jsBody = ctxRequest.parseBodyJson("索引重建请求体");
        validateLineageRebuildCreate(jsBody);
        const std::string strKey = requireLineageIdempotencyKey(ctxRequest);
        const std::string strTargetProject = jsBody["project_id"].get<std::string>();
        respond(ctxRequest, m_upEngine->lineageCreateRebuild(strTargetProject, jsBody, strUserId,
                                                             strSession, strKey));
        return true;
    }
    if (strRoute == "GET /v1/admin/lineage/rebuilds/{id}") {
        // GET 只有任务 ID；管理路由没有项目路径段，按认证上下文项目定位重建记录
        // （创建时目标项目已由 rebuild_create.project_id 固定）。
        respond(ctxRequest,
                m_upEngine->lineageGetRebuild(strProject, pathParam(ctxRequest, "id")));
        return true;
    }
    return false;
}

bool EngineGateway::handleWorkflow(RequestContext &ctxRequest) {
    const std::string &strRoute = ctxRequest.m_strRouteName;
    std::string strOperation;
    Json jsInput = Json::object();
    if (strRoute == "GET /v1/quality/capability") strOperation = "capability";
    else if (strRoute == "GET /v1/quality/episodes") strOperation = "list";
    else if (strRoute == "GET /v1/training/episodes") strOperation = "training-list";
    else if (strRoute == "GET /v1/admin/users/{id}/projects") { strOperation = "user-projects"; jsInput["user_id"] = pathParam(ctxRequest, "id"); }
    else if (strRoute == "POST /v1/admin/features/quality-workflow") strOperation = "enable";
    else if (strRoute == "POST /v1/admin/quality/backfill") strOperation = "backfill";
    else if (strRoute == "POST /v1/admin/quality/config") strOperation = "config-update";
    else if (strRoute == "POST /v1/admin/quality/project-configs") strOperation = "project-config-create";
    else if (strRoute == "GET /v1/admin/quality/project-configs") strOperation = "project-config-list";
    else if (strRoute == "GET /v1/admin/quality/project-configs/{config_id}") {
        strOperation = "project-config-get";
        jsInput["config_id"] = pathParam(ctxRequest, "config_id");
    } else if (strRoute == "POST /v1/admin/quality/activation") strOperation = "activation-set";
    else if (strRoute == "GET /v1/admin/quality/activation") strOperation = "activation-get";
    else if (strRoute.rfind("GET /v1/quality/packages/", 0) == 0) {
        strOperation = strRoute.ends_with("/history") ? "history"
                       : strRoute.ends_with("/issues") ? "issues"
                                                       : "get";
    } else if (strRoute == "POST /v1/quality/packages/{id}/episodes/{episode}/actions/{action}") strOperation = pathParam(ctxRequest, "action");
    else if (strRoute == "GET /v1/training/snapshots") strOperation = "snapshot-list";
    else if (strRoute == "POST /v1/training/snapshots") strOperation = "snapshot-create";
    else if (strRoute == "GET /v1/training/snapshots/{id}/export") strOperation = "snapshot-export";
    else if (strRoute == "GET /v1/training/snapshots/{id}") strOperation = "snapshot-get";
    else if (strRoute == "POST /v1/training/snapshots/{id}/{action}") strOperation = "snapshot-" + pathParam(ctxRequest, "action");
    else return false;
    const bool bWrite = ctxRequest.m_request.m_strMethod != "GET";
    if (bWrite && ctxRequest.bodyPresent()) jsInput = ctxRequest.parseBodyJson("流转请求体");
    if (strRoute.find("/quality/packages/") != std::string::npos) {
        jsInput["package_id"] = pathParam(ctxRequest, "id");
        jsInput["episode_index"] = requireUint64Path(ctxRequest, "episode", "集序号");
    }
    if (strRoute.find("snapshots/{id}") != std::string::npos) jsInput["snapshot_id"] = pathParam(ctxRequest, "id");
    if (strOperation == "list" || strOperation == "training-list" ||
        strOperation == "snapshot-list" || strOperation == "project-config-list") {
        jsInput["limit"] = queryInt(ctxRequest, "limit", 50);
        for (const char *szKey : {"cursor", "state", "package_id", "task_id", "scene_id", "robot_id", "collection_batch_id"})
            if (const auto optValue = ctxRequest.m_request.queryValue(szKey); optValue.has_value()) jsInput[szKey] = *optValue;
        for (const char *szKey : {"mine", "unassigned", "eligible"})
            if (const auto optValue = ctxRequest.m_request.queryValue(szKey); optValue.has_value()) {
                if (*optValue != "true" && *optValue != "false") throw err::invalidRequest(std::string("非法筛选：") + szKey);
                jsInput[szKey] = *optValue == "true";
            }
    }
    if (strOperation == "issues") {
        // qc_ref 是报告身份：完整 JSON 对象或 64 位十六进制报告摘要。
        // - 请求行上限 4096 字节：完整对象接近上限，紧凑摘要只需 64 字符。
        // - 摘要已能唯一绑定报告；服务端仍会与流转当前 qc_ref 的 report_sha256 比对。
        if (const auto optQcRef = ctxRequest.m_request.queryValue("qc_ref"); optQcRef.has_value()) {
            const std::string &strQcRef = *optQcRef;
            const bool bHexDigest = strQcRef.size() == 64 &&
                std::all_of(strQcRef.begin(), strQcRef.end(), [](unsigned char ch) {
                    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
                });
            if (bHexDigest) {
                jsInput["qc_ref"] = Json{{"report_sha256", strQcRef}};
            } else {
                Json jsQcRef;
                try {
                    jsQcRef = parseJsonStrict(strQcRef, "qc_ref");
                } catch (const std::exception &) {
                    throw err::invalidRequest("qc_ref 必须是报告摘要或 JSON 对象");
                }
                if (!jsQcRef.is_object()) throw err::invalidRequest("qc_ref 必须是报告摘要或 JSON 对象");
                jsInput["qc_ref"] = jsQcRef;
            }
        }
        jsInput["limit"] = queryInt(ctxRequest, "limit", 50);
        if (const auto optCursor = ctxRequest.m_request.queryValue("cursor"); optCursor.has_value())
            jsInput["cursor"] = *optCursor;
        // 审核页过滤：只看未批量处置的问题（must_handle=1）或某条规则。
        for (const char *szKey : {"must_handle", "rule"})
            if (const auto optValue = ctxRequest.m_request.queryValue(szKey);
                optValue.has_value() && !optValue->empty())
                jsInput[szKey] = *optValue;
    }
    const std::string strKey = bWrite ? ctxRequest.m_request.headerOr("idempotency-key", std::string()) : "";
    if (bWrite) validateIdempotencyKey(strKey);
    respond(ctxRequest, m_upEngine->workflowRequest(ctxRequest.m_strProjectId,
        ctxRequest.m_infoSession.m_strUserId, ctxRequest.m_infoSession.m_strDigest, strOperation, jsInput, strKey));
    return true;
}

bool EngineGateway::handleAnnotations(RequestContext &ctxRequest) {
    const std::string &strName = ctxRequest.m_strRouteName;
    const std::string &strProject = ctxRequest.m_strProjectId;

    if (strName == "GET /v1/packages/{id}/versions/{version}/annotation") {
        respond(ctxRequest, m_upEngine->annotationCapability(
                                strProject, pathParam(ctxRequest, "id"),
                                pathInt(ctxRequest, "version"), ctxRequest.m_bCanWrite));
        return true;
    }
    if (strName == "GET /v1/packages/{id}/versions/{version}/annotation/preview") {
        respond(ctxRequest, m_upEngine->annotationPreviewSummary(
                                strProject, pathParam(ctxRequest, "id"),
                                pathInt(ctxRequest, "version")));
        return true;
    }
    if (strName ==
        "GET /v1/packages/{id}/versions/{version}/annotation/episodes/{episode}/preview") {
        respond(ctxRequest, m_upEngine->annotationPreviewEpisode(
                                strProject, pathParam(ctxRequest, "id"),
                                pathInt(ctxRequest, "version"),
                                requireUint64Path(ctxRequest, "episode", "episode 序号")));
        return true;
    }
    if (strName == "POST /v1/packages/{id}/versions/{version}/annotation/prepare") {
        const std::string strKey = ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
        respond(ctxRequest, m_upEngine->annotationPrepare(
                                strProject, pathParam(ctxRequest, "id"),
                                pathInt(ctxRequest, "version"), strKey));
        return true;
    }
    if (strName == "GET /v1/annotation-labels") {
        respond(ctxRequest, m_upEngine->annotationGetLabels(strProject));
        return true;
    }
    if (strName == "PUT /v1/annotation-labels") {
        const Json jsBody = ctxRequest.parseBodyJson("标签请求体");
        respond(ctxRequest, m_upEngine->annotationPutLabels(
                                strProject, requireUint64(jsBody, "expected_revision", "标签请求体"),
                                jsBody.contains("labels") ? jsBody["labels"] : Json::array()));
        return true;
    }
    if (strName == "GET /v1/packages/{id}/versions/{version}/annotation/episodes/{episode}") {
        engine::EngineResult resultEpisode = m_upEngine->annotationGetEpisode(
            strProject, pathParam(ctxRequest, "id"), pathInt(ctxRequest, "version"),
            requireUint64Path(ctxRequest, "episode", "episode 序号"));
        // 只读观察者看到的也是同一个租约期限，因此同样附服务端剩余。
        // 这样"同一租约的剩余随时间单调减少"能在 HTTP 上被观察到：claim 与 renew 每次都
        // 把期限推到新的时刻，单看它们无法观察到递减。
        if (resultEpisode.m_jsBody.contains("lease")) {
            attachLeaseRemaining(resultEpisode.m_jsBody["lease"]);
        }
        respond(ctxRequest, resultEpisode);
        return true;
    }
    if (strName == "POST /v1/packages/{id}/annotation/episodes/{episode}/claim") {
        // §8.1：成功响应带服务端剩余租期；失败/冲突响应没有 expires_at，辅助函数不写字段。
        engine::EngineResult resultClaim = m_upEngine->annotationClaim(
            strProject, pathParam(ctxRequest, "id"),
            requireUint64Path(ctxRequest, "episode", "episode 序号"),
            ctxRequest.m_infoSession.m_strUserId);
        attachLeaseRemaining(resultClaim.m_jsBody);
        respond(ctxRequest, resultClaim);
        return true;
    }
    if (strName == "POST /v1/packages/{id}/annotation/episodes/{episode}/claim/renew") {
        const Json jsBody = ctxRequest.parseBodyJson("续租请求体");
        // 续租返回 apply 生效后的期限，剩余按该期限计算，不用可能陈旧的预填值。
        engine::EngineResult resultRenew = m_upEngine->annotationRenew(
            strProject, pathParam(ctxRequest, "id"),
            requireUint64Path(ctxRequest, "episode", "episode 序号"),
            requireString(jsBody, "lease_token", 256, "续租请求体"));
        attachLeaseRemaining(resultRenew.m_jsBody);
        respond(ctxRequest, resultRenew);
        return true;
    }
    if (strName == "DELETE /v1/packages/{id}/annotation/episodes/{episode}/claim") {
        // DELETE 带正文：令牌放在请求体，不放 URL（§5）。
        const Json jsBody = ctxRequest.bodyPresent() ? ctxRequest.parseBodyJson("释放请求体")
                                                       : Json::object();
        respond(ctxRequest, m_upEngine->annotationRelease(
                                strProject, pathParam(ctxRequest, "id"),
                                requireUint64Path(ctxRequest, "episode", "episode 序号"),
                                jsBody.value("lease_token", "")));
        return true;
    }
    if (strName == "PUT /v1/packages/{id}/annotation/episodes/{episode}/draft") {
        const Json jsBody = ctxRequest.parseBodyJson("草稿请求体");
        if (jsBody.contains("ai_sources")) {
            throw err::invalidRequest("客户端不能提交 ai_sources");
        }
        respond(ctxRequest, m_upEngine->annotationSaveDraftAi(
                                strProject, pathParam(ctxRequest, "id"),
                                requireUint64Path(ctxRequest, "episode", "episode 序号"),
                                requireString(jsBody, "lease_token", 256, "草稿请求体"),
                                requireUint64(jsBody, "expected_revision", "草稿请求体"),
                                jsBody.contains("events") ? jsBody["events"] : Json::array(),
                                jsBody.contains("episode") ? jsBody["episode"] : Json::object(),
                                jsBody.contains("ai_edit_reasons") ? jsBody["ai_edit_reasons"]
                                                                   : Json::object(),
                                ctxRequest.m_infoSession.m_strUserId,
                                {{"session_digest", ctxRequest.m_infoSession.m_strDigest}}));
        return true;
    }
    if (strName == "POST /v1/packages/{id}/annotation/episodes/{episode}/ai-import") {
        const Json jsBody = ctxRequest.parseBodyJson("AI 导入请求体");
        const std::string strKey =
            ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
        const Json jsIds = jsBody.value("suggestion_ids", Json::array());
        if (!jsIds.is_array() || jsIds.empty() || jsIds.size() > 100) {
            throw err::invalidRequest("suggestion_ids 必须为 1..100 项");
        }
        std::vector<std::string> vSuggestionIds;
        vSuggestionIds.reserve(jsIds.size());
        for (const auto &jsId : jsIds) {
            if (!jsId.is_string() || jsId.get<std::string>().empty()) {
                throw err::invalidRequest("suggestion_ids 必须是非空字符串");
            }
            vSuggestionIds.push_back(jsId.get<std::string>());
        }
        respond(ctxRequest, m_upEngine->annotationAiImport(
                                strProject, pathParam(ctxRequest, "id"),
                                requireUint64Path(ctxRequest, "episode", "episode 序号"),
                                requireString(jsBody, "lease_token", 256, "AI 导入请求体"),
                                requireUint64(jsBody, "expected_draft_revision",
                                              "AI 导入请求体"),
                                requireString(jsBody, "task_id", 256, "AI 导入请求体"),
                                vSuggestionIds, strKey,
                                ctxRequest.m_infoSession.m_strUserId,
                                {{"session_digest", ctxRequest.m_infoSession.m_strDigest}}));
        return true;
    }
    if (strName == "POST /v1/packages/{id}/annotation/episodes/{episode}/submit") {
        const Json jsBody = ctxRequest.parseBodyJson("提交请求体");
        const std::string strKey = ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
        respond(ctxRequest, m_upEngine->annotationSubmit(
                                strProject, pathParam(ctxRequest, "id"),
                                requireUint64Path(ctxRequest, "episode", "episode 序号"),
                                requireString(jsBody, "lease_token", 256, "提交请求体"),
                                requireUint64(jsBody, "draft_revision", "提交请求体"),
                                requireUint64(jsBody, "base_episode_published_version",
                                              "提交请求体"),
                                strKey,
                                jsBody.contains("review") ? jsBody["review"] : Json::object(),
                                ctxRequest.m_infoSession.m_strUserId,
                                {{"session_digest", ctxRequest.m_infoSession.m_strDigest}}));
        return true;
    }
    if (strName == "GET /v1/packages/{id}/annotation/episodes") {
        respond(ctxRequest, m_upEngine->annotationListEpisodes(
                                strProject, pathParam(ctxRequest, "id"),
                                queryInt(ctxRequest, "limit", 50),
                                ctxRequest.m_request.queryValue("cursor").value_or("")));
        return true;
    }
    if (strName == "POST /v1/packages/{id}/annotation/episodes/{episode}/reviews") {
        const Json jsBody = ctxRequest.parseBodyJson("审核请求体");
        const std::string strKey = ctxRequest.m_request.headerOr("idempotency-key", std::string());
        validateIdempotencyKey(strKey);
        if (jsBody.contains("round")) {
            Json jsInput = jsBody;
            jsInput["package_id"] = pathParam(ctxRequest, "id");
            jsInput["episode_index"] = requireUint64Path(ctxRequest, "episode", "集序号");
            respond(ctxRequest, m_upEngine->workflowRequest(strProject, ctxRequest.m_infoSession.m_strUserId,
                ctxRequest.m_infoSession.m_strDigest, "review", jsInput, strKey));
            return true;
        }
        respond(ctxRequest, m_upEngine->annotationPutReview(
                                strProject, pathParam(ctxRequest, "id"),
                                requireUint64Path(ctxRequest, "episode", "episode 序号"),
                                requireString(jsBody, "lease_token", 256, "审核请求体"),
                                jsBody, ctxRequest.m_infoSession.m_strUserId, strKey));
        return true;
    }
    if (strName == "GET /v1/packages/{id}/annotation/episodes/{episode}/reviews") {
        respond(ctxRequest, m_upEngine->annotationListReviews(
                                strProject, pathParam(ctxRequest, "id"),
                                requireUint64Path(ctxRequest, "episode", "episode 序号"),
                                queryInt(ctxRequest, "limit", 50),
                                ctxRequest.m_request.queryValue("cursor").value_or("")));
        return true;
    }
    if (strName ==
            "GET /v1/annotation-previews/{preview}/versions/{version}/episodes/{episode}/cameras/{camera}" ||
        strName ==
            "HEAD /v1/annotation-previews/{preview}/versions/{version}/episodes/{episode}/cameras/{camera}") {
        const bool bHead = ctxRequest.m_request.m_strMethod == "HEAD";
        // §3.2：媒体请求项目已在认证阶段解析并授权。
        // ?project_id= 仅限本路由、显式 X-Project-ID 优先、冲突 400、无权 404。这里只按
        // 请求上下文寻址，不再重复解析 query，也不修改会话当前项目。
        respond(ctxRequest, m_upEngine->annotationReadPreview(
                                strProject, pathParam(ctxRequest, "preview"),
                                pathInt(ctxRequest, "version"),
                                requireUint64Path(ctxRequest, "episode", "episode 序号"),
                                pathParam(ctxRequest, "camera"),
                                ctxRequest.m_request.headerOr("range", std::string()),
                                ctxRequest.m_request.headerOr("if-none-match", std::string()),
                                ctxRequest.m_request.headerOr("if-range", std::string()), bHead));
        return true;
    }
    return false;
}

// ---- 在线管理入口 ----
//
// - 本层只做协议翻译与受信构造：操作者 ID、会话摘要、来源都取自已解析的会话上下文，
//   绝不取客户端自报字段。
// - admin_op_id 由（操作者, 方法, 规范化资源, 幂等键）确定性派生。
// - 明文令牌（若端点需要）从请求体读入，在引擎侧转成摘要。

// 构造管理请求的受信上下文：操作者、会话摘要、幂等键与派生出的 admin_op_id。
//
// - 所有在线管理写请求都要求 Idempotency-Key（§5.9.4），缺失或非法即 400。
// - 作用域为操作者加方法加规范化资源，与幂等键一起确定性映射为 admin_op_id。
EngineGateway::AdminRequestContext EngineGateway::adminContext(
    const RequestContext &ctxRequest, const std::string &strResource) const {
    AdminRequestContext ctxOut;
    // 操作者与会话摘要由认证层解析后填入，属于受信入口构造，不取客户端字段。
    ctxOut.m_strOperatorUserId = ctxRequest.m_infoSession.m_strUserId;
    ctxOut.m_strSessionDigest = ctxRequest.m_infoSession.m_strDigest;
    // 所有在线管理写请求都要求 Idempotency-Key（§5.9.4），缺失或非法即 400。
    ctxOut.m_strIdempotencyKey =
        ctxRequest.m_request.headerOr("idempotency-key", std::string());
    validateIdempotencyKey(ctxOut.m_strIdempotencyKey);
    // 作用域为操作者加方法加规范化资源，与幂等键一起确定性映射为 admin_op_id。
    ctxOut.m_strAdminOpId = engine::cmd::adminOpIdForOnline(
        ctxOut.m_strOperatorUserId, ctxRequest.m_request.m_strMethod, strResource,
        ctxOut.m_strIdempotencyKey);
    return ctxOut;
}

bool EngineGateway::handleAdmin(RequestContext &ctxRequest) {
    const std::string &strName = ctxRequest.m_strRouteName;
    auto fnRespond = [&ctxRequest](const engine::EngineResult &resultEngine) {
        // 管理写请求同样经 commit()：与 respond() 同一映射，被移除节点必须得到 503。
        const engine::EngineResult result = normalizeEngineFailure(resultEngine);
        ctxRequest.m_resResponse.m_nStatus = result.m_nStatus;
        ctxRequest.m_resResponse.m_strBody =
            result.m_jsBody.is_null() ? std::string() : dumpJson(result.m_jsBody);
        ctxRequest.m_resResponse.setHeader("Content-Type", "application/json; charset=utf-8");
    };

    if (strName == "GET /v1/admin/projects") {
        fnRespond(m_upEngine->adminListProjects(
            adminLimit(ctxRequest), ctxRequest.m_request.queryValue("cursor").value_or("")));
        return true;
    }
    if (strName == "POST /v1/admin/projects") {
        const Json jsBody = ctxRequest.parseBodyJson("创建项目请求体");
        // 规范化资源取管理动作的类，不含服务端生成的 ID。
        // ID 由 admin_op_id 派生，因此重试稳定；作用域用动作类即可让不同资源与方法
        // 互不串扰。
        const AdminRequestContext ctxAdmin = adminContext(ctxRequest, "projects");
        const std::string strNameArg = requireString(jsBody, "name", 256, "创建项目请求体");
        const std::optional<std::string> optId =
            optionalString(jsBody, "project_id", 32, "创建项目请求体");
        fnRespond(m_upEngine->adminCreateProject(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId,
            strNameArg, optId.value_or("")));
        return true;
    }
    if (strName == "GET /v1/admin/tokens") {
        fnRespond(m_upEngine->adminListTokens(
            ctxRequest.m_request.queryValue("project_id").value_or(""),
            adminLimit(ctxRequest), ctxRequest.m_request.queryValue("cursor").value_or("")));
        return true;
    }
    if (strName == "POST /v1/admin/tokens") {
        const Json jsBody = ctxRequest.parseBodyJson("签发令牌请求体");
        const std::string strProjectId = requireString(jsBody, "project_id", 32, "签发令牌请求体");
        // 明文只在内存中传递，进命令前即转摘要；此处不落任何日志。
        const std::string strToken = requireString(jsBody, "token", 1024, "签发令牌请求体");
        const bool bCanWrite = jsBody.value("can_write", true);
        const AdminRequestContext ctxAdmin =
            adminContext(ctxRequest, "tokens/" + strProjectId);
        fnRespond(m_upEngine->adminIssueToken(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId,
            strProjectId, bCanWrite, strToken));
        return true;
    }
    if (strName == "DELETE /v1/admin/tokens/{digest}") {
        const std::string strDigest = pathParam(ctxRequest, "digest");
        const AdminRequestContext ctxAdmin =
            adminContext(ctxRequest, "tokens/" + strDigest);
        fnRespond(m_upEngine->adminRevokeToken(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId,
            strDigest));
        return true;
    }
    if (strName == "POST /v1/admin/tokens/revoke-all") {
        const Json jsBody = ctxRequest.parseBodyJson("批量吊销请求体");
        const std::string strProjectId =
            requireString(jsBody, "project_id", 32, "批量吊销请求体");
        const AdminRequestContext ctxAdmin =
            adminContext(ctxRequest, "tokens-revoke-all/" + strProjectId);
        fnRespond(m_upEngine->adminRevokeAllTokens(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId,
            strProjectId));
        return true;
    }
    if (strName == "GET /v1/admin/users") {
        fnRespond(m_upEngine->adminListUsers(
            adminLimit(ctxRequest), ctxRequest.m_request.queryValue("cursor").value_or("")));
        return true;
    }
    if (strName == "POST /v1/admin/users") {
        const Json jsBody = ctxRequest.parseBodyJson("创建用户请求体");
        const std::string strUsername = requireString(jsBody, "username", 256, "创建用户请求体");
        const std::string strPassword = requireString(jsBody, "password", 1024, "创建用户请求体");
        const std::string strDisplayName = jsBody.value("display_name", std::string());
        const bool bAdmin = jsBody.value("admin", false);
        const AdminRequestContext ctxAdmin = adminContext(ctxRequest, "users");
        fnRespond(m_upEngine->adminCreateUser(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId,
            strUsername, strPassword, strDisplayName, bAdmin));
        return true;
    }
    if (strName == "PATCH /v1/admin/users/{id}") {
        const Json jsBody = ctxRequest.parseBodyJson("设置用户状态请求体");
        if (jsBody.contains("admin")) {
            Json jsInput = jsBody; jsInput["user_id"] = pathParam(ctxRequest, "id");
            const auto ctxAdmin = adminContext(ctxRequest, "users/" + pathParam(ctxRequest, "id"));
            fnRespond(m_upEngine->workflowRequest(ctxRequest.m_strProjectId, ctxAdmin.m_strOperatorUserId,
                ctxAdmin.m_strSessionDigest, "user-update", jsInput, ctxAdmin.m_strIdempotencyKey));
            return true;
        }
        if (!jsBody.contains("disabled") || !jsBody["disabled"].is_boolean()) {
            throw err::invalidRequest("字段类型错误: disabled");
        }
        const std::string strUserId = pathParam(ctxRequest, "id");
        const AdminRequestContext ctxAdmin = adminContext(ctxRequest, "users/" + strUserId);
        fnRespond(m_upEngine->adminSetUserDisabled(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId,
            strUserId, jsBody["disabled"].get<bool>()));
        return true;
    }
    if (strName == "PUT /v1/admin/users/{id}/projects/{pid}") {
        const Json jsBody = ctxRequest.parseBodyJson("授权请求体");
        if (jsBody.contains("permissions")) {
            Json jsInput = jsBody; jsInput["user_id"] = pathParam(ctxRequest, "id"); jsInput["target_project_id"] = pathParam(ctxRequest, "pid");
            const auto ctxAdmin = adminContext(ctxRequest, "users/" + pathParam(ctxRequest, "id"));
            fnRespond(m_upEngine->workflowRequest(ctxRequest.m_strProjectId, ctxAdmin.m_strOperatorUserId,
                ctxAdmin.m_strSessionDigest, "user-permissions", jsInput, ctxAdmin.m_strIdempotencyKey));
            return true;
        }
        const bool bCanWrite = jsBody.value("can_write", false);
        const std::string strUserId = pathParam(ctxRequest, "id");
        const std::string strProjectId = pathParam(ctxRequest, "pid");
        const AdminRequestContext ctxAdmin =
            adminContext(ctxRequest, "users/" + strUserId + "/projects/" + strProjectId);
        fnRespond(m_upEngine->adminSetUserProject(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId,
            strUserId, strProjectId, bCanWrite));
        return true;
    }
    if (strName == "DELETE /v1/admin/users/{id}/projects/{pid}") {
        const std::string strUserId = pathParam(ctxRequest, "id");
        const std::string strProjectId = pathParam(ctxRequest, "pid");
        const AdminRequestContext ctxAdmin =
            adminContext(ctxRequest, "users/" + strUserId + "/projects/" + strProjectId);
        fnRespond(m_upEngine->adminRevokeUserProject(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId,
            strUserId, strProjectId));
        return true;
    }
    if (strName == "POST /v1/admin/users/{id}/revoke-sessions") {
        const std::string strUserId = pathParam(ctxRequest, "id");
        const AdminRequestContext ctxAdmin =
            adminContext(ctxRequest, "users/" + strUserId + "/revoke-sessions");
        fnRespond(m_upEngine->adminRevokeUserSessions(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId,
            strUserId));
        return true;
    }
    // 复制功能标记：查询加三个启用动作。
    //
    // - 启用是管理写请求，与其它写端点一样要求 Idempotency-Key（adminContext 内校验并
    //   派生 admin_op_id）；查询不需要。
    // - 请求体被忽略：本入口只表达"启用"，构造原语里没有 enabled=false（撤销属回滚流程）。
    if (strName == "GET /v1/admin/features") {
        fnRespond(m_upEngine->adminFeatureFlags());
        return true;
    }
    if (strName == "POST /v1/admin/features/safe-blob-gc") {
        const AdminRequestContext ctxAdmin = adminContext(ctxRequest, "features/safe-blob-gc");
        fnRespond(m_upEngine->adminEnableSafeBlobGc(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId));
        return true;
    }
    if (strName == "POST /v1/admin/features/chunkref-index") {
        const AdminRequestContext ctxAdmin = adminContext(ctxRequest, "features/chunkref-index");
        fnRespond(m_upEngine->adminEnableChunkRefIndex(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId));
        return true;
    }
    if (strName == "POST /v1/admin/features/conversion-cancel-resolution") {
        const AdminRequestContext ctxAdmin =
            adminContext(ctxRequest, "features/conversion-cancel-resolution");
        fnRespond(m_upEngine->adminEnableConversionCancelResolution(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId));
        return true;
    }
    // §9 第 8 条：admin_result_v1 复制边界。启用是管理写请求，照 §5.9.4 强制
    // Idempotency-Key（adminContext 内校验并派生 admin_op_id）。
    // 只表达"启用"：撤销属回滚流程，构造原语里没有 enabled=false。
    if (strName == "POST /v1/admin/features/admin-result-v1") {
        const AdminRequestContext ctxAdmin = adminContext(ctxRequest, "features/admin-result-v1");
        fnRespond(m_upEngine->adminEnableAdminResultV1(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId));
        return true;
    }
    // §6.3：resumable_upload_assembly 复制边界。启用是管理写请求，照 §5.9.4 强制
    // Idempotency-Key（adminContext 内校验并派生 admin_op_id）。
    // 只表达"启用"：撤销属回滚流程，构造原语里没有 enabled=false。
    if (strName == "POST /v1/admin/features/resumable-upload-assembly") {
        const AdminRequestContext ctxAdmin =
            adminContext(ctxRequest, "features/resumable-upload-assembly");
        fnRespond(m_upEngine->adminEnableResumableUploadAssembly(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId));
        return true;
    }
    // §7.1：credential_order_v1（撤销按 Raft 顺序裁决）复制边界。
    //
    // - 与其它标记写端点同构：管理会话鉴权、强制 Idempotency-Key（adminContext 校验并
    //   派生 admin_op_id）、只表达"启用"。
    // - 影响报告（纯计数）由引擎在提交前计算，随响应一并返回。
    if (strName == "POST /v1/admin/features/credential-order-v1") {
        const AdminRequestContext ctxAdmin =
            adminContext(ctxRequest, "features/credential-order-v1");
        fnRespond(m_upEngine->adminEnableCredentialOrderV1(
            ctxAdmin.m_strOperatorUserId, ctxAdmin.m_strSessionDigest, ctxAdmin.m_strAdminOpId));
        return true;
    }
    return false;
}

}  // namespace sp
