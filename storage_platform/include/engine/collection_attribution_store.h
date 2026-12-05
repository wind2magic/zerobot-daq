#pragma once

/**
 * @file collection_attribution_store.h
 * @brief 采集任务归属差异事件的独立 staged 持久化缝（尚未接入公开写路径）。
 *
 * 边界：
 *   - 只把调用方已核验、已归一化的 decision（来自 `collection_attribution.h` 的纯
 *     helper）暂存为 append-only difference event，并生成同批 current pointer 写入；
 *     不调用 `applyBatch`，不申请额度，不改变 CT 默认读快照。
 *   - 不读 Blob/时钟/网络，不做鉴权；只通过 `CollectionAttributionReadState` 做只读
 *     get/有界前缀扫描，生产适配器直接落到 `MetaState::getGeneric` 与
 *     `MetaState::scanPrefixBounded`。
 *   - 键族为 `collection_attribution/event/<project>/<task>/<record_id>` 与
 *     `collection_attribution/current/<project>/<task>/<episode_id>`，全部使用
 *     `encodeSegment`。事件不可覆盖；current pointer 单独存在。
 *   - 同一 project+task+record_id 且同一 canonical subject/review/predecessor 重放时，
 *     在检查 predecessor 或任何可变证据之前返回首条结果；不同内容冲突。
 *   - 事件正文只含规范化 subject/review、显式 predecessor、actor、replicated time 与
 *     content digest；不接收客户端 qualification/count，也不从 reported JSON 路由。
 *
 * 生产接入前，CT core 仍需完成会话/权限/证据守卫/事务幂等/原子分配，并把本 helper
 * 返回的两个 `MetaState::RawWrite` 与父写集合一起提交。
 */

#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/jsonutil.h"
#include "common/timeutil.h"
#include "engine/collection_attribution.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"

namespace sp::engine {

inline constexpr char kCollectionAttributionStorePrefix[] = "collection_attribution/";
inline constexpr char kCollectionAttributionStoreMetaCf[] = "meta";
inline constexpr std::size_t kCollectionAttributionStoreMaxRecordBytes = 64 * 1024;
inline constexpr std::size_t kCollectionAttributionStoreMaxPageEntries = 200;
inline constexpr std::uint64_t kCollectionAttributionStoreMaxScanBytes = 1u << 20;
inline constexpr std::size_t kCollectionAttributionStoreMaxCursorBytes = 2048;

inline constexpr char kCollectionAttributionStoreCodeStaged[] = "staged";
inline constexpr char kCollectionAttributionStoreCodeReplayed[] = "replayed";
inline constexpr char kCollectionAttributionStoreCodeConflict[] = "conflict";
inline constexpr char kCollectionAttributionStoreCodeInvalid[] = "invalid_request";
inline constexpr char kCollectionAttributionStoreCodeStorageFailure[] = "storage_failure";
inline constexpr char kCollectionAttributionStoreCodeContentConflict[] = "content_conflict";
inline constexpr char kCollectionAttributionStoreCodePredecessorConflict[] =
    "predecessor_conflict";
inline constexpr char kCollectionAttributionStoreCodeStoredEventInvalid[] =
    "stored_event_invalid";
inline constexpr char kCollectionAttributionStoreCodeStoredCurrentInvalid[] =
    "stored_current_invalid";
inline constexpr char kCollectionAttributionStoreCodeRecordTooLarge[] = "record_too_large";
inline constexpr char kCollectionAttributionStoreCodeInvalidStoredRecord[] =
    "invalid_stored_record";
inline constexpr char kCollectionAttributionStoreCodeWatermarkMissing[] =
    "watermark_missing";
inline constexpr char kCollectionAttributionStoreCodeWatermarkMismatch[] =
    "watermark_mismatch";

/// 只读 get 结果；`m_bOk=false` 表示存储读取失败，而不是不存在。
struct CollectionAttributionReadValue {
    bool m_bOk = false;
    bool m_bFound = false;
    std::string m_strValue;
};

struct CollectionAttributionReadEntry {
    std::string m_strKey;
    std::string m_strValue;

    bool operator==(const CollectionAttributionReadEntry &) const = default;
};

/// 有界前缀扫描结果；`m_bOk=false` 表示读取失败，条目可能不完整。
struct CollectionAttributionReadPage {
    bool m_bOk = false;
    bool m_bHasMore = false;
    std::vector<CollectionAttributionReadEntry> m_vEntries;
};

/**
 * @brief 只读 get/有界前缀扫描缝；生产实现见 `CollectionAttributionMetaStateReader`。
 *
 * `scanPrefix` 的 `strStartKey` 为包含起点（与 MetaState::scanPrefixBounded 一致），
 * 调用方在 listing helper 内按排他 cursor 过滤。
 */
class CollectionAttributionReadState {
public:
    virtual ~CollectionAttributionReadState() = default;
    virtual CollectionAttributionReadValue get(const std::string &strKey) = 0;
    virtual CollectionAttributionReadPage scanPrefix(const std::string &strPrefix,
                                                     const std::string &strStartKey,
                                                     std::size_t nMaxEntries,
                                                     std::uint64_t u64MaxBytes) = 0;
};

/**
 * @brief 直接适配现有 MetaState 的只读实现。
 *
 * `get` 把 `getGeneric` 的异常转为 `m_bOk=false`；`scanPrefix` 使用
 * `MetaState::scanPrefixBounded(MetaState::cfMeta(), ...)`，不整库物化。
 */
class CollectionAttributionMetaStateReader final : public CollectionAttributionReadState {
public:
    explicit CollectionAttributionMetaStateReader(MetaState &meta);

