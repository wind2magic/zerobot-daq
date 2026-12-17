/**
 * @file qc_worker_readiness_store.cpp
 * @brief QC Worker 就绪登记/心跳的严格编解码、只读快照读取与写集合构造。
 *
 * 不调用 applyBatch/putRaw，不读时钟、Blob、网络或配置；所有写入只作为
 * `MetaState::RawWrite` 返回给未来的授权 apply 批次。
 */

#include "engine/qc_worker_readiness_store.h"

#include <exception>
#include <initializer_list>
#include <limits>
#include <optional>
#include <utility>

#include "common/crypto.h"
#include "common/pathcheck.h"
#include "engine/keycodec.h"

namespace sp::engine {
namespace {

bool validId(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kQcWorkerReadinessMaxIdBytes ||
        !sp::isValidUtf8(strValue)) {
        return false;
    }
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F) return false;
    }
    return true;
}

bool validSessionDigest(const std::string &strValue) {
    return sp::isHexSha256(strValue);
}

void setMessage(std::string &strMessage, const char *szMessage) {
    strMessage = szMessage;
}

bool readString(const Json &jsObject, const char *szKey, std::string &strOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_string()) return false;
    strOut = iter->get<std::string>();
    return true;
}

bool readU64(const Json &jsObject, const char *szKey, std::uint64_t &u64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) return false;
    if (iter->is_number_unsigned()) {
        u64Out = iter->get<std::uint64_t>();
        return true;
    }
    if (iter->is_number_integer()) {
        const std::int64_t i64Value = iter->get<std::int64_t>();
        if (i64Value < 0) return false;
        u64Out = static_cast<std::uint64_t>(i64Value);
        return true;
    }
    return false;
}

bool readI64(const Json &jsObject, const char *szKey, std::int64_t &i64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) return false;
    if (iter->is_number_unsigned()) {
        const std::uint64_t u64Value = iter->get<std::uint64_t>();
        if (u64Value >
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        i64Out = static_cast<std::int64_t>(u64Value);
        return true;
    }
    if (iter->is_number_integer()) {
        i64Out = iter->get<std::int64_t>();
        return true;
    }
    return false;
}

bool readBool(const Json &jsObject, const char *szKey, bool &bOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_boolean()) return false;
    bOut = iter->get<bool>();
    return true;
}

bool readStringArray(const Json &jsObject, const char *szKey,
                     std::vector<std::string> &vOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_array()) return false;
    vOut.clear();
    for (const Json &jsItem : *iter) {
        if (!jsItem.is_string()) return false;
        vOut.push_back(jsItem.get<std::string>());
    }
    return true;
}

bool readObject(const Json &jsObject, const char *szKey, Json &jsOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_object()) return false;
    jsOut = *iter;
    return true;
}

bool hasExactKeys(const Json &jsObject, std::initializer_list<const char *> vAllowed) {
    if (!jsObject.is_object() || jsObject.size() != vAllowed.size()) return false;
    for (const auto &item : jsObject.items()) {
        bool bFound = false;
        for (const char *szKey : vAllowed) {
            if (item.key() == szKey) {
                bFound = true;
                break;
            }
        }
        if (!bFound) return false;
    }
    return true;
}

bool validateCapabilities(const Json &jsCapabilities, std::string &strMessage) {
    if (!jsCapabilities.is_object()) {
        setMessage(strMessage, "能力声明必须是对象");
        return false;
    }
    try {
        if (canonicalJson(jsCapabilities).size() >
            kQcWorkerReadinessStoreMaxCapabilityBytes) {
            setMessage(strMessage, "能力声明超过字节上限");
            return false;
        }
    } catch (const std::exception &) {
        setMessage(strMessage, "能力声明无法规范编码");
        return false;
    }
    return true;
}

