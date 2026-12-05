/**
 * @file ai_worker_credential.cpp
 * @brief AI Worker 专用凭据的严格编解码、纯复核与只读 MetaState 解析。
 *
 * 不生成明文令牌、不读取 Web 会话作为替代身份、不访问网络/模型/时钟、不提交命令。
 */

#include "engine/ai_worker_credential.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "common/jsonutil.h"
#include "common/permissions.h"
#include "engine/ai_config.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/webrecord.h"

namespace sp::engine {
namespace ai {
namespace {

bool isLowerHex(std::string_view vText, std::size_t nLength) {
    if (vText.size() != nLength) return false;
    for (char chValue : vText) {
        const bool bDigit = chValue >= '0' && chValue <= '9';
        const bool bLower = chValue >= 'a' && chValue <= 'f';
        if (!bDigit && !bLower) return false;
    }
    return true;
}

bool isBoundedField(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kAiWorkerCredentialFieldMaxBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x21 || byValue > 0x7E || byValue == '/') return false;
    }
    return true;
}

bool isRegistrationId(const std::string &strValue) {
    return isLowerHex(strValue, kAiWorkerCredentialIdHex);
}

bool isCanonicalGeneration(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kAiWorkerCredentialGenerationMaxDigits) {
        return false;
    }
    if (strValue.front() == '0') return false;
    for (char chValue : strValue) {
        if (chValue < '0' || chValue > '9') return false;
    }
    std::uint64_t u64Value = 0;
    const auto result =
        std::from_chars(strValue.data(), strValue.data() + strValue.size(), u64Value);
    return result.ec == std::errc() &&
           result.ptr == strValue.data() + strValue.size() && u64Value > 0;
}

bool readString(const Json &jsObject, const char *szKey, std::string &strOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_string()) return false;
    strOut = iter->get<std::string>();
    return true;
}