    CollectionAttributionReadValue get(const std::string &strKey) override;
    CollectionAttributionReadPage scanPrefix(const std::string &strPrefix,
                                             const std::string &strStartKey,
                                             std::size_t nMaxEntries,
                                             std::uint64_t u64MaxBytes) override;

private:
    MetaState &m_meta;
};

enum class CollectionAttributionStageOutcome {
    kStored = 0,
    kReplayed,
    kConflict,
    kInvalid,
    kStorageFailure,
};

/// 归属内容的不可变 subject 身份；不包含可随证据到齐变化的 qualification/count。
enum class CollectionAttributionSubjectKind {
    kRegisteredEpisodePin = 0,
    kReceiptItem,
};

/**
 * @brief caller-authenticated immutable subject identity/pin。
 *
 * - `kRegisteredEpisodePin`：已登记 Episode 的 `episode_id`（可选固定
 *   `source_group_id`）；这是已注册记录的稳定身份。
 * - `kReceiptItem`：尚未登记的回流条目身份 `{transfer_id, episode_id,
 *   item_sha256}`。
 *
 * 两种变体互斥；实际采集快照（task/scene/instruction/operator/robot/start）不在
 * 此身份中，只作为新建 resolve 的可选审计快照。
 */
struct CollectionAttributionSubjectIdentity {
    CollectionAttributionSubjectKind m_eKind =
        CollectionAttributionSubjectKind::kRegisteredEpisodePin;
    std::string m_strEpisodeId;
    /// 仅 kRegisteredEpisodePin 使用；可为空（未保存/未知同源）。
    std::string m_strSourceGroupId;
    /// 仅 kRegisteredEpisodePin 使用：登记记录当前 authoritative artifact 固定 pin。
    /// 同一 episode/source 被人工 register 重新 pin 到另一 descriptor 时，此值变化，
    /// 同 record_id 的事件内容摘要随之变化并冲突，不能返回旧 overlay/replay。
    std::optional<CollectionArtifactFixedRef> m_optArtifact;
    /// 仅 kReceiptItem 使用。
    std::string m_strTransferId;
    /// 仅 kReceiptItem 使用。
    std::string m_strItemSha256;

    bool operator==(const CollectionAttributionSubjectIdentity &) const = default;
};

struct CollectionAttributionStageRequest {
    std::string m_strProjectId;
    std::string m_strCollectionTaskId;
    std::string m_strRecordId;
    /// 空表示该 episode 的首条事件；非空必须等于 current pointer 的 record_id。
    std::string m_strSupersedesRecordId;
    std::string m_strActor;
    /// 已复制的确定性时间（RFC 3339），不使用本地时钟。
    std::string m_strDecidedAt;
    CollectionAttributionSubjectIdentity m_subject;
    /// 仅新建 verified resolve 需要；hold/no_credit 与 replay 不需要。
    std::optional<CollectionAttributionActualFacts> m_optActualSnapshot;
    CollectionAttributionReview m_review;
    /// 纯 helper 产生的可信结果；只在新建事件时要求 accepted 且与 review 一致。
    CollectionAttributionResult m_decision;
    /// 不可变的上报任务/执行单引用（审计用，原样留痕）；无上报引用时为 null。
    Json m_jsOriginalReported = Json(nullptr);
};

struct CollectionAttributionStageResult {
    CollectionAttributionStageOutcome m_eOutcome =
        CollectionAttributionStageOutcome::kInvalid;
    std::string m_strCode;
    std::string m_strMessage;
    std::string m_strRecordId;
    std::string m_strContentSha256;
    /// staged 时为待写入事件；replayed 时为已有首条事件。
    Json m_jsEvent = Json::object();
};

struct CollectionAttributionListRequest {
    std::string m_strProjectId;
    std::string m_strCollectionTaskId;
    /// 排他续扫键；空表示从头。cursor 不签名，必须与显式 project/task/watermark
    /// 字段一起使用。
    std::string m_strCursor;
    std::size_t m_nLimit = 0;
    /// 调用方期望的上一页 watermark；首屏可为空。
    std::string m_strExpectedWatermark;
    /// CT core 从同一 ReadIndex 提供的 authoritative state_version；不可为空。
    /// 本 helper 只绑定/回显，不证明读取前后快照一致。
    std::string m_strAuthoritativeWatermark;
    /// 已认证的读取发起者；本 helper 只回显，不鉴权。
    std::string m_strIssuer;
};

struct CollectionAttributionListPage {
    bool m_bOk = false;
    std::string m_strCode;
    std::string m_strMessage;
    std::vector<Json> m_vEvents;
    std::string m_strNextCursor;
    bool m_bHasMore = false;
    /// 本次读取绑定的 authoritative state_version；不是快照一致性证明。
    std::string m_strAuthoritativeWatermark;
    std::string m_strIssuer;
};

inline std::string collectionAttributionEventKey(const std::string &strProjectId,
                                                 const std::string &strCollectionTaskId,
                                                 const std::string &strRecordId) {
    return std::string(kCollectionAttributionStorePrefix) + "event/" +
           encodeSegment(strProjectId) + "/" + encodeSegment(strCollectionTaskId) + "/" +
           encodeSegment(strRecordId);
}

inline std::string collectionAttributionCurrentKey(const std::string &strProjectId,
                                                   const std::string &strCollectionTaskId,
                                                   const std::string &strEpisodeId) {
    return std::string(kCollectionAttributionStorePrefix) + "current/" +
           encodeSegment(strProjectId) + "/" + encodeSegment(strCollectionTaskId) + "/" +
           encodeSegment(strEpisodeId);
}

inline std::string collectionAttributionEventPrefix(const std::string &strProjectId,
                                                    const std::string &strCollectionTaskId) {
    return std::string(kCollectionAttributionStorePrefix) + "event/" +
           encodeSegment(strProjectId) + "/" + encodeSegment(strCollectionTaskId) + "/";
}

inline Json collectionAttributionSubjectJson(
    const CollectionAttributionSubjectIdentity &subject) {
    if (subject.m_eKind == CollectionAttributionSubjectKind::kReceiptItem) {
        return Json{{"kind", "receipt_item"},
                    {"transfer_id", subject.m_strTransferId},
                    {"episode_id", subject.m_strEpisodeId},
                    {"item_sha256", subject.m_strItemSha256}};
    }
    return Json{{"kind", "registered_episode_pin"},
                {"episode_id", subject.m_strEpisodeId},
                {"source_group_id",
                 subject.m_strSourceGroupId.empty()
                     ? Json(nullptr)
                     : Json(subject.m_strSourceGroupId)},
                {"artifact", subject.m_optArtifact.has_value()
                                 ? detail::artifactJson(*subject.m_optArtifact)
                                 : Json(nullptr)}};
}

inline Json collectionAttributionReviewJson(const CollectionAttributionReview &review) {
    return Json{{"decision", detail::decisionCode(review.m_eDecision)},
                {"reason", review.m_strReason},
                {"resolved_task_ref",
                 review.m_optResolvedTaskRef.has_value()
                     ? detail::taskRefJson(*review.m_optResolvedTaskRef)
                     : Json(nullptr)},
                {"resolved_order_ref",
                 review.m_optResolvedOrderRef.has_value()
                     ? detail::orderRefJson(*review.m_optResolvedOrderRef)
                     : Json(nullptr)},
                {"credit_task_ref",
                 review.m_optCreditTaskRef.has_value()
                     ? detail::taskRefJson(*review.m_optCreditTaskRef)
                     : Json(nullptr)}};
}

/// 对规范化 subject/review 的精确 SHA-256（规范 JSON）。
inline std::string collectionAttributionContentDigest(
    const CollectionAttributionSubjectIdentity &subject,
    const CollectionAttributionReview &review) {
    return jsonDigest(Json{{"subject", collectionAttributionSubjectJson(subject)},
                           {"review", collectionAttributionReviewJson(review)}});
}

namespace detail {

inline bool isCollectionAttributionRecordId(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 128) return false;
    for (char chValue : strValue) {
        const bool bAlnum = (chValue >= '0' && chValue <= '9') ||
                            (chValue >= 'A' && chValue <= 'Z') ||
                            (chValue >= 'a' && chValue <= 'z');
        if (!bAlnum && chValue != '-' && chValue != '_' && chValue != '.' &&
            chValue != ':') {
            return false;
        }
    }
    return true;
}

inline bool isTransferId(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 64) return false;
    const auto fnAlnum = [](char chValue) {
        return (chValue >= '0' && chValue <= '9') ||
               (chValue >= 'A' && chValue <= 'Z') ||
               (chValue >= 'a' && chValue <= 'z');
    };
    if (!fnAlnum(strValue.front())) return false;
    for (char chValue : strValue) {
        if (!fnAlnum(chValue) && chValue != '-' && chValue != '_') return false;
    }
    return true;
}