bool validateEnrollmentRecord(const QcWorkerReadinessStoredEnrollment &record,
                              const std::string &strExpectedProjectId,
                              std::string &strMessage) {
    if (!validId(record.m_strProjectId)) {
        setMessage(strMessage, "登记项目 ID 非法");
        return false;
    }
    if (record.m_strProjectId != strExpectedProjectId) {
        setMessage(strMessage, "登记项目与期望不一致");
        return false;
    }
    if (record.m_u64Generation == 0) {
        setMessage(strMessage, "登记代次必须为正");
        return false;
    }
    if (!record.m_bEnabled && !record.m_vAccountIds.empty()) {
        setMessage(strMessage, "disabled 登记必须使用空账户列表");
        return false;
    }
    if (record.m_vAccountIds.size() > kQcWorkerReadinessStoreMaxEnrolledAccounts) {
        setMessage(strMessage, "登记账户超过上限");
        return false;
    }
    for (std::size_t nIndex = 0; nIndex < record.m_vAccountIds.size(); ++nIndex) {
        const std::string &strAccountId = record.m_vAccountIds[nIndex];
        if (!validId(strAccountId)) {
            setMessage(strMessage, "登记账户 ID 非法");
            return false;
        }
        for (std::size_t nPrevious = 0; nPrevious < nIndex; ++nPrevious) {
            if (record.m_vAccountIds[nPrevious] == strAccountId) {
                setMessage(strMessage, "登记账户重复");
                return false;
            }
        }
    }
    return true;
}

bool validateHeartbeatRecord(const QcWorkerReadinessStoredHeartbeat &record,
                             const std::string &strExpectedProjectId,
                             const std::string &strExpectedAccountId,
                             std::string &strMessage) {
    if (!validId(record.m_strProjectId) ||
        record.m_strProjectId != strExpectedProjectId) {
        setMessage(strMessage, "心跳项目非法或与期望不一致");
        return false;
    }
    if (!validId(record.m_strAccountId) ||
        record.m_strAccountId != strExpectedAccountId) {
        setMessage(strMessage, "心跳账户非法或与期望不一致");
        return false;
    }
    if (record.m_u64EnrollmentGeneration == 0) {
        setMessage(strMessage, "心跳登记代次必须为正");
        return false;
    }
    if (record.m_u64LeaderTerm == 0) {
        setMessage(strMessage, "心跳 Leader 任期必须为正");
        return false;
    }
    if (record.m_i64ObservedMonotonicMs <= 0) {
        setMessage(strMessage, "心跳观测时刻必须为正");
        return false;
    }
    if (record.m_i64CredentialExpiresWallMs <= 0) {
        setMessage(strMessage, "心跳凭据到期必须为正");
        return false;
    }
    if (!validSessionDigest(record.m_strSessionDigest)) {
        setMessage(strMessage, "心跳会话摘要必须是 64 位小写十六进制");
        return false;
    }
    return validateCapabilities(record.m_jsCapabilities, strMessage);
}

bool containsAccount(const QcWorkerReadinessStoredEnrollment &enrollment,
                     const std::string &strAccountId) {
    for (const std::string &strCandidate : enrollment.m_vAccountIds) {
        if (strCandidate == strAccountId) return true;
    }
    return false;
}

QcWorkerReadinessStoreStatus readEnrollmentPoint(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
    QcWorkerReadinessStoredEnrollment &enrollment, std::string &strMessage) {
    const std::string strKey = qcWorkerReadinessEnrollmentKey(strProjectId);
    if (strKey.empty()) {
        setMessage(strMessage, "项目 ID 非法");
        return QcWorkerReadinessStoreStatus::kInvalidRequest;
    }
    std::string strValue;
    const MetaStateReadSnapshot::LookupStatus lookup =
        snapshot.get(MetaState::cfMeta(), strKey, strValue);
    if (lookup == MetaStateReadSnapshot::LookupStatus::kError) {
        setMessage(strMessage, "读取登记失败");
        return QcWorkerReadinessStoreStatus::kReadError;
    }
    if (lookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        return QcWorkerReadinessStoreStatus::kAbsent;
    }
    if (!parseQcWorkerReadinessEnrollmentRecord(strValue, strProjectId, enrollment,
                                                strMessage)) {
        return QcWorkerReadinessStoreStatus::kCorrupt;
    }
    return QcWorkerReadinessStoreStatus::kOk;
}