bool readInt64(const Json &jsObject, const char *szKey, std::int64_t &i64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) return false;
    // 先处理无符号，避免超范围 unsigned 被 get<int64_t>() 抛出；再处理有符号。
    if (iter->is_number_unsigned()) {
        const std::uint64_t u64Value = iter->get<std::uint64_t>();
        if (u64Value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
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

void setMessage(std::string &strMessage, const char *szMessage) {
    strMessage = szMessage;
}

}  // namespace

bool isAiWorkerCredentialDigest(std::string_view vText) {
    return isLowerHex(vText, kAiWorkerCredentialDigestHex);
}

bool isCanonicalAiWorkerCredentialGeneration(const std::string &strValue) {
    return isCanonicalGeneration(strValue);
}

std::string aiWorkerCredentialKey(const std::string &strSessionDigest) {
    if (!isAiWorkerCredentialDigest(strSessionDigest)) return std::string();
    return std::string(kAiWorkerCredentialPrefix) + strSessionDigest;
}

bool validateAiWorkerCredentialRecord(const AiWorkerCredentialRecord &record,
                                      const std::string &strExpectedSessionDigest,
                                      std::string &strMessage) {
    if (record.m_strSessionKind != kAiWorkerDedicatedSessionKind) {
        setMessage(strMessage, "会话身份必须是专用 ai_worker");
        return false;
    }
    if (record.m_strScope != kAiWorkerCredentialScope) {
        setMessage(strMessage, "作用域必须是 ai.execute");
        return false;
    }
    if (!isAiWorkerCredentialDigest(record.m_strSessionDigest)) {
        setMessage(strMessage, "会话摘要必须是 64 位小写十六进制");
        return false;
    }
    if (record.m_strSessionDigest != strExpectedSessionDigest) {
        setMessage(strMessage, "记录摘要与键/期望摘要不一致");
        return false;
    }
    if (!isBoundedField(record.m_strUserId) || !isBoundedField(record.m_strProjectId)) {
        setMessage(strMessage, "用户/项目字段为空、超长或含非法字符");
        return false;
    }
    if (!isRegistrationId(record.m_strWorkerRegistrationId)) {
        setMessage(strMessage, "Worker 登记 ID 必须是 32 位小写十六进制");
        return false;
    }
    if (!isCanonicalGeneration(record.m_strCredentialGeneration)) {
        setMessage(strMessage, "generation 必须是正的规范十进制");
        return false;
    }
    if (record.m_i64IssuedAtMs <= 0 || record.m_i64ExpiresAtMs <= record.m_i64IssuedAtMs) {
        setMessage(strMessage, "签发/到期时间非法");
        return false;
    }
    if (record.m_bRevoked) {
        if (!record.m_bHasRevokedAtMs || record.m_i64RevokedAtMs <= 0) {
            setMessage(strMessage, "已撤销记录必须有正的撤销时间");
            return false;
        }
    } else if (record.m_bHasRevokedAtMs) {
        setMessage(strMessage, "未撤销记录不得携带撤销时间");
        return false;
    }
    return true;
}

bool parseAiWorkerCredentialRecord(const std::string &strValue,
                                   const std::string &strExpectedSessionDigest,
                                   AiWorkerCredentialRecord &record,
                                   std::string &strMessage) {
    record = AiWorkerCredentialRecord{};
    if (strValue.empty() || strValue.size() > kAiWorkerCredentialMaxRecordBytes) {
        setMessage(strMessage, "记录为空或超过字节上限");
        return false;
    }
    Json js;
    try {
        js = parseJsonStrict(strValue, "ai_worker_credential");
    } catch (const std::exception &) {
        setMessage(strMessage, "记录不是合法 JSON");
        return false;
    }
    if (!hasExactKeys(js, {"schema", "session_kind", "session_digest", "user_id",
                           "project_id", "worker_registration_id",
                           "credential_generation", "scope", "issued_at_ms",
                           "expires_at_ms", "revoked", "revoked_at_ms"})) {
        setMessage(strMessage, "记录字段不在白名单内");
        return false;
    }
    std::string strSchema;
    if (!readString(js, "schema", strSchema) ||
        strSchema != kAiWorkerCredentialSchema) {
        setMessage(strMessage, "schema 不符");
        return false;
    }
    if (!readString(js, "session_kind", record.m_strSessionKind) ||
        !readString(js, "session_digest", record.m_strSessionDigest) ||
        !readString(js, "user_id", record.m_strUserId) ||
        !readString(js, "project_id", record.m_strProjectId) ||
        !readString(js, "worker_registration_id", record.m_strWorkerRegistrationId) ||
        !readString(js, "credential_generation", record.m_strCredentialGeneration) ||
        !readString(js, "scope", record.m_strScope) ||
        !readInt64(js, "issued_at_ms", record.m_i64IssuedAtMs) ||
        !readInt64(js, "expires_at_ms", record.m_i64ExpiresAtMs) ||
        !readBool(js, "revoked", record.m_bRevoked)) {
        setMessage(strMessage, "记录字段缺失或类型不符");
        return false;
    }
    const auto iterRevokedAt = js.find("revoked_at_ms");
    if (iterRevokedAt == js.end()) {
        setMessage(strMessage, "缺少 revoked_at_ms");
        return false;
    }
    if (record.m_bRevoked) {
        std::int64_t i64RevokedAtMs = 0;
        if (!iterRevokedAt->is_number_integer() ||
            !readInt64(js, "revoked_at_ms", i64RevokedAtMs)) {
            setMessage(strMessage, "已撤销记录必须有整数 revoked_at_ms");
            return false;
        }
        record.m_bHasRevokedAtMs = true;
        record.m_i64RevokedAtMs = i64RevokedAtMs;
    } else {
        if (!iterRevokedAt->is_null()) {
            setMessage(strMessage, "未撤销记录的 revoked_at_ms 必须为 null");
            return false;
        }
        record.m_bHasRevokedAtMs = false;
        record.m_i64RevokedAtMs = 0;
    }
    return validateAiWorkerCredentialRecord(record, strExpectedSessionDigest, strMessage);
}

std::string encodeAiWorkerCredentialRecord(const AiWorkerCredentialRecord &record) {
    std::string strMessage;
    if (!validateAiWorkerCredentialRecord(record, record.m_strSessionDigest, strMessage)) {
        return std::string();
    }
    const Json js = {
        {"schema", kAiWorkerCredentialSchema},
        {"session_kind", record.m_strSessionKind},
        {"session_digest", record.m_strSessionDigest},
        {"user_id", record.m_strUserId},
        {"project_id", record.m_strProjectId},
        {"worker_registration_id", record.m_strWorkerRegistrationId},
        {"credential_generation", record.m_strCredentialGeneration},
        {"scope", record.m_strScope},
        {"issued_at_ms", record.m_i64IssuedAtMs},
        {"expires_at_ms", record.m_i64ExpiresAtMs},
        {"revoked", record.m_bRevoked},
        {"revoked_at_ms",
         record.m_bHasRevokedAtMs ? Json(record.m_i64RevokedAtMs) : Json(nullptr)}};
    return canonicalJson(js);
}

AiWorkerCredentialCheck recheckAiWorkerCredential(
    const AiWorkerCredentialRecord &record,
    const std::string &strExpectedSessionDigest,
    const AiWorkerCredentialAccountSnapshot &account,
    const AiWorkerCredentialRegistrationSnapshot &registration,
    std::int64_t i64NowMs) {
    AiWorkerCredentialCheck check;
    std::string strMessage;
    if (!validateAiWorkerCredentialRecord(record, strExpectedSessionDigest, strMessage)) {
        check.m_strCode = kAiWorkerCredentialCodeCorrupt;
        check.m_strMessage = strMessage;
        return check;
    }
    if (i64NowMs <= 0) {
        check.m_strCode = kAiWorkerCredentialCodeContextInvalid;
        check.m_strMessage = "缺少可信服务端时间";
        return check;
    }
    if (record.m_bRevoked) {
        check.m_strCode = kAiWorkerCredentialCodeRevoked;
        check.m_strMessage = "凭据已撤销";
        return check;
    }
    if (record.m_i64ExpiresAtMs <= i64NowMs) {
        check.m_strCode = kAiWorkerCredentialCodeExpired;
        check.m_strMessage = "凭据已过期";
        return check;
    }
    if (!account.m_bFound) {
        check.m_strCode = kAiWorkerCredentialCodeAccountMissing;
        check.m_strMessage = "账户不存在";
        return check;
    }
    if (account.m_bDisabled) {
        check.m_strCode = kAiWorkerCredentialCodeAccountDisabled;
        check.m_strMessage = "账户已禁用";
        return check;
    }
    if (account.m_bAdmin) {
        check.m_strCode = kAiWorkerCredentialCodeAccountAdmin;
        check.m_strMessage = "专用凭据不允许管理员账户";
        return check;
    }
    if (account.m_strUserId != record.m_strUserId) {
        check.m_strCode = kAiWorkerCredentialCodeAccountMismatch;
        check.m_strMessage = "账户与凭据固定用户不一致";
        return check;
    }
    if (!account.m_bHasProjectGrant || !account.m_bCanConvert) {
        check.m_strCode = kAiWorkerCredentialCodePermissionMissing;
        check.m_strMessage = "账户缺少项目 data.convert";
        return check;
    }
    if (!registration.m_bFound) {
        check.m_strCode = kAiWorkerCredentialCodeRegistrationMissing;
        check.m_strMessage = "Worker 登记不存在";
        return check;
    }
    if (!registration.m_bEnabled) {
        check.m_strCode = kAiWorkerCredentialCodeRegistrationDisabled;
        check.m_strMessage = "Worker 登记已停用";
        return check;
    }
    if (registration.m_strId != record.m_strWorkerRegistrationId ||
        registration.m_strUserId != record.m_strUserId ||
        registration.m_strProjectId != record.m_strProjectId) {
        check.m_strCode = kAiWorkerCredentialCodeRegistrationMismatch;
        check.m_strMessage = "Worker 登记身份/项目与凭据不一致";
        return check;
    }
    if (registration.m_u64Revision == 0 ||
        std::to_string(registration.m_u64Revision) !=
            record.m_strCredentialGeneration) {
        check.m_strCode = kAiWorkerCredentialCodeGenerationMismatch;
        check.m_strMessage = "凭据 generation 与登记当前 revision 不一致";
        return check;
    }
    check.m_bValid = true;
    check.m_strCode = kAiWorkerCredentialCodeValid;
    return check;
}

AiWorkerCredentialResolution resolveAiWorkerCredential(MetaState &meta,
                                                      const std::string &strSessionDigest,
                                                      std::int64_t i64NowMs) {
    AiWorkerCredentialResolution resolution;
    resolution.m_eStatus = AiWorkerCredentialStatus::kAbsent;
    resolution.m_strCode = kAiWorkerCredentialCodeAbsent;
    if (!isAiWorkerCredentialDigest(strSessionDigest)) {
        resolution.m_eStatus = AiWorkerCredentialStatus::kDenied;
        resolution.m_strCode = kAiWorkerCredentialCodeInvalidDigest;
        resolution.m_strMessage = "会话摘要不是 64 位小写十六进制";
        return resolution;
    }
    // 元数据读取失败必须失败关闭：这里没有“读不到 = 不存在”的回退语义。
    try {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(),
                                        aiWorkerCredentialKey(strSessionDigest));
    if (!optRaw.has_value()) {
        return resolution;
    }
    // 从这里开始是“已识别键”：任何失败都属于 denied，绝不能回落为 absent。
    AiWorkerCredentialRecord record;
    std::string strMessage;
    if (!parseAiWorkerCredentialRecord(*optRaw, strSessionDigest, record, strMessage)) {
        resolution.m_eStatus = AiWorkerCredentialStatus::kDenied;
        resolution.m_strCode =
            (isAiWorkerCredentialDigest(record.m_strSessionDigest) &&
             record.m_strSessionDigest != strSessionDigest)
                ? kAiWorkerCredentialCodeDigestMismatch
                : kAiWorkerCredentialCodeCorrupt;
        resolution.m_strMessage = strMessage;
        return resolution;
    }

    AiWorkerCredentialAccountSnapshot account;
    const auto optUserRaw =
        meta.getGeneric(MetaState::cfMeta(), keyUser(record.m_strUserId));
    if (optUserRaw.has_value()) {
        const auto optUser = decodeWebUser(*optUserRaw);
        if (!optUser.has_value()) {
            resolution.m_eStatus = AiWorkerCredentialStatus::kDenied;
            resolution.m_strCode = kAiWorkerCredentialCodeAccountCorrupt;
            resolution.m_strMessage = "账户记录不可解析";
            return resolution;
        }
        if (optUser->m_strUserId != record.m_strUserId) {
            resolution.m_eStatus = AiWorkerCredentialStatus::kDenied;
            resolution.m_strCode = kAiWorkerCredentialCodeAccountMismatch;
            resolution.m_strMessage = "账户记录 ID 与凭据不一致";
            return resolution;
        }
        account.m_bFound = true;
        account.m_strUserId = optUser->m_strUserId;
        account.m_bDisabled = optUser->m_bDisabled;
        account.m_bAdmin = optUser->m_bAdmin;
    }
    const auto optGrantRaw = meta.getGeneric(
        MetaState::cfMeta(), keyUserProject(record.m_strUserId, record.m_strProjectId));
    if (optGrantRaw.has_value()) {
        const auto optGrant = decodeUserProject(*optGrantRaw);
        if (!optGrant.has_value()) {
            resolution.m_eStatus = AiWorkerCredentialStatus::kDenied;
            resolution.m_strCode = kAiWorkerCredentialCodeAccountCorrupt;
            resolution.m_strMessage = "项目授权记录不可解析";
            return resolution;
        }
        if (optGrant->m_strUserId != record.m_strUserId ||
            optGrant->m_strProjectId != record.m_strProjectId) {
            resolution.m_eStatus = AiWorkerCredentialStatus::kDenied;
            resolution.m_strCode = kAiWorkerCredentialCodeAccountMismatch;
            resolution.m_strMessage = "项目授权记录身份与凭据不一致";
            return resolution;
        }
        account.m_bHasProjectGrant = true;
        account.m_bCanConvert = hasProjectPermission(
            projectPermissions(optGrant->m_jsPermissions, optGrant->m_bCanWrite),
            kAiWorkerCredentialProjectPermission);
    }

    AiWorkerCredentialRegistrationSnapshot registration;
    const auto optRegRaw = meta.getGeneric(
        MetaState::cfMeta(), aiWorkerRegistrationKey(record.m_strWorkerRegistrationId));
    if (optRegRaw.has_value()) {
        AiWorkerRegistrationRecord worker;
        if (!parseAiWorkerRegistrationRecord(*optRegRaw, worker)) {
            resolution.m_eStatus = AiWorkerCredentialStatus::kDenied;
            resolution.m_strCode = kAiWorkerCredentialCodeRegistrationCorrupt;
            resolution.m_strMessage = "Worker 登记记录不可解析";
            return resolution;
        }
        registration.m_bFound = true;
        registration.m_strId = worker.m_strId;
        registration.m_strUserId = worker.m_strUserId;
        registration.m_strProjectId = worker.m_strProjectId;
        registration.m_bEnabled = worker.m_bEnabled;
        registration.m_u64Revision = worker.m_u64Revision;
    }

    const AiWorkerCredentialCheck check = recheckAiWorkerCredential(
        record, strSessionDigest, account, registration, i64NowMs);
    if (!check.m_bValid) {
        resolution.m_eStatus = AiWorkerCredentialStatus::kDenied;
        resolution.m_strCode = check.m_strCode;
        resolution.m_strMessage = check.m_strMessage;
        return resolution;
    }
    resolution.m_eStatus = AiWorkerCredentialStatus::kValid;
    resolution.m_strCode = kAiWorkerCredentialCodeValid;
    resolution.m_snapshot.m_strSessionKind = record.m_strSessionKind;
    resolution.m_snapshot.m_strSessionDigest = record.m_strSessionDigest;
    resolution.m_snapshot.m_strUserId = record.m_strUserId;
    resolution.m_snapshot.m_strProjectId = record.m_strProjectId;
    resolution.m_snapshot.m_strWorkerRegistrationId = record.m_strWorkerRegistrationId;
    resolution.m_snapshot.m_strCredentialGeneration = record.m_strCredentialGeneration;
    resolution.m_snapshot.m_strScope = record.m_strScope;
    resolution.m_snapshot.m_i64ExpiresAtMs = record.m_i64ExpiresAtMs;
    resolution.m_snapshot.m_u64RegistrationRevision = registration.m_u64Revision;
    return resolution;
    } catch (const std::exception &) {
        resolution.m_eStatus = AiWorkerCredentialStatus::kDenied;
        resolution.m_strCode = kAiWorkerCredentialCodeStorageError;
        resolution.m_strMessage = "元数据读取失败";
        resolution.m_snapshot = AiWorkerCredentialSnapshot{};
        return resolution;
    }
}

bool aiWorkerCredentialValid(const AiWorkerCredentialResolution &resolution) {
    return resolution.m_eStatus == AiWorkerCredentialStatus::kValid;
}

const char *aiWorkerCredentialStatusCode(AiWorkerCredentialStatus eStatus) {
    switch (eStatus) {
        case AiWorkerCredentialStatus::kAbsent:
            return "absent";
        case AiWorkerCredentialStatus::kDenied:
            return "denied";
        case AiWorkerCredentialStatus::kValid:
            return "valid";
    }
    return "denied";
}

}  // namespace ai
}  // namespace sp::engine