inline bool isSubjectIdentityValid(const CollectionAttributionSubjectIdentity &subject) {
    if (!isBoundedText(subject.m_strEpisodeId, 512, true)) return false;
    if (subject.m_eKind == CollectionAttributionSubjectKind::kReceiptItem) {
        return !subject.m_optArtifact.has_value() && subject.m_strSourceGroupId.empty() &&
               isTransferId(subject.m_strTransferId) &&
               isSha256(subject.m_strItemSha256);
    }
    if (subject.m_eKind != CollectionAttributionSubjectKind::kRegisteredEpisodePin) {
        return false;
    }
    if (!subject.m_strTransferId.empty() || !subject.m_strItemSha256.empty()) return false;
    if (!subject.m_strSourceGroupId.empty() && !isSha256(subject.m_strSourceGroupId)) {
        return false;
    }
    // 有规范同源摘要的已交付登记必须同时带 authoritative artifact pin。
    if (!subject.m_strSourceGroupId.empty() && !subject.m_optArtifact.has_value()) {
        return false;
    }
    if (subject.m_optArtifact.has_value()) {
        const CollectionArtifactFixedRef &ref = *subject.m_optArtifact;
        if (!isBoundedText(ref.m_strPackageId, 128, false) ||
            ref.m_u64Version == 0 || !isSha256(ref.m_strManifestDigest) ||
            !isBoundedText(ref.m_strPath, 1024, true) || !isSha256(ref.m_strSha256)) {
            return false;
        }
    }
    return true;
}