QcWorkerReadinessStoreStatus readHeartbeatPoint(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
    const std::string &strAccountId, QcWorkerReadinessStoredHeartbeat &heartbeat,
    std::string &strMessage) {
    const std::string strKey =
        qcWorkerReadinessHeartbeatKey(strProjectId, strAccountId);
    if (strKey.empty()) {
        setMessage(strMessage, "项目或账户 ID 非法");
        return QcWorkerReadinessStoreStatus::kInvalidRequest;
    }
    std::string strValue;
    const MetaStateReadSnapshot::LookupStatus lookup =
        snapshot.get(MetaState::cfMeta(), strKey, strValue);
    if (lookup == MetaStateReadSnapshot::LookupStatus::kError) {
        setMessage(strMessage, "读取心跳失败");
        return QcWorkerReadinessStoreStatus::kReadError;
    }
    if (lookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        return QcWorkerReadinessStoreStatus::kAbsent;
    }
    if (!parseQcWorkerReadinessHeartbeatRecord(strValue, strProjectId, strAccountId,
                                               heartbeat, strMessage)) {
        return QcWorkerReadinessStoreStatus::kCorrupt;
    }
    return QcWorkerReadinessStoreStatus::kOk;
}

QcWorkerReadinessStoreStatus scanHeartbeats(
    const MetaStateReadSnapshot &snapshot,
    const QcWorkerReadinessStoredEnrollment &enrollment,
    std::vector<QcWorkerReadinessStoredHeartbeat> &vHeartbeats,
    std::string &strMessage) {
    const std::string strPrefix =
        qcWorkerReadinessHeartbeatPrefix(enrollment.m_strProjectId);
    if (strPrefix.empty()) {
        setMessage(strMessage, "项目 ID 非法");
        return QcWorkerReadinessStoreStatus::kInvalidRequest;
    }
    const MetaStateReadSnapshot::Page page =
        snapshot.scan(MetaState::cfMeta(), strPrefix, std::string(),
                     kQcWorkerReadinessStoreMaxEnrolledAccounts + 1);
    if (!page.m_bOk) {
        setMessage(strMessage, "扫描心跳失败");
        return QcWorkerReadinessStoreStatus::kReadError;
    }
    if (page.m_bTruncated ||
        page.m_vEntries.size() > kQcWorkerReadinessStoreMaxEnrolledAccounts) {
        setMessage(strMessage, "心跳行数超过登记上限");
        return QcWorkerReadinessStoreStatus::kCorrupt;
    }
    vHeartbeats.clear();
    vHeartbeats.reserve(page.m_vEntries.size());
    for (const MetaStateReadSnapshot::Entry &entry : page.m_vEntries) {
        if (entry.m_strValue.size() > kQcWorkerReadinessStoreMaxRecordBytes) {
            setMessage(strMessage, "心跳记录超过字节上限");
            return QcWorkerReadinessStoreStatus::kCorrupt;
        }
        if (entry.m_strKey.size() <= strPrefix.size() ||
            entry.m_strKey.compare(0, strPrefix.size(), strPrefix) != 0) {
            setMessage(strMessage, "心跳键前缀不符");
            return QcWorkerReadinessStoreStatus::kCorrupt;
        }
        const std::string strAccountSegment =
            entry.m_strKey.substr(strPrefix.size());
        const std::optional<std::string> optAccount =
            decodeSegment(strAccountSegment);
        if (!optAccount.has_value() ||
            strAccountSegment != encodeSegment(*optAccount)) {
            setMessage(strMessage, "心跳键账户段非法");
            return QcWorkerReadinessStoreStatus::kCorrupt;
        }
        QcWorkerReadinessStoredHeartbeat heartbeat;
        if (!parseQcWorkerReadinessHeartbeatRecord(
                entry.m_strValue, enrollment.m_strProjectId, *optAccount, heartbeat,
                strMessage)) {
            return QcWorkerReadinessStoreStatus::kCorrupt;
        }
        if (!containsAccount(enrollment, heartbeat.m_strAccountId)) {
            setMessage(strMessage, "心跳账户不在登记集合内");
            return QcWorkerReadinessStoreStatus::kCorrupt;
        }
        vHeartbeats.push_back(std::move(heartbeat));
    }
    return QcWorkerReadinessStoreStatus::kOk;
}

