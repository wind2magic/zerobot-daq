#pragma once

/**
 * @file feedback_reservation.h
 * @brief 线上反馈 FULL 原始 episode 的复制预留记录（cv=25/26）。
 *
 * 约束：
 *   - 预留索引由 `reserve_feedback_raw_v1` 在**同一个 apply** 内写入：包、草稿版本、
 *     预留记录与反向索引一批落盘，不存在"先分配后登记"的持久窗口。
 *   - 身份是 项目 + 稳定 episode 身份（robot/collection batch/attempt）+ raw SHA-256 + 字节数。
 *     同一身份不同字节是冲突；同身份同字节的重复摆渡复用首个包/版本、原始路径与发布意图。
 *   - 记录一旦写入，episode 身份、raw 摘要/大小、原始路径与 tags 不再改写；发布只允许把
 *     `state` 从 reserved 推进为 published 并补 manifest_digest/published_at。
 *   - 索引键用 episode 的 SHA-256，不把外部文本直接塞进 RocksDB 键；值只保存有界字段。
 *   - cv26 的旧包接管载荷在提交前和 apply 内复用同一份**不抛异常**解析：区分未携带与
 *     非法载荷，校验包 ID 形状、正整数版本与固定的小写十六进制 Manifest 摘要。cv25 历史
 *     日志仍按旧语义解释，仅把旧实现会抛 JSON 异常的窄类确定性转为 invalid_request。
 *   - 本文件只做纯解析/校验/编码，不读取状态机、时钟或网络。
 */

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <utility>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "common/pathcheck.h"
#include "common/textutil.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"