inline bool isStoredSubjectJson(const Json &jsSubject, std::string &strEpisodeId) {
    if (!jsSubject.is_object()) return false;
    std::string strKind;
    if (!jsonString(jsSubject, "kind", strKind)) return false;
    if (!jsonString(jsSubject, "episode_id", strEpisodeId) ||
        !isBoundedText(strEpisodeId, 512, true)) {
        return false;
    }
    if (strKind == "registered_episode_pin") {
        if (jsSubject.contains("transfer_id") || jsSubject.contains("item_sha256")) {
            return false;
        }
        const auto iterSource = jsSubject.find("source_group_id");
        if (iterSource == jsSubject.end()) return false;
        if (!iterSource->is_null() &&
            !(iterSource->is_string() && isSha256(iterSource->get<std::string>()))) {
            return false;
        }
        const auto iterArtifact = jsSubject.find("artifact");
        if (iterArtifact == jsSubject.end()) return false;
        if (iterArtifact->is_null()) return true;
        if (!iterArtifact->is_object()) return false;
        const Json &jsArtifact = *iterArtifact;
        std::string strValue;
        if (!jsonString(jsArtifact, "package_id", strValue) ||
            !isBoundedText(strValue, 128, false)) {
            return false;
        }
        std::uint64_t u64Version = 0;
        std::string strManifestDigest;
        std::string strPath;
        std::string strSha;
        const auto iterVersion = jsArtifact.find("version");
        return iterVersion != jsArtifact.end() &&
               isPositiveJsonInteger(*iterVersion, u64Version) &&
               jsonString(jsArtifact, "manifest_digest", strManifestDigest) &&
               isSha256(strManifestDigest) &&
               jsonString(jsArtifact, "path", strPath) &&
               isBoundedText(strPath, 1024, true) &&
               jsonString(jsArtifact, "sha256", strSha) && isSha256(strSha);
    }
    if (strKind == "receipt_item") {
        if (jsSubject.contains("source_group_id") || jsSubject.contains("artifact")) {
            return false;
        }
        std::string strTransferId;
        std::string strItemSha;
        return jsonString(jsSubject, "transfer_id", strTransferId) &&
               isTransferId(strTransferId) &&
               jsonString(jsSubject, "item_sha256", strItemSha) && isSha256(strItemSha);
    }
    return false;
}