bool validateEnrollmentUpdateRequest(
    const QcWorkerReadinessEnrollmentUpdateRequest &request, std::string &strMessage) {
    if (!validId(request.m_strProjectId)) {
        setMessage(strMessage, "项目 ID 非法");
        return false;
    }
    if (request.m_u64NewGeneration == 0) {
        setMessage(strMessage, "新登记代次必须为正");
        return false;
    }
    if (!request.m_bEnabled && !request.m_vAccountIds.empty()) {
        setMessage(strMessage, "disabled 更新必须使用空账户列表");
        return false;
    }
    if (request.m_vAccountIds.size() > kQcWorkerReadinessStoreMaxEnrolledAccounts) {
        setMessage(strMessage, "登记账户超过上限");
        return false;
    }
    for (std::size_t nIndex = 0; nIndex < request.m_vAccountIds.size(); ++nIndex) {
        const std::string &strAccountId = request.m_vAccountIds[nIndex];
        if (!validId(strAccountId)) {
            setMessage(strMessage, "账户 ID 非法");
            return false;
        }
        for (std::size_t nPrevious = 0; nPrevious < nIndex; ++nPrevious) {
            if (request.m_vAccountIds[nPrevious] == strAccountId) {
                setMessage(strMessage, "账户重复");
                return false;
            }
        }
    }
    return true;
}

bool validateHeartbeatWriteRequest(
    const QcWorkerReadinessHeartbeatWriteRequest &request, std::string &strMessage) {
    if (!validId(request.m_strProjectId)) {
        setMessage(strMessage, "项目 ID 非法");
        return false;
    }
    if (!validId(request.m_strAccountId)) {
        setMessage(strMessage, "账户 ID 非法");
        return false;
    }
    if (request.m_u64EnrollmentGeneration == 0) {
        setMessage(strMessage, "登记代次必须为正");
        return false;
    }
    if (request.m_u64LeaderTerm == 0) {
        setMessage(strMessage, "Leader 任期必须为正");
        return false;
    }
    if (request.m_i64ObservedMonotonicMs <= 0) {
        setMessage(strMessage, "观测时刻必须为正");
        return false;
    }
    if (request.m_i64NowWallMs <= 0 ||
        request.m_i64CredentialExpiresWallMs <= request.m_i64NowWallMs) {
        setMessage(strMessage, "凭据到期必须是当前 wall-clock 之后的绝对时刻");
        return false;
    }
    if (!validSessionDigest(request.m_strSessionDigest)) {
        setMessage(strMessage, "会话摘要必须是 64 位小写十六进制");
        return false;
    }
    return validateCapabilities(request.m_jsCapabilities, strMessage);
}

}  // namespace

const char *qcWorkerReadinessStoreStatusCode(
    QcWorkerReadinessStoreStatus eStatus) {
    switch (eStatus) {
        case QcWorkerReadinessStoreStatus::kOk:
            return "ok";
        case QcWorkerReadinessStoreStatus::kAbsent:
            return "absent";
        case QcWorkerReadinessStoreStatus::kStored:
            return "stored";
        case QcWorkerReadinessStoreStatus::kReplayed:
            return "replayed";
        case QcWorkerReadinessStoreStatus::kInvalidRequest:
            return "invalid_request";
        case QcWorkerReadinessStoreStatus::kConflict:
            return "conflict";
        case QcWorkerReadinessStoreStatus::kRefreshTooSoon:
            return "refresh_too_soon";
        case QcWorkerReadinessStoreStatus::kNotEnrolled:
            return "not_enrolled";
        case QcWorkerReadinessStoreStatus::kDisabled:
            return "disabled";
        case QcWorkerReadinessStoreStatus::kGenerationMismatch:
            return "generation_mismatch";
        case QcWorkerReadinessStoreStatus::kCorrupt:
            return "corrupt";
        case QcWorkerReadinessStoreStatus::kReadError:
            return "read_error";
    }
    return "unknown";
}

std::string qcWorkerReadinessEnrollmentKey(const std::string &strProjectId) {
    if (!validId(strProjectId)) return std::string();
    return std::string(kQcWorkerReadinessStoreEnrollmentPrefix) +
           encodeSegment(strProjectId);
}

std::string qcWorkerReadinessHeartbeatPrefix(const std::string &strProjectId) {
    if (!validId(strProjectId)) return std::string();
    return std::string(kQcWorkerReadinessStoreHeartbeatPrefix) +
           encodeSegment(strProjectId) + "/";
}