namespace sp {
namespace engine {
namespace feedback_reservation {

/** @brief 新预留命令的编码版本与完整接管校验边界（见 cmd::kStateConsistencyCommandVersion）。 */
inline constexpr uint64_t kCommandVersion = 26;
/** @brief 首次发布的历史命令版本：保持旧解释，只在窄类上确定性拒绝。 */
inline constexpr uint64_t kLegacyCommandVersion = 25;
/** @brief 预留命令 op 名；旧节点遇到高于自身最高 cv 的命令 fail-stop。 */
inline constexpr const char *kReserveOp = "reserve_feedback_raw_v1";
/** @brief episode 索引键前缀。 */
inline constexpr const char *kEpisodeKeyPrefix = "feedback-episode/";
/** @brief 包/版本到 episode 索引的反向键前缀（发布守卫按包查预留）。 */
inline constexpr const char *kPackageKeyPrefix = "feedback-package/";
/** @brief 稳定 episode_id 的最大 UTF-8 字节数（与血缘契约一致）。 */
inline constexpr size_t kMaxEpisodeIdBytes = 256;
inline constexpr size_t kMaxIdentityFieldBytes = 128;
inline constexpr size_t kMaxTransferIdBytes = 64;
inline constexpr size_t kMaxTagKeyBytes = 64;
inline constexpr size_t kMaxTagValueBytes = 256;
inline constexpr size_t kMaxTags = 16;
/** @brief 预留记录格式版本；与交换文件 schema_version 无关。 */
inline constexpr int kReservationSchemaVersion = 1;

/** @brief 唯一允许出现在反馈 raw 包 Manifest tags 里的标签键。 */
inline bool isAllowedFeedbackTagKey(const std::string &strKey) {
    return strKey == "kind" || strKey == "online_feedback_episode_id" ||
           strKey == "online_feedback_raw_sha256" || strKey == "transfer_id" ||
           strKey == "online_feedback_source_schema";
}

/**
 * @brief 物理 episode 的规范身份串：robot / collection batch / 数值 attempt。
 *
 * `feedback_bundle.py` 的 `attempt-(\\d+)` 同时接受 `attempt-3` 与 `attempt-000003`；
 * 二者是同一物理尝试。键必须用数值 attempt 的规范形式，不能把字面 episode_id 当身份，
 * 否则补齐前导零的别名会绕过同身份去重。
 */
inline std::string canonicalIdentity(const std::string &strRobotId,
                                     const std::string &strCollectionBatchId,
                                     int64_t i64AttemptIndex) {
    return strRobotId + "\x1f" + strCollectionBatchId + "\x1f" +
           std::to_string(i64AttemptIndex);
}

/** @brief 项目内 episode 预留索引键；规范身份只以摘要入键。 */
inline std::string episodeKey(const std::string &strProjectId,
                              const std::string &strRobotId,
                              const std::string &strCollectionBatchId,
                              int64_t i64AttemptIndex) {
    return std::string(kEpisodeKeyPrefix) + encodeSegment(strProjectId) + "/" +
           sha256Hex(canonicalIdentity(strRobotId, strCollectionBatchId, i64AttemptIndex));
}

/** @brief 包/版本到 episode 预留的反向索引键。 */
inline std::string packageKey(const std::string &strProjectId,
                              const std::string &strPackageId, uint64_t u64Version) {
    return std::string(kPackageKeyPrefix) + encodeSegment(strProjectId) + "/" +
           strPackageId + "/" + std::to_string(u64Version);
}

/** @brief 一条复制预留/已发布 pin。 */
struct Reservation {
    std::string m_strProjectId;
    std::string m_strEpisodeId;
    std::string m_strRobotId;
    std::string m_strCollectionBatchId;
    int64_t m_i64AttemptIndex = -1;
    std::string m_strRawSha256;
    uint64_t m_u64SizeBytes = 0;
    std::string m_strRawPath;
    std::string m_strTransferId;
    Json m_jsTags = Json::object();
    std::string m_strPackageId;
    uint64_t m_u64Version = 0;
    std::string m_strState;  // reserved / published
    std::string m_strManifestDigest;
    std::string m_strCreatedAt;
    std::string m_strPublishedAt;
};

/**
 * @brief 旧包接管载荷的解析结果。
 *
 * - kAbsent：命令未携带 adopt（或 cv25 历史语义下应忽略的载荷），保持既有分配/重放路径。
 * - kValid：已通过校验，字段可安全用于接管。
 * - kInvalid：载荷明确非法；调用方必须返回确定性 invalid_request，不得继续。
 */
enum class AdoptParse { kAbsent, kValid, kInvalid };

/** @brief 旧包接管载荷的三个显式字段。 */
struct AdoptRequest {
    std::string m_strPackageId;
    uint64_t m_u64Version = 0;
    std::string m_strManifestDigest;
};

/** @brief 真正的分配器生成的包 ID：16 字节随机数的 32 位小写十六进制。 */
inline bool isAllocatedPackageId(const std::string &strPackageId) {
    return isLowerHex(strPackageId, 32);
}

/**
 * @brief 解析并校验旧包接管载荷；**不抛 JSON 类型异常**。
 *
 * @param bStrict false = cv25 历史解释：非对象/空对象按"未携带 adopt"处理，字段提取与旧
 *        实现逐字节一致；唯一变化是旧实现会抛 `value<uint64_t>` 异常的 version 类型错误
 *        确定性返回 kInvalid，不再 halt 状态机。
 *        true = cv26：区分"未携带"和"非法"，并校验包 ID 形状、正整数版本与固定小写十六进制
 *        摘要；任何不一致都返回 kInvalid。
 * @param adopt [out] 仅 kValid 时有意义。
 * @param strError [out] 仅 kInvalid 时写入可读原因。
 * @param pbLegacyNarrowRejection [out] 仅 cv25 且命中旧实现会抛异常的 version 类型窄类时
 *        置 true；调用方据此把持久化解释水位抬到 26。其它 invalid_request 不置位。
 */
inline AdoptParse parseAdopt(const Json &jsCommand, bool bStrict, AdoptRequest &adopt,
                             std::string &strError,
                             bool *pbLegacyNarrowRejection = nullptr) {
    adopt = AdoptRequest{};
    strError.clear();
    if (pbLegacyNarrowRejection != nullptr) {
        *pbLegacyNarrowRejection = false;
    }
    if (!jsCommand.is_object()) {
        return AdoptParse::kAbsent;
    }
    const auto iterAdopt = jsCommand.find("adopt");
    if (iterAdopt == jsCommand.end()) {
        return AdoptParse::kAbsent;
    }
    const Json &jsAdopt = *iterAdopt;
    if (!jsAdopt.is_object()) {
        if (!bStrict) {
            // 旧实现的 `jsAdopt.is_object()` 判据：非对象载荷被忽略，继续分配/重放。
            return AdoptParse::kAbsent;
        }
        strError = "adopt 必须是对象";
        return AdoptParse::kInvalid;
    }
    if (jsAdopt.empty()) {
        if (!bStrict) {
            return AdoptParse::kAbsent;
        }
        strError = "adopt 不能为空对象";
        return AdoptParse::kInvalid;
    }

    const auto iterPackageId = jsAdopt.find("package_id");
    if (iterPackageId != jsAdopt.end() && iterPackageId->is_string()) {
        adopt.m_strPackageId = iterPackageId->get<std::string>();
    } else if (bStrict) {
        strError = "adopt.package_id 必须是字符串";
        return AdoptParse::kInvalid;
    }

    // cv26 不用 value<uint64_t>() 做隐式转换：负数、浮点、字符串、空值都不再抛异常。
    // cv25 必须复现旧解释：旧实现对数字（负整数回绕、浮点截断）不抛异常，只有非数字类型
    // （字符串/空值/布尔/数组/对象）会抛 type_error 并由 apply 转成 halt。
    const auto iterVersion = jsAdopt.find("version");
    if (iterVersion != jsAdopt.end()) {
        if (bStrict) {
            if (iterVersion->is_number_unsigned()) {
                adopt.m_u64Version = iterVersion->get<uint64_t>();
            } else if (iterVersion->is_number_integer()) {
                const int64_t i64Version = iterVersion->get<int64_t>();
                if (i64Version <= 0) {
                    strError = "adopt.version 必须是正整数";
                    return AdoptParse::kInvalid;
                }
                adopt.m_u64Version = static_cast<uint64_t>(i64Version);
            } else {
                strError = "adopt.version 必须是正整数";
                return AdoptParse::kInvalid;
            }
        } else {
            try {
                adopt.m_u64Version = iterVersion->get<uint64_t>();
            } catch (const Json::exception &) {
                // 只接 JSON 库自己的类型/范围异常：旧实现正是在这里抛异常并 halt；cv25 将
                // 这一窄类确定性转为 invalid_request，其它异常仍按原路径向上传递。
                if (pbLegacyNarrowRejection != nullptr) {
                    *pbLegacyNarrowRejection = true;
                }
                strError = "adopt.version 必须是数字";
                return AdoptParse::kInvalid;
            }
        }
    }

    const auto iterDigest = jsAdopt.find("manifest_digest");
    if (iterDigest != jsAdopt.end() && iterDigest->is_string()) {
        adopt.m_strManifestDigest = iterDigest->get<std::string>();
    } else if (bStrict) {
        strError = "adopt.manifest_digest 必须是字符串";
        return AdoptParse::kInvalid;
    }

    if (bStrict) {
        if (!isAllocatedPackageId(adopt.m_strPackageId)) {
            strError = "adopt.package_id 必须是 32 位小写十六进制";
            return AdoptParse::kInvalid;
        }
        if (adopt.m_u64Version == 0) {
            strError = "adopt.version 必须是正整数";
            return AdoptParse::kInvalid;
        }
        if (!isLowerHex(adopt.m_strManifestDigest, 64)) {
            strError = "adopt.manifest_digest 必须是 64 位小写十六进制";
            return AdoptParse::kInvalid;
        }
        return AdoptParse::kValid;
    }

    // cv25：保留旧完整性判据（空包/零版本返回 invalid_request，而不是当成未携带）。
    if (adopt.m_strPackageId.empty() || adopt.m_u64Version == 0) {
        strError = "接管载荷不完整";
        return AdoptParse::kInvalid;
    }
    return AdoptParse::kValid;
}

namespace detail {

inline bool boundedText(const Json &jsValue, const std::string &strField, size_t nMaxBytes,
                        bool bRequired, std::string &strOut, std::string &strError) {
    strOut.clear();
    if (!jsValue.contains(strField)) {
        if (bRequired) {
            strError = "缺少字段 " + strField;
            return false;
        }
        return true;
    }
    const Json &jsText = jsValue[strField];
    if (!jsText.is_string()) {
        strError = "字段 " + strField + " 必须是字符串";
        return false;
    }
    strOut = jsText.get<std::string>();
    if (strOut.empty()) {
        if (bRequired) {
            strError = "字段 " + strField + " 不能为空";
            return false;
        }
        return true;
    }
    if (strOut.size() > nMaxBytes) {
        strError = "字段 " + strField + " 超过长度上限";
        return false;
    }
    std::string strUtf8Error;
    if (!validUtf8(strOut, strUtf8Error)) {
        strError = "字段 " + strField + " 不是合法 UTF-8";
        return false;
    }
    return true;
}

inline bool isHdf5Path(const std::string &strPath) {
    std::string strLower = strPath;
    for (char &cChar : strLower) {
        if (cChar >= 'A' && cChar <= 'Z') {
            cChar = static_cast<char>(cChar - 'A' + 'a');
        }
    }
    return strLower.ends_with(".hdf5") || strLower.ends_with(".h5");
}

/**
 * @brief 校验 tags。
 *
 * - 预留请求只接受四个基础标签，来源侧车标签属于发布时可选内容，不能固化进预留意图；
 *   否则首个接收者带了元数据却在上传前退出，会把其他同 raw 接收者永久卡住。
 * - 发布 Manifest 校验时允许 `online_feedback_source_schema="1"`，但要求其与唯一辅助
 *   条目同时出现。
 */
inline bool validTags(const Json &jsTags, const Reservation &reservation,
                      std::string &strError, bool bAllowSourceSchema) {
    if (!jsTags.is_object()) {
        strError = "tags 必须是对象";
        return false;
    }
    if (jsTags.size() > kMaxTags) {
        strError = "tags 数量超过上限";
        return false;
    }
    for (auto iter = jsTags.begin(); iter != jsTags.end(); ++iter) {
        if (iter.key() == "online_feedback_source_schema") {
            if (!bAllowSourceSchema) {
                strError = "预留 tags 不能固化可选的来源侧车标记";
                return false;
            }
            if (!iter.value().is_string() ||
                iter.value().get<std::string>() != "1") {
                strError = "tags.online_feedback_source_schema 只接受 \"1\"";
                return false;
            }
            continue;
        }
        if (!isAllowedFeedbackTagKey(iter.key())) {
            strError = "tags 含未知键: " + iter.key();
            return false;
        }
        if (!iter.value().is_string()) {
            strError = "tags 的值必须是字符串: " + iter.key();
            return false;
        }
        if (iter.key().size() > kMaxTagKeyBytes ||
            iter.value().get<std::string>().size() > kMaxTagValueBytes) {
            strError = "tags 键或值超过长度上限: " + iter.key();
            return false;
        }
    }
    if (jsTags.value("kind", std::string()) != "online_feedback_raw") {
        strError = "tags.kind 必须是 online_feedback_raw";
        return false;
    }
    if (jsTags.value("online_feedback_episode_id", std::string()) !=
        reservation.m_strEpisodeId) {
        strError = "tags.online_feedback_episode_id 与预留身份不一致";
        return false;
    }
    if (jsTags.value("online_feedback_raw_sha256", std::string()) !=
        reservation.m_strRawSha256) {
        strError = "tags.online_feedback_raw_sha256 与预留摘要不一致";
        return false;
    }
    if (jsTags.value("transfer_id", std::string()) != reservation.m_strTransferId) {
        strError = "tags.transfer_id 与预留来源不一致";
        return false;
    }
    return true;
}

/** @brief 解析 `robot/batch/attempt-N`；N 允许前导零，返回数值 attempt。 */
inline bool parseEpisodeId(const std::string &strEpisodeId, std::string &strRobotId,
                           std::string &strCollectionBatchId, int64_t &i64Attempt) {
    const size_t nFirst = strEpisodeId.find('/');
    if (nFirst == std::string::npos) return false;
    const size_t nSecond = strEpisodeId.find('/', nFirst + 1);
    if (nSecond == std::string::npos ||
        strEpisodeId.find('/', nSecond + 1) != std::string::npos) {
        return false;
    }
    strRobotId = strEpisodeId.substr(0, nFirst);
    strCollectionBatchId = strEpisodeId.substr(nFirst + 1, nSecond - nFirst - 1);
    const std::string strSuffix = strEpisodeId.substr(nSecond + 1);
    if (strRobotId.empty() || strCollectionBatchId.empty() ||
        !strSuffix.starts_with("attempt-")) {
        return false;
    }
    const std::string strDigits = strSuffix.substr(std::strlen("attempt-"));
    if (strDigits.empty() || strDigits.size() > 18) return false;
    uint64_t u64Attempt = 0;
    for (char cChar : strDigits) {
        if (cChar < '0' || cChar > '9') return false;
        u64Attempt = u64Attempt * 10 + static_cast<uint64_t>(cChar - '0');
    }
    if (u64Attempt > static_cast<uint64_t>(INT64_MAX)) return false;
    i64Attempt = static_cast<int64_t>(u64Attempt);
    return true;
}

/** @brief 只承载预留意图的四个基础标签（不含可选来源侧车）。 */
inline Json baseTags(const Json &jsTags) {
    Json jsBase = Json::object();
    for (const char *szKey : {"kind", "online_feedback_episode_id",
                              "online_feedback_raw_sha256", "transfer_id"}) {
        if (jsTags.contains(szKey)) {
            jsBase[szKey] = jsTags[szKey];
        }
    }
    return jsBase;
}

}  // namespace detail

/**
 * @brief 解析并校验一条预留请求（HTTP body 或命令载荷的 `reservation`）。
 *
 * 只接受有界、语义自洽的字段；不从文件名、当前时钟或标签推断身份。
 */
inline bool parseReservation(const Json &jsRequest, Reservation &reservation,
                             std::string &strError) {
    reservation = Reservation{};
    strError.clear();
    if (!jsRequest.is_object()) {
        strError = "预留请求必须是对象";
        return false;
    }
    if (!detail::boundedText(jsRequest, "episode_id", kMaxEpisodeIdBytes, true,
                             reservation.m_strEpisodeId, strError)) {
        return false;
    }
    if (!detail::boundedText(jsRequest, "robot_id", kMaxIdentityFieldBytes, true,
                             reservation.m_strRobotId, strError) ||
        !detail::boundedText(jsRequest, "collection_batch_id",
                             kMaxIdentityFieldBytes, true,
                             reservation.m_strCollectionBatchId, strError)) {
        return false;
    }
    if (!jsRequest.contains("attempt_index") || !jsRequest["attempt_index"].is_number_integer() ||
        jsRequest["attempt_index"].get<int64_t>() < 0) {
        strError = "attempt_index 必须是非负整数";
        return false;
    }
    reservation.m_i64AttemptIndex = jsRequest["attempt_index"].get<int64_t>();
    std::string strParsedRobot;
    std::string strParsedBatch;
    int64_t i64ParsedAttempt = -1;
    if (!detail::parseEpisodeId(reservation.m_strEpisodeId, strParsedRobot,
                                strParsedBatch, i64ParsedAttempt)) {
        strError = "episode_id 必须由 robot_id/collection_batch_id/attempt-N 组成";
        return false;
    }
    if (strParsedRobot != reservation.m_strRobotId ||
        strParsedBatch != reservation.m_strCollectionBatchId ||
        i64ParsedAttempt != reservation.m_i64AttemptIndex) {
        strError = "episode_id 与 robot/batch/attempt 字段不一致";
        return false;
    }
    if (!detail::boundedText(jsRequest, "raw_sha256", 64, true,
                             reservation.m_strRawSha256, strError)) {
        return false;
    }
    if (!isLowerHex(reservation.m_strRawSha256, 64)) {
        strError = "raw_sha256 必须是 64 位小写十六进制";
        return false;
    }
    if (!jsRequest.contains("size_bytes") || !jsRequest["size_bytes"].is_number_unsigned() ||
        jsRequest["size_bytes"].get<uint64_t>() == 0) {
        strError = "size_bytes 必须是正整数";
        return false;
    }
    reservation.m_u64SizeBytes = jsRequest["size_bytes"].get<uint64_t>();
    if (!detail::boundedText(jsRequest, "raw_path", 1024, true,
                             reservation.m_strRawPath, strError)) {
        return false;
    }
    try {
        validateManifestPath(reservation.m_strRawPath);
    } catch (const std::exception &) {
        strError = "raw_path 不是安全的相对路径";
        return false;
    }
    if (!detail::isHdf5Path(reservation.m_strRawPath)) {
        strError = "raw_path 必须是 .h5/.hdf5";
        return false;
    }
    if (!detail::boundedText(jsRequest, "transfer_id", kMaxTransferIdBytes, true,
                             reservation.m_strTransferId, strError)) {
        return false;
    }
    for (char cChar : reservation.m_strTransferId) {
        const bool bOk = (cChar >= '0' && cChar <= '9') ||
                         (cChar >= 'A' && cChar <= 'Z') ||
                         (cChar >= 'a' && cChar <= 'z') || cChar == '_' || cChar == '-';
        if (!bOk) {
            strError = "transfer_id 含非法字符";
            return false;
        }
    }
    if (!jsRequest.contains("tags")) {
        strError = "缺少 tags";
        return false;
    }
    if (!detail::validTags(jsRequest["tags"], reservation, strError, false)) {
        return false;
    }
    // 预留意图固定为四个基础标签；来源侧车是发布时的可选内容，不进入不可变意图。
    reservation.m_jsTags = detail::baseTags(jsRequest["tags"]);
    return true;
}

/** @brief 序列化预留记录；字段顺序固定，便于快照/测试逐字节比较。 */
inline Json reservationToJson(const Reservation &reservation) {
    return Json{{"schema_version", kReservationSchemaVersion},
                {"project_id", reservation.m_strProjectId},
                {"episode_id", reservation.m_strEpisodeId},
                {"robot_id", reservation.m_strRobotId},
                {"collection_batch_id", reservation.m_strCollectionBatchId},
                {"attempt_index", reservation.m_i64AttemptIndex},
                {"raw_sha256", reservation.m_strRawSha256},
                {"size_bytes", reservation.m_u64SizeBytes},
                {"raw_path", reservation.m_strRawPath},
                {"transfer_id", reservation.m_strTransferId},
                {"tags", reservation.m_jsTags},
                {"package_id", reservation.m_strPackageId},
                {"version", reservation.m_u64Version},
                {"state", reservation.m_strState},
                {"manifest_digest", reservation.m_strManifestDigest},
                {"created_at", reservation.m_strCreatedAt},
                {"published_at", reservation.m_strPublishedAt}};
}

/** @brief 解析状态机里的预留记录；坏记录 fail-closed。 */
inline bool reservationFromJson(const std::string &strJson, Reservation &reservation,
                                std::string &strError) {
    reservation = Reservation{};
    strError.clear();
    Json jsRecord;
    try {
        jsRecord = parseJsonStrict(strJson, "反馈预留记录");
    } catch (const std::exception &) {
        strError = "反馈预留记录不可解析";
        return false;
    }
    if (!jsRecord.is_object()) {
        strError = "反馈预留记录必须是对象";
        return false;
    }
    if (jsRecord.value("schema_version", 0) != kReservationSchemaVersion) {
        strError = "反馈预留记录版本未知";
        return false;
    }
    // 复用请求校验的字段规则，但记录里的状态/包/摘要由服务端写入。
    Json jsRequest = jsRecord;
    if (!parseReservation(jsRequest, reservation, strError)) {
        return false;
    }
    reservation.m_strProjectId = jsRecord.value("project_id", std::string());
    if (reservation.m_strProjectId.empty()) {
        strError = "反馈预留记录缺少项目";
        return false;
    }
    reservation.m_strPackageId = jsRecord.value("package_id", std::string());
    reservation.m_u64Version = jsRecord.value("version", uint64_t{0});
    reservation.m_strState = jsRecord.value("state", std::string());
    reservation.m_strManifestDigest = jsRecord.value("manifest_digest", std::string());
    reservation.m_strCreatedAt = jsRecord.value("created_at", std::string());
    reservation.m_strPublishedAt = jsRecord.value("published_at", std::string());
    if (reservation.m_strPackageId.empty() || reservation.m_u64Version == 0 ||
        (reservation.m_strState != "reserved" && reservation.m_strState != "published")) {
        strError = "反馈预留记录缺少有效包/版本/状态";
        return false;
    }
    if (reservation.m_strState == "published" &&
        !isLowerHex(reservation.m_strManifestDigest, 64)) {
        strError = "已发布预留记录缺少有效 manifest_digest";
        return false;
    }
    return true;
}

/** @brief 同身份的重复请求是否可复用首个预留（只比较身份与原始字节）。 */
inline bool sameReservationIdentity(const Reservation &reservation,
                                    const Reservation &request) {
    // episode_id 字面量允许 `attempt-3` / `attempt-000003` 别名；物理身份只比规范字段。
    // project 必须相同，raw 字节与大小必须相同。
    return reservation.m_strProjectId == request.m_strProjectId &&
           reservation.m_strRobotId == request.m_strRobotId &&
           reservation.m_strCollectionBatchId == request.m_strCollectionBatchId &&
           reservation.m_i64AttemptIndex == request.m_i64AttemptIndex &&
           reservation.m_strRawSha256 == request.m_strRawSha256 &&
           reservation.m_u64SizeBytes == request.m_u64SizeBytes;
}

/**
 * @brief 发布审批结果。
 *
 * - m_bPresent=false：普通包，保持既有发布语义。
 * - m_bOk=false：预留目标与当前 Manifest/Blob 不一致，发布必须拒绝（code/message 非空）。
 */
struct PublicationCheck {
    bool m_bPresent = false;
    bool m_bOk = true;
    std::string m_strCode;
    std::string m_strMessage;
    Reservation m_reservation;
};

/**
 * @brief 在 apply 内核对预留目标的发布意图。
 *
 * 只在状态机当前版本上校验：包/版本必须等于预留目标；Manifest 恰好一个 raw HDF5，
 * 路径、摘要、字节数与 tags 必须等于预留的首个发布意图。任何不一致都拒绝，不信任
 * HTTP 请求里的提示。
 */
PublicationCheck checkPublication(MetaState &meta, const std::string &strProjectId,
                                  const std::string &strPackageId, uint64_t u64Version,
                                  const VersionStore &version);

/**
 * @brief 在已通过 checkPublication 的发布里生成预留 pin 的落盘写。
 *
 * 返回 false 表示预留记录不可解析（已由 checkPublication 拒绝），调用方不得静默忽略。
 */
bool buildPublishedReservationWrites(MetaState &meta, const Reservation &reservation,
                                     const std::string &strManifestDigest,
                                     const std::string &strPublishedAt,
                                     std::vector<MetaState::RawWrite> &vWrites,
                                     Json &jsPin);

/**
 * @brief 预留目标的 Manifest 是否只包含首个发布意图。
 *
 * 供 Leader 的 setManifest 与 apply 侧共用；任何未知标签、不同 raw 路径/摘要/大小都
 * 返回 false 并写 strError。
 */
bool manifestMatchesReservationIntent(MetaState &meta, const std::string &strProjectId,
                                      const Json &jsManifest,
                                      const Reservation &reservation, std::string &strError);

/**
 * @brief apply 内的确定性授权回调（project, user, session_digest, permission, now_ms）。
 *
 * 由 `engine_apply.cpp` 以 `DistributedEngine::workflowActorAllowed` 绑定；即使集群没有
 * 启用 workflow/project_permissions 可选开关，预留命令也按当前会话/用户/项目实时复核，
 * 不把裸会话令牌写进命令。
 */
using AuthorizeFn = std::function<bool(const std::string &, const std::string &,
                                       const std::string &, const std::string &, int64_t)>;

/**
 * @brief 预留命令（cv=25/26）的 apply 入口；见引擎实现。
 *
 * @param pbLegacyNarrowRejection 非空时回传：本次是 cv25 历史 parser 识别的窄类（旧实现
 *        会抛 JSON 异常）确定性拒绝，且此前没有发生任何业务写。调用方据此在确认 applied
 *        之前把 pending 解释水位抬到 cv26；公开响应仍是普通 invalid_request。
 */
std::string applyReserveCommand(MetaState &meta, const Json &jsCmd,
                                const AuthorizeFn &fnAuthorize,
                                bool *pbLegacyNarrowRejection = nullptr);

}  // namespace feedback_reservation
}  // namespace engine
}  // namespace sp