inline bool parseStoredJson(const std::string &strValue, Json &jsOut) {
    try {
        jsOut = parseJsonStrict(strValue, "collection_attribution_record");
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

inline CollectionAttributionStageResult stageFailure(
    CollectionAttributionStageOutcome eOutcome, const std::string &strCode,
    const std::string &strMessage) {
    CollectionAttributionStageResult result;
    result.m_eOutcome = eOutcome;
    result.m_strCode = strCode;
    result.m_strMessage = strMessage;
    return result;
}

inline bool isReviewStorable(const CollectionAttributionReview &review,
                             std::string &strCode) {
    if (!isBoundedText(review.m_strReason, 4096, true)) {
        strCode = kCollectionAttributionStoreCodeInvalid;
        return false;
    }
    if (review.m_optResolvedOrderRef.has_value() &&
        !review.m_optResolvedTaskRef.has_value()) {
        strCode = kCollectionAttributionStoreCodeInvalid;
        return false;
    }
    if (review.m_optResolvedTaskRef.has_value() &&
        !isCanonicalCollectionTaskRef(*review.m_optResolvedTaskRef)) {
        strCode = kCollectionAttributionStoreCodeInvalid;
        return false;
    }
    if (review.m_optResolvedOrderRef.has_value() &&
        !isCanonicalCollectionOrderRef(*review.m_optResolvedOrderRef)) {
        strCode = kCollectionAttributionStoreCodeInvalid;
        return false;
    }
    if (review.m_optCreditTaskRef.has_value() &&
        !isCanonicalCollectionTaskRef(*review.m_optCreditTaskRef)) {
        strCode = kCollectionAttributionStoreCodeInvalid;
        return false;
    }
    if (review.m_eDecision == CollectionAttributionDecision::kHold &&
        (review.m_optResolvedTaskRef.has_value() ||
         review.m_optResolvedOrderRef.has_value() ||
         review.m_optCreditTaskRef.has_value())) {
        strCode = kCollectionAttributionStoreCodeInvalid;
        return false;
    }
    if (review.m_eDecision == CollectionAttributionDecision::kNoCredit &&
        review.m_optCreditTaskRef.has_value()) {
        strCode = kCollectionAttributionStoreCodeInvalid;
        return false;
    }
    if (review.m_eDecision == CollectionAttributionDecision::kResolve &&
        !review.m_optResolvedTaskRef.has_value()) {
        strCode = kCollectionAttributionStoreCodeInvalid;
        return false;
    }
    return true;
}

inline bool isSchemaVersionOne(const Json &jsValue) {
    if (!jsValue.is_object()) return false;
    const auto iter = jsValue.find("schema_version");
    if (iter == jsValue.end()) return false;
    if (iter->is_number_unsigned()) return iter->get<std::uint64_t>() == 1;
    if (iter->is_number_integer()) return iter->get<std::int64_t>() == 1;
    return false;
}

inline bool isStoredEventContentDigest(const Json &jsEvent, const std::string &strSha) {
    if (!jsEvent.contains("subject") || !jsEvent["subject"].is_object() ||
        !jsEvent.contains("review") || !jsEvent["review"].is_object()) {
        return false;
    }
    return jsonDigest(Json{{"subject", jsEvent["subject"]},
                           {"review", jsEvent["review"]}}) == strSha;
}

inline bool isStoredEventIdentity(const Json &jsEvent, const std::string &strProjectId,
                                  const std::string &strCollectionTaskId,
                                  const std::string &strRecordId,
                                  const CollectionAttributionSubjectIdentity &subject,
                                  std::string &strSha, std::string &strSupersedes,
                                  bool &bHasSupersedes) {
    if (!jsEvent.is_object()) return false;
    if (!isSchemaVersionOne(jsEvent)) return false;
    std::string strField;
    if (!jsonString(jsEvent, "kind", strField) ||
        strField != "collection_attribution_difference") {
        return false;
    }
    if (!jsonString(jsEvent, "project_id", strField) || strField != strProjectId) return false;
    if (!jsonString(jsEvent, "collection_task_id", strField) ||
        strField != strCollectionTaskId) {
        return false;
    }
    if (!jsonString(jsEvent, "record_id", strField) || strField != strRecordId) return false;
    if (!jsonString(jsEvent, "episode_id", strField) ||
        strField != subject.m_strEpisodeId) {
        return false;
    }
    if (!jsEvent.contains("subject") || !jsEvent["subject"].is_object()) return false;
    std::string strStoredSubjectEpisode;
    if (!isStoredSubjectJson(jsEvent["subject"], strStoredSubjectEpisode) ||
        strStoredSubjectEpisode != subject.m_strEpisodeId) {
        return false;
    }
    if (!jsonString(jsEvent, "content_sha256", strSha) || !isSha256(strSha)) return false;
    if (!jsEvent.contains("actual") ||
        (!jsEvent["actual"].is_null() && !jsEvent["actual"].is_object())) {
        return false;
    }
    if (!jsonString(jsEvent, "actor", strField) ||
        !isBoundedText(strField, 128, false)) {
        return false;
    }
    if (!jsonString(jsEvent, "decided_at", strField) ||
        !parseRfc3339(strField).has_value()) {
        return false;
    }
    if (!isStoredEventContentDigest(jsEvent, strSha)) return false;
    const auto iterSupersedes = jsEvent.find("supersedes_record_id");
    if (iterSupersedes == jsEvent.end()) return false;
    if (iterSupersedes->is_null()) {
        bHasSupersedes = false;
        strSupersedes.clear();
    } else if (iterSupersedes->is_string()) {
        bHasSupersedes = true;
        strSupersedes = iterSupersedes->get<std::string>();
        if (!strSupersedes.empty() &&
            !isCollectionAttributionRecordId(strSupersedes)) {
            return false;
        }
    } else {
        return false;
    }
    return true;
}

inline bool isStoredCurrentIdentity(const Json &jsCurrent, const std::string &strProjectId,
                                    const std::string &strCollectionTaskId,
                                    const std::string &strEpisodeId,
                                    std::string &strRecordId) {
    if (!jsCurrent.is_object()) return false;
    if (!isSchemaVersionOne(jsCurrent)) return false;
    std::string strField;
    if (!jsonString(jsCurrent, "kind", strField) ||
        strField != "collection_attribution_current") {
        return false;
    }
    if (!jsonString(jsCurrent, "project_id", strField) || strField != strProjectId) return false;
    if (!jsonString(jsCurrent, "collection_task_id", strField) ||
        strField != strCollectionTaskId) {
        return false;
    }
    if (!jsonString(jsCurrent, "episode_id", strField) || strField != strEpisodeId) return false;
    if (!jsonString(jsCurrent, "record_id", strRecordId)) return false;
    if (!jsonString(jsCurrent, "content_sha256", strField) || !isSha256(strField)) return false;
    if (!jsonString(jsCurrent, "actor", strField) ||
        !isBoundedText(strField, 128, false)) {
        return false;
    }
    if (!jsonString(jsCurrent, "decided_at", strField) ||
        !parseRfc3339(strField).has_value()) {
        return false;
    }
    return isCollectionAttributionRecordId(strRecordId);
}

inline bool isStoredEventListable(const Json &jsEvent, const std::string &strProjectId,
                                  const std::string &strCollectionTaskId) {
    if (!jsEvent.is_object()) return false;
    if (!isSchemaVersionOne(jsEvent)) return false;
    std::string strField;
    if (!jsonString(jsEvent, "kind", strField) ||
        strField != "collection_attribution_difference") {
        return false;
    }
    if (!jsonString(jsEvent, "project_id", strField) || strField != strProjectId) return false;
    if (!jsonString(jsEvent, "collection_task_id", strField) ||
        strField != strCollectionTaskId) {
        return false;
    }
    if (!jsonString(jsEvent, "record_id", strField) ||
        !isCollectionAttributionRecordId(strField)) {
        return false;
    }
    std::string strEpisodeId;
    if (!jsonString(jsEvent, "episode_id", strEpisodeId) || strEpisodeId.empty()) return false;
    if (!jsEvent.contains("subject") || !jsEvent["subject"].is_object()) return false;
    std::string strSubjectEpisode;
    if (!isStoredSubjectJson(jsEvent["subject"], strSubjectEpisode) ||
        strSubjectEpisode != strEpisodeId) {
        return false;
    }
    if (!jsonString(jsEvent, "content_sha256", strField) || !isSha256(strField)) return false;
    if (!jsEvent.contains("actual") ||
        (!jsEvent["actual"].is_null() && !jsEvent["actual"].is_object())) {
        return false;
    }
    return isStoredEventContentDigest(jsEvent, strField);
}

inline bool isListRequestShapeValid(const CollectionAttributionListRequest &request) {
    if (!isBoundedText(request.m_strProjectId, 128, false) ||
        !isCollectionTaskId(request.m_strCollectionTaskId) || request.m_nLimit == 0 ||
        request.m_nLimit > kCollectionAttributionStoreMaxPageEntries ||
        request.m_strExpectedWatermark.size() > 512 ||
        request.m_strAuthoritativeWatermark.size() > 512 ||
        (!request.m_strExpectedWatermark.empty() &&
         !isBoundedText(request.m_strExpectedWatermark, 512, true)) ||
        (!request.m_strAuthoritativeWatermark.empty() &&
         !isBoundedText(request.m_strAuthoritativeWatermark, 512, true)) ||
        !isBoundedText(request.m_strIssuer, 128, false) ||
        request.m_strCursor.size() > kCollectionAttributionStoreMaxCursorBytes) {
        return false;
    }
    if (!request.m_strCursor.empty() &&
        request.m_strCursor.rfind(
            collectionAttributionEventPrefix(request.m_strProjectId,
                                             request.m_strCollectionTaskId),
            0) != 0) {
        return false;
    }
    return true;
}

}  // namespace detail

/**
 * @brief 暂存一条 append-only 归属差异事件及同批 current pointer。
 *
 * 成功时向 `vParentWrites` 追加**恰好两条** `MetaState::RawWrite`（事件 + current），
 * 调用方必须与父事务一起提交。失败/重放不追加任何写入。
 *
 * 重放按 caller-authenticated subject identity + canonical review digest + explicit
 * predecessor 比较；**在检查 current pointer、新 decision 或 actual snapshot 之前**
 * 返回首条事件。因此历史重放不要求新证据仍可用，也不会用 replay 请求的 actor/time
 * 覆盖原始平台审计身份。新建事件才要求 accepted decision；hold/no_credit 不需要
 * actual snapshot，只有新建 verified resolve 需要。
 */
inline CollectionAttributionStageResult stageCollectionAttributionDecision(
    CollectionAttributionReadState &readState,
    const CollectionAttributionStageRequest &request,
    std::vector<MetaState::RawWrite> &vParentWrites) {
    const auto fnFail = [](CollectionAttributionStageOutcome eOutcome,
                           const std::string &strCode, const std::string &strMessage) {
        return detail::stageFailure(eOutcome, strCode, strMessage);
    };

    if (!detail::isBoundedText(request.m_strProjectId, 128, false) ||
        !detail::isCollectionTaskId(request.m_strCollectionTaskId) ||
        !detail::isCollectionAttributionRecordId(request.m_strRecordId) ||
        (!request.m_strSupersedesRecordId.empty() &&
         (!detail::isCollectionAttributionRecordId(request.m_strSupersedesRecordId) ||
          request.m_strSupersedesRecordId == request.m_strRecordId)) ||
        !detail::isBoundedText(request.m_strActor, 128, false) ||
        !parseRfc3339(request.m_strDecidedAt).has_value()) {
        return fnFail(CollectionAttributionStageOutcome::kInvalid,
                      kCollectionAttributionStoreCodeInvalid,
                      "项目/任务/record/predecessor/actor/time 形状非法");
    }
    std::string strCode;
    if (!detail::isSubjectIdentityValid(request.m_subject)) {
        return fnFail(CollectionAttributionStageOutcome::kInvalid,
                      kCollectionAttributionStoreCodeInvalid,
                      "subject 不是 caller-authenticated 的稳定身份/pin");
    }
    if (!detail::isReviewStorable(request.m_review, strCode)) {
        return fnFail(CollectionAttributionStageOutcome::kInvalid,
                      kCollectionAttributionStoreCodeInvalid,
                      "review 不是可持久化的归一化决定");
    }

    const std::string strContentSha =
        collectionAttributionContentDigest(request.m_subject, request.m_review);
    const std::string strEventKey = collectionAttributionEventKey(
        request.m_strProjectId, request.m_strCollectionTaskId, request.m_strRecordId);

    const CollectionAttributionReadValue existing = readState.get(strEventKey);
    if (!existing.m_bOk) {
        return fnFail(CollectionAttributionStageOutcome::kStorageFailure,
                      kCollectionAttributionStoreCodeStorageFailure,
                      "读取既有事件失败");
    }
    if (existing.m_bFound) {
        Json jsStored;
        if (!detail::parseStoredJson(existing.m_strValue, jsStored)) {
            return fnFail(CollectionAttributionStageOutcome::kConflict,
                          kCollectionAttributionStoreCodeStoredEventInvalid,
                          "既有事件不是合法 JSON");
        }
        std::string strStoredSha;
        std::string strStoredSupersedes;
        bool bStoredHasSupersedes = false;
        if (!detail::isStoredEventIdentity(
                jsStored, request.m_strProjectId, request.m_strCollectionTaskId,
                request.m_strRecordId, request.m_subject, strStoredSha,
                strStoredSupersedes, bStoredHasSupersedes)) {
            return fnFail(CollectionAttributionStageOutcome::kConflict,
                          kCollectionAttributionStoreCodeStoredEventInvalid,
                          "既有事件身份/形状不合法");
        }
        const bool bSamePredecessor =
            bStoredHasSupersedes
                ? (strStoredSupersedes == request.m_strSupersedesRecordId)
                : request.m_strSupersedesRecordId.empty();
        if (strStoredSha != strContentSha || !bSamePredecessor) {
            return fnFail(CollectionAttributionStageOutcome::kConflict,
                          kCollectionAttributionStoreCodeContentConflict,
                          "同一 record_id 的内容或 predecessor 不同");
        }
        CollectionAttributionStageResult replayed;
        replayed.m_eOutcome = CollectionAttributionStageOutcome::kReplayed;
        replayed.m_strCode = kCollectionAttributionStoreCodeReplayed;
        replayed.m_strMessage = "replayed first result";
        replayed.m_strRecordId = request.m_strRecordId;
        replayed.m_strContentSha256 = strStoredSha;
        replayed.m_jsEvent = std::move(jsStored);
        return replayed;
    }

    const std::string strCurrentKey = collectionAttributionCurrentKey(
        request.m_strProjectId, request.m_strCollectionTaskId,
        request.m_subject.m_strEpisodeId);
    const CollectionAttributionReadValue current = readState.get(strCurrentKey);
    if (!current.m_bOk) {
        return fnFail(CollectionAttributionStageOutcome::kStorageFailure,
                      kCollectionAttributionStoreCodeStorageFailure,
                      "读取 current pointer 失败");
    }
    if (current.m_bFound) {
        Json jsCurrent;
        if (!detail::parseStoredJson(current.m_strValue, jsCurrent)) {
            return fnFail(CollectionAttributionStageOutcome::kConflict,
                          kCollectionAttributionStoreCodeStoredCurrentInvalid,
                          "current pointer 不是合法 JSON");
        }
        std::string strCurrentRecordId;
        if (!detail::isStoredCurrentIdentity(
                jsCurrent, request.m_strProjectId, request.m_strCollectionTaskId,
                request.m_subject.m_strEpisodeId, strCurrentRecordId) ||
            strCurrentRecordId == request.m_strRecordId) {
            return fnFail(CollectionAttributionStageOutcome::kConflict,
                          kCollectionAttributionStoreCodeStoredCurrentInvalid,
                          "current pointer 身份不合法或指向未写入的同一 record");
        }
        if (request.m_strSupersedesRecordId != strCurrentRecordId) {
            return fnFail(CollectionAttributionStageOutcome::kConflict,
                          kCollectionAttributionStoreCodePredecessorConflict,
                          "supersedes_record_id 未精确指向当前 pointer");
        }
    } else if (!request.m_strSupersedesRecordId.empty()) {
        return fnFail(CollectionAttributionStageOutcome::kConflict,
                      kCollectionAttributionStoreCodePredecessorConflict,
                      "episode 尚无 current pointer，不能声明 predecessor");
    }

    // 新建事件才采信当前 decision；历史重放已在上面返回，不要求新 decision 可用。
    if (!request.m_decision.accepted() ||
        request.m_decision.m_strCode != kCollectionAttributionCodeAccepted ||
        request.m_decision.decision() != request.m_review.m_eDecision ||
        !request.m_decision.m_jsDecisionEvent.is_object() ||
        request.m_decision.m_jsDecisionEvent.empty()) {
        return fnFail(CollectionAttributionStageOutcome::kInvalid,
                      kCollectionAttributionStoreCodeInvalid,
                      "新事件的 decision 不是纯 helper 生成的可信结果");
    }
    const bool bResolve =
        request.m_review.m_eDecision == CollectionAttributionDecision::kResolve;
    if (bResolve) {
        if (!request.m_optActualSnapshot.has_value()) {
            return fnFail(CollectionAttributionStageOutcome::kInvalid,
                          kCollectionAttributionStoreCodeInvalid,
                          "新 resolve 缺少 verified actual snapshot");
        }
        if (!detail::isActualFactsValid(*request.m_optActualSnapshot, strCode)) {
            return fnFail(CollectionAttributionStageOutcome::kInvalid,
                          kCollectionAttributionStoreCodeInvalid,
                          "actual snapshot 不是已归一化的固定实际事实");
        }
        if (request.m_optActualSnapshot->m_strEpisodeId !=
            request.m_subject.m_strEpisodeId) {
            return fnFail(CollectionAttributionStageOutcome::kInvalid,
                          kCollectionAttributionStoreCodeInvalid,
                          "actual snapshot episode 与 subject 身份不一致");
        }
        if (request.m_subject.m_eKind ==
                CollectionAttributionSubjectKind::kRegisteredEpisodePin &&
            !request.m_subject.m_strSourceGroupId.empty() &&
            request.m_optActualSnapshot->m_strSourceGroupId !=
                request.m_subject.m_strSourceGroupId) {
            return fnFail(CollectionAttributionStageOutcome::kInvalid,
                          kCollectionAttributionStoreCodeInvalid,
                          "actual source group 与 registered episode pin 不一致");
        }
    } else if (request.m_optActualSnapshot.has_value()) {
        return fnFail(CollectionAttributionStageOutcome::kInvalid,
                      kCollectionAttributionStoreCodeInvalid,
                      "hold/no_credit 不接受 actual snapshot");
    }

    Json jsSubject = collectionAttributionSubjectJson(request.m_subject);
    Json jsReview = collectionAttributionReviewJson(request.m_review);
    Json jsEvent = {{"schema_version", 1},
                    {"kind", "collection_attribution_difference"},
                    {"project_id", request.m_strProjectId},
                    {"collection_task_id", request.m_strCollectionTaskId},
                    {"record_id", request.m_strRecordId},
                    {"episode_id", request.m_subject.m_strEpisodeId},
                    {"supersedes_record_id",
                     request.m_strSupersedesRecordId.empty()
                         ? Json(nullptr)
                         : Json(request.m_strSupersedesRecordId)},
                    {"content_sha256", strContentSha},
                    {"actor", request.m_strActor},
                    {"decided_at", request.m_strDecidedAt},
                    {"subject", std::move(jsSubject)},
                    {"review", std::move(jsReview)},
                    {"original_reported", request.m_jsOriginalReported},
                    {"actual",
                     request.m_optActualSnapshot.has_value()
                         ? detail::actualJson(*request.m_optActualSnapshot)
                         : Json(nullptr)}};
    Json jsCurrent = {{"schema_version", 1},
                      {"kind", "collection_attribution_current"},
                      {"project_id", request.m_strProjectId},
                      {"collection_task_id", request.m_strCollectionTaskId},
                      {"episode_id", request.m_subject.m_strEpisodeId},
                      {"record_id", request.m_strRecordId},
                      {"content_sha256", strContentSha},
                      {"actor", request.m_strActor},
                      {"decided_at", request.m_strDecidedAt}};

    const std::string strEventValue = canonicalJson(jsEvent);
    const std::string strCurrentValue = canonicalJson(jsCurrent);
    if (strEventValue.size() > kCollectionAttributionStoreMaxRecordBytes ||
        strCurrentValue.size() > kCollectionAttributionStoreMaxRecordBytes) {
        return fnFail(CollectionAttributionStageOutcome::kInvalid,
                      kCollectionAttributionStoreCodeRecordTooLarge,
                      "事件或 current pointer 超过大小上限");
    }

    vParentWrites.push_back(MetaState::rawPut(kCollectionAttributionStoreMetaCf,
                                              strEventKey, strEventValue));
    vParentWrites.push_back(MetaState::rawPut(kCollectionAttributionStoreMetaCf,
                                              strCurrentKey, strCurrentValue));

    CollectionAttributionStageResult result;
    result.m_eOutcome = CollectionAttributionStageOutcome::kStored;
    result.m_strCode = kCollectionAttributionStoreCodeStaged;
    result.m_strMessage = "staged event and current pointer";
    result.m_strRecordId = request.m_strRecordId;
    result.m_strContentSha256 = strContentSha;
    result.m_jsEvent = std::move(jsEvent);
    return result;
}

/**
 * @brief 只读、有界 listing；`m_strCursor` 为排他续扫键。
 *
 * 请求必须声明 1..200 的 limit、认证 issuer 和 authoritative state_version。
 * `m_strExpectedWatermark` 为调用方期望的上一页水位：首屏可为空；任何非空值与
 * authoritative 不一致即拒绝；cursor 续扫必须显式提供 expected。cursor 不签名，
 * project/task/expected watermark 都是独立的显式字段，调用方必须一起传递。
 *
 * 本 helper 只回显 authoritative watermark，**不声明**该页是跨读取的一致快照；
 * CT core 必须在同一 ReadIndex 读取 state_version 并在读取前后复核。
 */
inline CollectionAttributionListPage listCollectionAttributionEvents(
    CollectionAttributionReadState &readState,
    const CollectionAttributionListRequest &request) {
    CollectionAttributionListPage page;
    page.m_strAuthoritativeWatermark = request.m_strAuthoritativeWatermark;
    page.m_strIssuer = request.m_strIssuer;
    if (!detail::isListRequestShapeValid(request)) {
        page.m_strCode = kCollectionAttributionStoreCodeInvalid;
        page.m_strMessage = "listing 项目/任务/cursor/limit/watermark/issuer 不合法";
        return page;
    }
    if (request.m_strAuthoritativeWatermark.empty()) {
        page.m_strCode = kCollectionAttributionStoreCodeWatermarkMissing;
        page.m_strMessage = "缺少 authoritative state_version";
        return page;
    }
    if (!request.m_strExpectedWatermark.empty() &&
        request.m_strExpectedWatermark != request.m_strAuthoritativeWatermark) {
        page.m_strCode = kCollectionAttributionStoreCodeWatermarkMismatch;
        page.m_strMessage = "expected watermark 与 authoritative 不一致";
        return page;
    }
    if (!request.m_strCursor.empty() && request.m_strExpectedWatermark.empty()) {
        page.m_strCode = kCollectionAttributionStoreCodeWatermarkMissing;
        page.m_strMessage = "cursor 续扫缺少 expected watermark";
        return page;
    }
    const std::string strPrefix = collectionAttributionEventPrefix(
        request.m_strProjectId, request.m_strCollectionTaskId);
    const std::size_t nScanLimit = request.m_nLimit + 1;
    const CollectionAttributionReadPage raw = readState.scanPrefix(
        strPrefix, request.m_strCursor, nScanLimit,
        kCollectionAttributionStoreMaxScanBytes);
    if (!raw.m_bOk) {
        page.m_strCode = kCollectionAttributionStoreCodeStorageFailure;
        page.m_strMessage = "读取事件页失败";
        return page;
    }

    bool bHasMore = raw.m_bHasMore;
    std::string strLastKey;
    for (const CollectionAttributionReadEntry &entry : raw.m_vEntries) {
        if (entry.m_strKey.rfind(strPrefix, 0) != 0) {
            page.m_strCode = kCollectionAttributionStoreCodeInvalidStoredRecord;
            page.m_strMessage = "扫描结果含前缀外键";
            return page;
        }
        if (!request.m_strCursor.empty() && entry.m_strKey <= request.m_strCursor) {
            continue;
        }
        if (page.m_vEvents.size() >= request.m_nLimit) {
            bHasMore = true;
            break;
        }
        Json jsEvent;
        if (!detail::parseStoredJson(entry.m_strValue, jsEvent) ||
            !detail::isStoredEventListable(jsEvent, request.m_strProjectId,
                                           request.m_strCollectionTaskId)) {
            page.m_strCode = kCollectionAttributionStoreCodeInvalidStoredRecord;
            page.m_strMessage = "事件记录不是合法 difference event";
            return page;
        }
        page.m_vEvents.push_back(std::move(jsEvent));
        strLastKey = entry.m_strKey;
    }
    page.m_bOk = true;
    page.m_strCode = "ok";
    page.m_bHasMore = bHasMore;
    if (bHasMore) {
        page.m_strNextCursor = strLastKey.empty() ? request.m_strCursor : strLastKey;
    }
    return page;
}

// 生产适配器：直接使用现有 MetaState；实现见 collection_attribution_store.cpp。
CollectionAttributionStageResult stageCollectionAttributionDecision(
    MetaState &meta, const CollectionAttributionStageRequest &request,
    std::vector<MetaState::RawWrite> &vParentWrites);

CollectionAttributionListPage listCollectionAttributionEvents(
    MetaState &meta, const CollectionAttributionListRequest &request);

}  // namespace sp::engine