std::string qcWorkerReadinessHeartbeatKey(const std::string &strProjectId,
                                          const std::string &strAccountId) {
    if (!validId(strProjectId) ||
        !validId(strAccountId)) {
        return std::string();
    }
    return qcWorkerReadinessHeartbeatPrefix(strProjectId) +
           encodeSegment(strAccountId);
}

std::string encodeQcWorkerReadinessEnrollmentRecord(
    const QcWorkerReadinessStoredEnrollment &record) {
    std::string strMessage;
    if (!validateEnrollmentRecord(record, record.m_strProjectId, strMessage)) {
        return std::string();
    }
    Json jsAccounts = Json::array();
    for (const std::string &strAccountId : record.m_vAccountIds) {
        jsAccounts.push_back(strAccountId);
    }
    const Json js = {
        {"schema", kQcWorkerReadinessStoreEnrollmentSchema},
        {"project_id", record.m_strProjectId},
        {"enabled", record.m_bEnabled},
        {"generation", record.m_u64Generation},
        {"accounts", std::move(jsAccounts)}};
    std::string strEncoded;
    try {
        strEncoded = canonicalJson(js);
    } catch (const std::exception &) {
        return std::string();
    }
    if (strEncoded.size() > kQcWorkerReadinessStoreMaxRecordBytes) return std::string();
    return strEncoded;
}

bool parseQcWorkerReadinessEnrollmentRecord(
    const std::string &strValue, const std::string &strExpectedProjectId,
    QcWorkerReadinessStoredEnrollment &record, std::string &strMessage) {
    record = QcWorkerReadinessStoredEnrollment{};
    if (strValue.empty() || strValue.size() > kQcWorkerReadinessStoreMaxRecordBytes) {
        setMessage(strMessage, "登记记录为空或超过字节上限");
        return false;
    }
    Json js;
    try {
        js = parseJsonStrict(strValue, "qc_worker_readiness_enrollment");
    } catch (const std::exception &) {
        setMessage(strMessage, "登记记录不是合法 JSON");
        return false;
    }
    if (!hasExactKeys(js, {"schema", "project_id", "enabled", "generation",
                           "accounts"})) {
        setMessage(strMessage, "登记记录字段不在白名单内");
        return false;
    }
    std::string strSchema;
    if (!readString(js, "schema", strSchema) ||
        strSchema != kQcWorkerReadinessStoreEnrollmentSchema) {
        setMessage(strMessage, "登记 schema 不符");
        return false;
    }
    if (!readString(js, "project_id", record.m_strProjectId) ||
        !readBool(js, "enabled", record.m_bEnabled) ||
        !readU64(js, "generation", record.m_u64Generation) ||
        !readStringArray(js, "accounts", record.m_vAccountIds)) {
        setMessage(strMessage, "登记字段缺失或类型不符");
        return false;
    }
    return validateEnrollmentRecord(record, strExpectedProjectId, strMessage);
}

std::string encodeQcWorkerReadinessHeartbeatRecord(
    const QcWorkerReadinessStoredHeartbeat &record) {
    std::string strMessage;
    if (!validateHeartbeatRecord(record, record.m_strProjectId,
                                 record.m_strAccountId, strMessage)) {
        return std::string();
    }
    const Json js = {
        {"schema", kQcWorkerReadinessStoreHeartbeatSchema},
        {"project_id", record.m_strProjectId},
        {"account_id", record.m_strAccountId},
        {"enrollment_generation", record.m_u64EnrollmentGeneration},
        {"leader_term", record.m_u64LeaderTerm},
        {"observed_monotonic_ms", record.m_i64ObservedMonotonicMs},
        {"credential_expires_wall_ms", record.m_i64CredentialExpiresWallMs},
        {"session_digest", record.m_strSessionDigest},
        {"capabilities", record.m_jsCapabilities}};
    std::string strEncoded;
    try {
        strEncoded = canonicalJson(js);
    } catch (const std::exception &) {
        return std::string();
    }
    if (strEncoded.size() > kQcWorkerReadinessStoreMaxRecordBytes) return std::string();
    return strEncoded;
}

bool parseQcWorkerReadinessHeartbeatRecord(
    const std::string &strValue, const std::string &strExpectedProjectId,
    const std::string &strExpectedAccountId,
    QcWorkerReadinessStoredHeartbeat &record, std::string &strMessage) {
    record = QcWorkerReadinessStoredHeartbeat{};
    if (strValue.empty() || strValue.size() > kQcWorkerReadinessStoreMaxRecordBytes) {
        setMessage(strMessage, "心跳记录为空或超过字节上限");
        return false;
    }
    Json js;
    try {
        js = parseJsonStrict(strValue, "qc_worker_readiness_heartbeat");
    } catch (const std::exception &) {
        setMessage(strMessage, "心跳记录不是合法 JSON");
        return false;
    }
    if (!hasExactKeys(js, {"schema", "project_id", "account_id",
                           "enrollment_generation", "leader_term",
                           "observed_monotonic_ms", "credential_expires_wall_ms",
                           "session_digest", "capabilities"})) {
        setMessage(strMessage, "心跳记录字段不在白名单内");
        return false;
    }
    std::string strSchema;
    if (!readString(js, "schema", strSchema) ||
        strSchema != kQcWorkerReadinessStoreHeartbeatSchema) {
        setMessage(strMessage, "心跳 schema 不符");
        return false;
    }
    if (!readString(js, "project_id", record.m_strProjectId) ||
        !readString(js, "account_id", record.m_strAccountId) ||
        !readU64(js, "enrollment_generation", record.m_u64EnrollmentGeneration) ||
        !readU64(js, "leader_term", record.m_u64LeaderTerm) ||
        !readI64(js, "observed_monotonic_ms", record.m_i64ObservedMonotonicMs) ||
        !readI64(js, "credential_expires_wall_ms",
                 record.m_i64CredentialExpiresWallMs) ||
        !readString(js, "session_digest", record.m_strSessionDigest) ||
        !readObject(js, "capabilities", record.m_jsCapabilities)) {
        setMessage(strMessage, "心跳字段缺失或类型不符");
        return false;
    }
    return validateHeartbeatRecord(record, strExpectedProjectId,
                                   strExpectedAccountId, strMessage);
}

QcWorkerReadinessStoreReadResult readQcWorkerReadinessStore(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId) {
    QcWorkerReadinessStoreReadResult result;
    if (!validId(strProjectId)) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kInvalidRequest;
        result.m_strMessage = "项目 ID 非法";
        return result;
    }
    if (!snapshot.valid()) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kReadError;
        result.m_strMessage = "读快照无效";
        return result;
    }
    const QcWorkerReadinessStoreStatus eEnrollment =
        readEnrollmentPoint(snapshot, strProjectId, result.m_sEnrollment,
                            result.m_strMessage);
    if (eEnrollment == QcWorkerReadinessStoreStatus::kOk) {
        const QcWorkerReadinessStoreStatus eHeartbeats =
            scanHeartbeats(snapshot, result.m_sEnrollment, result.m_vHeartbeats,
                           result.m_strMessage);
        if (eHeartbeats != QcWorkerReadinessStoreStatus::kOk) {
            result.m_eStatus = eHeartbeats;
            result.m_sEnrollment = QcWorkerReadinessStoredEnrollment{};
            result.m_vHeartbeats.clear();
            return result;
        }
        result.m_eStatus = QcWorkerReadinessStoreStatus::kOk;
        return result;
    }
    if (eEnrollment != QcWorkerReadinessStoreStatus::kAbsent) {
        result.m_eStatus = eEnrollment;
        result.m_sEnrollment = QcWorkerReadinessStoredEnrollment{};
        result.m_vHeartbeats.clear();
        return result;
    }

    // 登记不存在时仍要确认没有游离心跳行；有行即为损坏，不静默当作 absent。
    const std::string strPrefix = qcWorkerReadinessHeartbeatPrefix(strProjectId);
    const MetaStateReadSnapshot::Page page =
        snapshot.scan(MetaState::cfMeta(), strPrefix, std::string(),
                     kQcWorkerReadinessStoreMaxEnrolledAccounts + 1);
    if (!page.m_bOk) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kReadError;
        result.m_strMessage = "扫描心跳失败";
        return result;
    }
    if (!page.m_vEntries.empty() || page.m_bTruncated) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kCorrupt;
        result.m_strMessage = "登记不存在但存在心跳行";
        return result;
    }
    result.m_eStatus = QcWorkerReadinessStoreStatus::kAbsent;
    return result;
}

QcWorkerReadinessStoreWriteResult buildQcWorkerReadinessEnrollmentUpdate(
    const MetaStateReadSnapshot &snapshot,
    const QcWorkerReadinessEnrollmentUpdateRequest &request) {
    QcWorkerReadinessStoreWriteResult result;
    if (!validateEnrollmentUpdateRequest(request, result.m_strMessage)) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kInvalidRequest;
        return result;
    }
    const QcWorkerReadinessStoreReadResult current =
        readQcWorkerReadinessStore(snapshot, request.m_strProjectId);
    if (current.m_eStatus == QcWorkerReadinessStoreStatus::kReadError ||
        current.m_eStatus == QcWorkerReadinessStoreStatus::kCorrupt ||
        current.m_eStatus == QcWorkerReadinessStoreStatus::kInvalidRequest) {
        result.m_eStatus = current.m_eStatus;
        result.m_strMessage = current.m_strMessage;
        return result;
    }

    const bool bHasCurrent =
        current.m_eStatus == QcWorkerReadinessStoreStatus::kOk;
    const std::uint64_t u64CurrentGeneration =
        bHasCurrent ? current.m_sEnrollment.m_u64Generation : 0;
    if (bHasCurrent && current.m_sEnrollment.m_u64Generation ==
                          request.m_u64NewGeneration &&
        current.m_sEnrollment.m_bEnabled == request.m_bEnabled &&
        current.m_sEnrollment.m_vAccountIds == request.m_vAccountIds) {
        // 完全相同的目标状态：apply 重放不产生任何写。
        result.m_eStatus = QcWorkerReadinessStoreStatus::kReplayed;
        return result;
    }
    if (u64CurrentGeneration != request.m_u64ExpectedGeneration) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kConflict;
        result.m_strMessage = "登记代次 CAS 不匹配";
        return result;
    }
    if (request.m_u64NewGeneration <= u64CurrentGeneration) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kConflict;
        result.m_strMessage = "新登记代次必须严格前进";
        return result;
    }

    QcWorkerReadinessStoredEnrollment enrollment;
    enrollment.m_strProjectId = request.m_strProjectId;
    enrollment.m_bEnabled = request.m_bEnabled;
    enrollment.m_u64Generation = request.m_u64NewGeneration;
    enrollment.m_vAccountIds = request.m_vAccountIds;
    const std::string strEncoded =
        encodeQcWorkerReadinessEnrollmentRecord(enrollment);
    if (strEncoded.empty()) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kInvalidRequest;
        result.m_strMessage = "登记记录无法编码";
        return result;
    }
    result.m_vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        qcWorkerReadinessEnrollmentKey(request.m_strProjectId), strEncoded));
    // 代次前进后所有旧心跳行失效；删除数量受既有有界行数限制。
    for (const QcWorkerReadinessStoredHeartbeat &heartbeat : current.m_vHeartbeats) {
        const std::string strKey = qcWorkerReadinessHeartbeatKey(
            request.m_strProjectId, heartbeat.m_strAccountId);
        if (strKey.empty()) {
            result.m_eStatus = QcWorkerReadinessStoreStatus::kCorrupt;
            result.m_strMessage = "既有心跳账户键非法";
            result.m_vWrites.clear();
            return result;
        }
        result.m_vWrites.push_back(
            MetaState::rawDelete(MetaState::cfMeta(), strKey));
    }
    result.m_eStatus = QcWorkerReadinessStoreStatus::kStored;
    return result;
}

QcWorkerReadinessStoreWriteResult buildQcWorkerReadinessHeartbeatWrite(
    const MetaStateReadSnapshot &snapshot,
    const QcWorkerReadinessHeartbeatWriteRequest &request) {
    QcWorkerReadinessStoreWriteResult result;
    if (!validateHeartbeatWriteRequest(request, result.m_strMessage)) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kInvalidRequest;
        return result;
    }
    if (!snapshot.valid()) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kReadError;
        result.m_strMessage = "读快照无效";
        return result;
    }

    QcWorkerReadinessStoredEnrollment enrollment;
    const QcWorkerReadinessStoreStatus eEnrollment =
        readEnrollmentPoint(snapshot, request.m_strProjectId, enrollment,
                            result.m_strMessage);
    if (eEnrollment == QcWorkerReadinessStoreStatus::kAbsent) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kNotEnrolled;
        result.m_strMessage = "项目未登记";
        return result;
    }
    if (eEnrollment != QcWorkerReadinessStoreStatus::kOk) {
        result.m_eStatus = eEnrollment;
        return result;
    }
    if (!enrollment.m_bEnabled) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kDisabled;
        result.m_strMessage = "项目登记已停用";
        return result;
    }
    if (request.m_u64EnrollmentGeneration != enrollment.m_u64Generation) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kGenerationMismatch;
        result.m_strMessage = "心跳登记代次与当前登记不一致";
        return result;
    }
    if (!containsAccount(enrollment, request.m_strAccountId)) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kNotEnrolled;
        result.m_strMessage = "账户不在登记集合内";
        return result;
    }

    QcWorkerReadinessStoredHeartbeat heartbeat;
    heartbeat.m_strProjectId = request.m_strProjectId;
    heartbeat.m_strAccountId = request.m_strAccountId;
    heartbeat.m_u64EnrollmentGeneration = request.m_u64EnrollmentGeneration;
    heartbeat.m_u64LeaderTerm = request.m_u64LeaderTerm;
    heartbeat.m_i64ObservedMonotonicMs = request.m_i64ObservedMonotonicMs;
    heartbeat.m_i64CredentialExpiresWallMs = request.m_i64CredentialExpiresWallMs;
    heartbeat.m_strSessionDigest = request.m_strSessionDigest;
    heartbeat.m_jsCapabilities = request.m_jsCapabilities;
    const std::string strEncoded =
        encodeQcWorkerReadinessHeartbeatRecord(heartbeat);
    if (strEncoded.empty()) {
        result.m_eStatus = QcWorkerReadinessStoreStatus::kInvalidRequest;
        result.m_strMessage = "心跳记录无法编码";
        return result;
    }

    QcWorkerReadinessStoredHeartbeat existing;
    const QcWorkerReadinessStoreStatus eExisting = readHeartbeatPoint(
        snapshot, request.m_strProjectId, request.m_strAccountId, existing,
        result.m_strMessage);
    if (eExisting == QcWorkerReadinessStoreStatus::kReadError ||
        eExisting == QcWorkerReadinessStoreStatus::kCorrupt ||
        eExisting == QcWorkerReadinessStoreStatus::kInvalidRequest) {
        result.m_eStatus = eExisting;
        return result;
    }
    if (eExisting == QcWorkerReadinessStoreStatus::kOk) {
        if (existing.m_u64LeaderTerm > request.m_u64LeaderTerm) {
            result.m_eStatus = QcWorkerReadinessStoreStatus::kConflict;
            result.m_strMessage = "既有心跳任期超前";
            return result;
        }
        // 只有同代次、同任期的单调时刻来自同一 Leader，才可比较节奏/回退。
        if (existing.m_u64EnrollmentGeneration ==
                request.m_u64EnrollmentGeneration &&
            existing.m_u64LeaderTerm == request.m_u64LeaderTerm) {
            if (existing == heartbeat) {
                result.m_eStatus = QcWorkerReadinessStoreStatus::kReplayed;
                return result;
            }
            if (existing.m_i64ObservedMonotonicMs ==
                request.m_i64ObservedMonotonicMs) {
                result.m_eStatus = QcWorkerReadinessStoreStatus::kConflict;
                result.m_strMessage = "同观测时刻的心跳内容冲突";
                return result;
            }
            if (request.m_i64ObservedMonotonicMs <
                existing.m_i64ObservedMonotonicMs) {
                result.m_eStatus = QcWorkerReadinessStoreStatus::kConflict;
                result.m_strMessage = "心跳观测时刻回退";
                return result;
            }
            if (request.m_i64ObservedMonotonicMs -
                    existing.m_i64ObservedMonotonicMs <
                kQcWorkerReadinessStoreMinRefreshMs) {
                result.m_eStatus = QcWorkerReadinessStoreStatus::kRefreshTooSoon;
                result.m_strMessage = "心跳刷新间隔小于 30s";
                return result;
            }
        }
    }

    result.m_vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        qcWorkerReadinessHeartbeatKey(request.m_strProjectId,
                                      request.m_strAccountId),
        strEncoded));
    result.m_eStatus = QcWorkerReadinessStoreStatus::kStored;
    return result;
}

}  // namespace sp::engine
