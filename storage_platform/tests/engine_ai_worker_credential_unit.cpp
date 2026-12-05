/**
 * @file engine_ai_worker_credential_unit.cpp
 * @brief AI Worker 专用凭据绑定的严格记录、纯复核与 MetaState 只读解析单测。
 *
 * 覆盖：schema/键/摘要/规范 generation/边界、未知/缺失/重复键、撤销/过期形状、
 * 纯复核的账户/权限/登记/revision、三态解析（absent vs denied vs valid）、
 * 损坏/撤销键不回退、摘要/登记/账户不匹配，以及真实 MetaState close/reopen。
 * 不启动引擎、不访问网络/模型/时钟、不生成或持久化任何明文令牌。
 */

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#include <unistd.h>

#include "common/config.h"
#include "common/jsonutil.h"
#include "engine/ai_config.h"
#include "engine/ai_worker_credential.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/webrecord.h"

namespace {

using namespace sp;
using namespace sp::engine;
using namespace sp::engine::ai;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

std::string idOf(char cChar) {
    const unsigned int nValue = static_cast<unsigned char>(cChar);
    const std::string strPair{
        "0123456789abcdef"[(nValue >> 4) & 0xFu],
        "0123456789abcdef"[nValue & 0xFu]};
    std::string strOut;
    while (strOut.size() < 32) strOut += strPair;
    return strOut;
}

std::string digestOf(char cChar) {
    const std::string strPair = idOf(static_cast<char>(cChar)).substr(0, 2);
    std::string strOut;
    while (strOut.size() < 64) strOut += strPair;
    return strOut;
}

const std::string kUser = idOf('1');
const std::string kProject = idOf('2');
const std::string kRegistrationId = idOf('3');
const std::string kOtherUser = idOf('4');
const std::string kOtherProject = idOf('5');
const std::string kOtherRegistrationId = idOf('6');
const std::string kDigest = digestOf('a');
const std::string kDigestB = digestOf('b');
const std::string kDigestC = digestOf('c');
const std::string kDigestD = digestOf('d');
constexpr std::int64_t kNowMs = 100000;

AiWorkerCredentialRecord makeRecord(const std::string &strDigest) {
    AiWorkerCredentialRecord record;
    record.m_strSessionDigest = strDigest;
    record.m_strUserId = kUser;
    record.m_strProjectId = kProject;
    record.m_strWorkerRegistrationId = kRegistrationId;
    record.m_strCredentialGeneration = "3";
    record.m_i64IssuedAtMs = 1000;
    record.m_i64ExpiresAtMs = 601000;
    return record;
}

AiWorkerCredentialAccountSnapshot makeAccount() {
    AiWorkerCredentialAccountSnapshot account;
    account.m_bFound = true;
    account.m_strUserId = kUser;
    account.m_bHasProjectGrant = true;
    account.m_bCanConvert = true;
    return account;
}

AiWorkerCredentialRegistrationSnapshot makeRegistration() {
    AiWorkerCredentialRegistrationSnapshot registration;
    registration.m_bFound = true;
    registration.m_strId = kRegistrationId;
    registration.m_strUserId = kUser;
    registration.m_strProjectId = kProject;
    registration.m_bEnabled = true;
    registration.m_u64Revision = 3;
    return registration;
}

void expectCheck(const AiWorkerCredentialCheck &checkResult, bool bValid,
                 const std::string &strCode, const std::string &strWhat) {
    check(checkResult.m_bValid == bValid && checkResult.m_strCode == strCode,
          strWhat + "：期望 " + (bValid ? std::string("valid") : std::string("denied")) +
              "/" + strCode + "，实际 " +
              (checkResult.m_bValid ? std::string("valid") : std::string("denied")) + "/" +
              checkResult.m_strCode);
}

void expectResolution(const AiWorkerCredentialResolution &resolution,
                      AiWorkerCredentialStatus eStatus, const std::string &strCode,
                      const std::string &strWhat) {
    check(resolution.m_eStatus == eStatus && resolution.m_strCode == strCode,
          strWhat + "：期望 " + std::string(aiWorkerCredentialStatusCode(eStatus)) + "/" +
              strCode + "，实际 " +
              std::string(aiWorkerCredentialStatusCode(resolution.m_eStatus)) + "/" +
              resolution.m_strCode);
}

Config makeMetaConfig(const std::filesystem::path &pathRoot) {
    Config config;
    config.m_pathRoot = pathRoot;
    return config;
}

std::filesystem::path makeRoot(const std::string &strName) {
    return std::filesystem::path("/tmp/opencode") /
           ("sp-ai-worker-credential-" + strName + "-" +
            std::to_string(static_cast<long long>(::getpid())));
}

std::string userJson(bool bDisabled, bool bAdmin) {
    WebUserRecord user;
    user.m_strUserId = kUser;
    user.m_strUsername = "worker";
    user.m_strUsernameNormalized = "worker";
    user.m_strPasswordHash = "hash";
    user.m_strDisplayName = "worker";
    user.m_bDisabled = bDisabled;
    user.m_bAdmin = bAdmin;
    user.i64CreatedAtMs = 1000;
    return encodeWebUser(user);
}

std::string grantJson(bool bCanConvert) {
    WebUserProjectRecord grant;
    grant.m_strUserId = kUser;
    grant.m_strProjectId = kProject;
    grant.m_bCanWrite = false;
    grant.m_jsPermissions =
        bCanConvert ? Json::array({"data.convert"}) : Json::array({"data.read"});
    return encodeUserProject(grant);
}

std::string registrationJson(bool bEnabled, std::uint64_t u64Revision,
                             const std::string &strUserId = kUser,
                             const std::string &strProjectId = kProject,
                             const std::string &strId = kRegistrationId) {
    return canonicalJson(
        Json{{"schema", kAiWorkerRegistrationSchema},
             {"worker_registration_id", strId},
             {"user_id", strUserId},
             {"project_id", strProjectId},
             {"enabled", bEnabled},
             {"can_check_profiles", false},
             {"revision", u64Revision},
             {"updated_at_ms", 1000},
             {"updated_by", "admin"}});
}

void putValue(MetaState &meta, const std::string &strKey, const std::string &strValue,
              const std::string &strWhat) {
    check(meta.putGeneric(MetaState::cfMeta(), strKey, strValue), strWhat);
}

void seedAll(MetaState &meta, bool bUserDisabled = false, bool bUserAdmin = false,
             bool bCanConvert = true, bool bRegistrationEnabled = true,
             std::uint64_t u64Revision = 3) {
    putValue(meta, keyUser(kUser), userJson(bUserDisabled, bUserAdmin), "预置账户");
    putValue(meta, keyUserProject(kUser, kProject), grantJson(bCanConvert), "预置授权");
    putValue(meta, aiWorkerRegistrationKey(kRegistrationId),
             registrationJson(bRegistrationEnabled, u64Revision), "预置登记");
}

void testGenerationAndDigest() {
    check(isAiWorkerCredentialDigest(kDigest), "摘要：64hex 合法");
    check(!isAiWorkerCredentialDigest(digestOf('a').substr(0, 63)), "摘要：63hex 非法");
    check(!isAiWorkerCredentialDigest(std::string(64u, 'A')), "摘要：大写非法");
    check(!isAiWorkerCredentialDigest(""), "摘要：空非法");

    check(isCanonicalAiWorkerCredentialGeneration("3"), "generation：'3' 合法");
    check(isCanonicalAiWorkerCredentialGeneration("18446744073709551615"),
          "generation：uint64 最大值合法");
    for (const char *szBad : {"", "0", "00", "01", "001", "123456789012345678901",
                              "18446744073709551616", "-1", "1.0", "abc", " 1"}) {
        check(!isCanonicalAiWorkerCredentialGeneration(szBad),
              std::string("generation：拒绝 ") + szBad);
    }

    check(aiWorkerCredentialKey(kDigest) ==
              std::string(kAiWorkerCredentialPrefix) + kDigest,
          "键：前缀 + 摘要");
    check(aiWorkerCredentialKey("").empty() &&
              aiWorkerCredentialKey(std::string(63u, 'a')).empty() &&
              aiWorkerCredentialKey(std::string(64u, 'A')).empty(),
          "键：非法摘要返回空串");
}

void testEncodeDecodeStrict() {
    const AiWorkerCredentialRecord record = makeRecord(kDigest);
    const std::string strEncoded = encodeAiWorkerCredentialRecord(record);
    check(!strEncoded.empty(), "编码：合法记录非空");

    AiWorkerCredentialRecord decoded;
    std::string strMessage;
    check(parseAiWorkerCredentialRecord(strEncoded, kDigest, decoded, strMessage),
          "解码：合法记录通过 " + strMessage);
    check(decoded.m_strSessionKind == kAiWorkerDedicatedSessionKind &&
              decoded.m_strSessionDigest == kDigest &&
              decoded.m_strUserId == kUser && decoded.m_strProjectId == kProject &&
              decoded.m_strWorkerRegistrationId == kRegistrationId &&
              decoded.m_strCredentialGeneration == "3" &&
              decoded.m_strScope == kAiWorkerCredentialScope &&
              decoded.m_i64IssuedAtMs == 1000 &&
              decoded.m_i64ExpiresAtMs == 601000 && !decoded.m_bRevoked &&
              !decoded.m_bHasRevokedAtMs,
          "解码：字段逐字往返");

    check(!parseAiWorkerCredentialRecord(strEncoded, kDigestB, decoded, strMessage),
          "解码：键摘要不符拒绝");

    AiWorkerCredentialRecord invalid = record;
    invalid.m_strSessionKind = "program";
    check(encodeAiWorkerCredentialRecord(invalid).empty(), "编码：拒绝普通 program 身份");
    invalid = record;
    invalid.m_strScope = "data.read";
    check(encodeAiWorkerCredentialRecord(invalid).empty(), "编码：拒绝非 ai.execute 作用域");
    invalid = record;
    invalid.m_strWorkerRegistrationId = std::string(32u, 'A');
    check(encodeAiWorkerCredentialRecord(invalid).empty(), "编码：拒绝大写登记 ID");
    invalid = record;
    invalid.m_strUserId = "bad/user";
    check(encodeAiWorkerCredentialRecord(invalid).empty(), "编码：拒绝含斜杠用户");
    invalid = record;
    invalid.m_strProjectId = std::string(201u, 'x');
    check(encodeAiWorkerCredentialRecord(invalid).empty(), "编码：拒绝超长项目");
    invalid = record;
    invalid.m_i64IssuedAtMs = 0;
    check(encodeAiWorkerCredentialRecord(invalid).empty(), "编码：拒绝非正签发时间");
    invalid = record;
    invalid.m_i64ExpiresAtMs = invalid.m_i64IssuedAtMs;
    check(encodeAiWorkerCredentialRecord(invalid).empty(), "编码：拒绝到期不晚于签发");
    invalid = record;
    invalid.m_bRevoked = true;
    check(encodeAiWorkerCredentialRecord(invalid).empty(),
          "编码：撤销但无撤销时间拒绝");
    invalid = record;
    invalid.m_bHasRevokedAtMs = true;
    invalid.m_i64RevokedAtMs = 500;
    check(encodeAiWorkerCredentialRecord(invalid).empty(),
          "编码：未撤销却带撤销时间拒绝");

    AiWorkerCredentialRecord revoked = record;
    revoked.m_bRevoked = true;
    revoked.m_bHasRevokedAtMs = true;
    revoked.m_i64RevokedAtMs = 500;
    const std::string strRevoked = encodeAiWorkerCredentialRecord(revoked);
    check(!strRevoked.empty(), "编码：合法撤销记录非空");
    check(parseAiWorkerCredentialRecord(strRevoked, kDigest, decoded, strMessage) &&
              decoded.m_bRevoked && decoded.m_bHasRevokedAtMs &&
              decoded.m_i64RevokedAtMs == 500,
          "解码：撤销字段往返");
}

void testDecodeRejectsShapeAbuse() {
    const std::string strValid = encodeAiWorkerCredentialRecord(makeRecord(kDigest));
    AiWorkerCredentialRecord decoded;
    std::string strMessage;

    Json jsUnknown = parseJsonStrict(strValid, "credential");
    jsUnknown["extra"] = true;
    check(!parseAiWorkerCredentialRecord(dumpJson(jsUnknown), kDigest, decoded, strMessage),
          "解码：拒绝未知键");

    Json jsMissing = parseJsonStrict(strValid, "credential");
    jsMissing.erase("scope");
    check(!parseAiWorkerCredentialRecord(dumpJson(jsMissing), kDigest, decoded, strMessage),
          "解码：拒绝缺失键");

    Json jsSchema = parseJsonStrict(strValid, "credential");
    jsSchema["schema"] = "sp_ai_worker_credential_v2";
    check(!parseAiWorkerCredentialRecord(dumpJson(jsSchema), kDigest, decoded, strMessage),
          "解码：拒绝错误 schema");

    Json jsKind = parseJsonStrict(strValid, "credential");
    jsKind["session_kind"] = "program";
    check(!parseAiWorkerCredentialRecord(dumpJson(jsKind), kDigest, decoded, strMessage),
          "解码：拒绝普通身份");

    Json jsScope = parseJsonStrict(strValid, "credential");
    jsScope["scope"] = "metadata,transfer";
    check(!parseAiWorkerCredentialRecord(dumpJson(jsScope), kDigest, decoded, strMessage),
          "解码：拒绝其它作用域");

    Json jsDigest = parseJsonStrict(strValid, "credential");
    jsDigest["session_digest"] = std::string(64u, 'A');
    check(!parseAiWorkerCredentialRecord(dumpJson(jsDigest), kDigest, decoded, strMessage),
          "解码：拒绝非小写摘要");

    Json jsGeneration = parseJsonStrict(strValid, "credential");
    jsGeneration["credential_generation"] = "03";
    check(!parseAiWorkerCredentialRecord(dumpJson(jsGeneration), kDigest, decoded,
                                         strMessage),
          "解码：拒绝带前导零 generation");

    Json jsRevoked = parseJsonStrict(strValid, "credential");
    jsRevoked["revoked"] = false;
    jsRevoked["revoked_at_ms"] = 123;
    check(!parseAiWorkerCredentialRecord(dumpJson(jsRevoked), kDigest, decoded, strMessage),
          "解码：未撤销却带撤销时间拒绝");

    Json jsRevokedNull = parseJsonStrict(strValid, "credential");
    jsRevokedNull["revoked"] = true;
    jsRevokedNull["revoked_at_ms"] = nullptr;
    check(!parseAiWorkerCredentialRecord(dumpJson(jsRevokedNull), kDigest, decoded,
                                         strMessage),
          "解码：撤销但撤销时间 null 拒绝");

    Json jsExpires = parseJsonStrict(strValid, "credential");
    jsExpires["expires_at_ms"] = 1000;
    check(!parseAiWorkerCredentialRecord(dumpJson(jsExpires), kDigest, decoded, strMessage),
          "解码：到期不晚于签发拒绝");

    check(!parseAiWorkerCredentialRecord(std::string(5000u, 'a'), kDigest, decoded,
                                         strMessage),
          "解码：超过记录字节上限拒绝");
    check(!parseAiWorkerCredentialRecord("", kDigest, decoded, strMessage),
          "解码：空记录拒绝");
    check(!parseAiWorkerCredentialRecord("{", kDigest, decoded, strMessage),
          "解码：非法 JSON 拒绝");
}

void testPureRecheck() {
    const AiWorkerCredentialRecord record = makeRecord(kDigest);
    const AiWorkerCredentialAccountSnapshot account = makeAccount();
    const AiWorkerCredentialRegistrationSnapshot registration = makeRegistration();

    expectCheck(recheckAiWorkerCredential(record, kDigest, account, registration, kNowMs),
                true, kAiWorkerCredentialCodeValid, "复核：有效快照");

    AiWorkerCredentialRecord revoked = record;
    revoked.m_bRevoked = true;
    revoked.m_bHasRevokedAtMs = true;
    revoked.m_i64RevokedAtMs = 500;
    expectCheck(recheckAiWorkerCredential(revoked, kDigest, account, registration, kNowMs),
                false, kAiWorkerCredentialCodeRevoked, "复核：已撤销");

    AiWorkerCredentialRecord expired = record;
    expired.m_i64ExpiresAtMs = kNowMs;
    expectCheck(recheckAiWorkerCredential(expired, kDigest, account, registration, kNowMs),
                false, kAiWorkerCredentialCodeExpired, "复核：恰好到期");

    expired.m_i64ExpiresAtMs = kNowMs - 1;
    expectCheck(recheckAiWorkerCredential(expired, kDigest, account, registration, kNowMs),
                false, kAiWorkerCredentialCodeExpired, "复核：已过期");

    expectCheck(recheckAiWorkerCredential(record, kDigest, account, registration, 0),
                false, kAiWorkerCredentialCodeContextInvalid, "复核：缺少可信时间");

    AiWorkerCredentialAccountSnapshot badAccount = account;
    badAccount.m_bFound = false;
    expectCheck(recheckAiWorkerCredential(record, kDigest, badAccount, registration, kNowMs),
                false, kAiWorkerCredentialCodeAccountMissing, "复核：账户缺失");

    badAccount = account;
    badAccount.m_bDisabled = true;
    expectCheck(recheckAiWorkerCredential(record, kDigest, badAccount, registration, kNowMs),
                false, kAiWorkerCredentialCodeAccountDisabled, "复核：账户禁用");

    badAccount = account;
    badAccount.m_bAdmin = true;
    expectCheck(recheckAiWorkerCredential(record, kDigest, badAccount, registration, kNowMs),
                false, kAiWorkerCredentialCodeAccountAdmin, "复核：管理员拒绝");

    badAccount = account;
    badAccount.m_strUserId = kOtherUser;
    expectCheck(recheckAiWorkerCredential(record, kDigest, badAccount, registration, kNowMs),
                false, kAiWorkerCredentialCodeAccountMismatch, "复核：账户身份不符");

    badAccount = account;
    badAccount.m_bCanConvert = false;
    expectCheck(recheckAiWorkerCredential(record, kDigest, badAccount, registration, kNowMs),
                false, kAiWorkerCredentialCodePermissionMissing,
                "复核：缺少 data.convert");

    badAccount = account;
    badAccount.m_bHasProjectGrant = false;
    expectCheck(recheckAiWorkerCredential(record, kDigest, badAccount, registration, kNowMs),
                false, kAiWorkerCredentialCodePermissionMissing, "复核：无项目授权");

    AiWorkerCredentialRegistrationSnapshot badRegistration = registration;
    badRegistration.m_bFound = false;
    expectCheck(recheckAiWorkerCredential(record, kDigest, account, badRegistration, kNowMs),
                false, kAiWorkerCredentialCodeRegistrationMissing, "复核：登记缺失");

    badRegistration = registration;
    badRegistration.m_bEnabled = false;
    expectCheck(recheckAiWorkerCredential(record, kDigest, account, badRegistration, kNowMs),
                false, kAiWorkerCredentialCodeRegistrationDisabled, "复核：登记停用");

    badRegistration = registration;
    badRegistration.m_strId = kOtherRegistrationId;
    expectCheck(recheckAiWorkerCredential(record, kDigest, account, badRegistration, kNowMs),
                false, kAiWorkerCredentialCodeRegistrationMismatch, "复核：登记 ID 不符");

    badRegistration = registration;
    badRegistration.m_strUserId = kOtherUser;
    expectCheck(recheckAiWorkerCredential(record, kDigest, account, badRegistration, kNowMs),
                false, kAiWorkerCredentialCodeRegistrationMismatch, "复核：登记用户不符");

    badRegistration = registration;
    badRegistration.m_strProjectId = kOtherProject;
    expectCheck(recheckAiWorkerCredential(record, kDigest, account, badRegistration, kNowMs),
                false, kAiWorkerCredentialCodeRegistrationMismatch, "复核：登记项目不符");

    badRegistration = registration;
    badRegistration.m_u64Revision = 4;
    expectCheck(recheckAiWorkerCredential(record, kDigest, account, badRegistration, kNowMs),
                false, kAiWorkerCredentialCodeGenerationMismatch,
                "复核：登记 revision 前进导致 generation 失效");

    badRegistration = registration;
    badRegistration.m_u64Revision = 0;
    expectCheck(recheckAiWorkerCredential(record, kDigest, account, badRegistration, kNowMs),
                false, kAiWorkerCredentialCodeGenerationMismatch, "复核：revision 0 拒绝");

    AiWorkerCredentialRecord wrongDigest = record;
    wrongDigest.m_strSessionDigest = kDigestB;
    expectCheck(recheckAiWorkerCredential(wrongDigest, kDigest, account, registration,
                                          kNowMs),
                false, kAiWorkerCredentialCodeCorrupt, "复核：摘要与期望不符");
}

void testResolverStates() {
    const auto pathRoot = makeRoot("states");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-cred");
        meta.open();
        seedAll(meta);
        putValue(meta, aiWorkerCredentialKey(kDigest),
                 encodeAiWorkerCredentialRecord(makeRecord(kDigest)), "预置凭据");

        const AiWorkerCredentialResolution valid =
            resolveAiWorkerCredential(meta, kDigest, kNowMs);
        expectResolution(valid, AiWorkerCredentialStatus::kValid,
                         kAiWorkerCredentialCodeValid, "解析：有效");
        check(aiWorkerCredentialValid(valid) &&
                  valid.m_snapshot.m_strSessionKind == kAiWorkerDedicatedSessionKind &&
                  valid.m_snapshot.m_strSessionDigest == kDigest &&
                  valid.m_snapshot.m_strUserId == kUser &&
                  valid.m_snapshot.m_strProjectId == kProject &&
                  valid.m_snapshot.m_strWorkerRegistrationId == kRegistrationId &&
                  valid.m_snapshot.m_strCredentialGeneration == "3" &&
                  valid.m_snapshot.m_u64RegistrationRevision == 3 &&
                  valid.m_snapshot.m_i64ExpiresAtMs == 601000,
              "解析：受限快照字段");

        expectResolution(resolveAiWorkerCredential(meta, kDigestB, kNowMs),
                         AiWorkerCredentialStatus::kAbsent, kAiWorkerCredentialCodeAbsent,
                         "解析：未写入键 -> absent");
        expectResolution(resolveAiWorkerCredential(meta, "not-a-digest", kNowMs),
                         AiWorkerCredentialStatus::kDenied,
                         kAiWorkerCredentialCodeInvalidDigest, "解析：非法摘要 -> denied");

        putValue(meta, aiWorkerCredentialKey(kDigestB), "{", "预置损坏记录");
        expectResolution(resolveAiWorkerCredential(meta, kDigestB, kNowMs),
                         AiWorkerCredentialStatus::kDenied, kAiWorkerCredentialCodeCorrupt,
                         "解析：损坏键 -> denied（不回退 absent）");

        AiWorkerCredentialRecord revoked = makeRecord(kDigestC);
        revoked.m_bRevoked = true;
        revoked.m_bHasRevokedAtMs = true;
        revoked.m_i64RevokedAtMs = 500;
        putValue(meta, aiWorkerCredentialKey(kDigestC),
                 encodeAiWorkerCredentialRecord(revoked), "预置撤销记录");
        expectResolution(resolveAiWorkerCredential(meta, kDigestC, kNowMs),
                         AiWorkerCredentialStatus::kDenied, kAiWorkerCredentialCodeRevoked,
                         "解析：撤销键 -> denied（不回退 absent）");

        putValue(meta, aiWorkerCredentialKey(kDigestD),
                 encodeAiWorkerCredentialRecord(makeRecord(kDigest)), "预置错位摘要记录");
        expectResolution(resolveAiWorkerCredential(meta, kDigestD, kNowMs),
                         AiWorkerCredentialStatus::kDenied,
                         kAiWorkerCredentialCodeDigestMismatch,
                         "解析：键摘要与记录摘要不符 -> denied");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testResolverAccountAndRegistration() {
    const auto pathRoot = makeRoot("recheck");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-cred-recheck");
        meta.open();
        seedAll(meta);
        putValue(meta, aiWorkerCredentialKey(kDigest),
                 encodeAiWorkerCredentialRecord(makeRecord(kDigest)), "预置凭据");
        check(aiWorkerCredentialValid(resolveAiWorkerCredential(meta, kDigest, kNowMs)),
              "复核：初始有效");

        putValue(meta, keyUser(kUser), userJson(true, false), "禁用账户");
        expectResolution(resolveAiWorkerCredential(meta, kDigest, kNowMs),
                         AiWorkerCredentialStatus::kDenied,
                         kAiWorkerCredentialCodeAccountDisabled, "解析：账户禁用");

        putValue(meta, keyUser(kUser), userJson(false, true), "提升管理员");
        expectResolution(resolveAiWorkerCredential(meta, kDigest, kNowMs),
                         AiWorkerCredentialStatus::kDenied,
                         kAiWorkerCredentialCodeAccountAdmin, "解析：管理员账户");

        putValue(meta, keyUser(kUser), userJson(false, false), "恢复账户");
        putValue(meta, keyUserProject(kUser, kProject), grantJson(false), "收回 data.convert");
        expectResolution(resolveAiWorkerCredential(meta, kDigest, kNowMs),
                         AiWorkerCredentialStatus::kDenied,
                         kAiWorkerCredentialCodePermissionMissing,
                         "解析：项目权限收回");

        putValue(meta, keyUserProject(kUser, kProject), grantJson(true), "恢复授权");
        putValue(meta, aiWorkerRegistrationKey(kRegistrationId),
                 registrationJson(false, 3), "停用登记");
        expectResolution(resolveAiWorkerCredential(meta, kDigest, kNowMs),
                         AiWorkerCredentialStatus::kDenied,
                         kAiWorkerCredentialCodeRegistrationDisabled,
                         "解析：登记停用");

        putValue(meta, aiWorkerRegistrationKey(kRegistrationId),
                 registrationJson(true, 4), "推进登记 revision");
        expectResolution(resolveAiWorkerCredential(meta, kDigest, kNowMs),
                         AiWorkerCredentialStatus::kDenied,
                         kAiWorkerCredentialCodeGenerationMismatch,
                         "解析：登记 revision 前进使旧凭据失效");

        putValue(meta, aiWorkerRegistrationKey(kRegistrationId),
                 registrationJson(true, 3, kOtherUser), "改登记用户");
        expectResolution(resolveAiWorkerCredential(meta, kDigest, kNowMs),
                         AiWorkerCredentialStatus::kDenied,
                         kAiWorkerCredentialCodeRegistrationMismatch,
                         "解析：登记用户不符");

        putValue(meta, aiWorkerRegistrationKey(kRegistrationId), "{", "损坏登记");
        expectResolution(resolveAiWorkerCredential(meta, kDigest, kNowMs),
                         AiWorkerCredentialStatus::kDenied,
                         kAiWorkerCredentialCodeRegistrationCorrupt,
                         "解析：登记损坏 -> denied");

        putValue(meta, aiWorkerRegistrationKey(kRegistrationId),
                 registrationJson(true, 3), "恢复登记");
        putValue(meta, keyUser(kUser), "{", "损坏账户");
        expectResolution(resolveAiWorkerCredential(meta, kDigest, kNowMs),
                         AiWorkerCredentialStatus::kDenied,
                         kAiWorkerCredentialCodeAccountCorrupt,
                         "解析：账户损坏 -> denied");

        putValue(meta, keyUser(kUser), userJson(false, false), "恢复账户");
        AiWorkerCredentialRecord expired = makeRecord(kDigest);
        expired.m_i64ExpiresAtMs = kNowMs;
        putValue(meta, aiWorkerCredentialKey(kDigest),
                 encodeAiWorkerCredentialRecord(expired), "改为到期凭据");
        expectResolution(resolveAiWorkerCredential(meta, kDigest, kNowMs),
                         AiWorkerCredentialStatus::kDenied,
                         kAiWorkerCredentialCodeExpired, "解析：到期");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testStorageReopen() {
    const auto pathRoot = makeRoot("reopen");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-cred-write");
        meta.open();
        seedAll(meta);
        putValue(meta, aiWorkerCredentialKey(kDigest),
                 encodeAiWorkerCredentialRecord(makeRecord(kDigest)), "预置凭据");
        meta.close();
    }
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-cred-reopen");
        meta.open();
        const AiWorkerCredentialResolution valid =
            resolveAiWorkerCredential(meta, kDigest, kNowMs);
        expectResolution(valid, AiWorkerCredentialStatus::kValid,
                         kAiWorkerCredentialCodeValid, "重开：有效凭据仍可解析");
        check(valid.m_snapshot.m_strWorkerRegistrationId == kRegistrationId &&
                  valid.m_snapshot.m_u64RegistrationRevision == 3,
              "重开：快照固定登记与 revision");
        expectResolution(resolveAiWorkerCredential(meta, kDigestB, kNowMs),
                         AiWorkerCredentialStatus::kAbsent, kAiWorkerCredentialCodeAbsent,
                         "重开：未写入键仍 absent");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testStatusCodes() {
    check(std::string(aiWorkerCredentialStatusCode(AiWorkerCredentialStatus::kAbsent)) ==
              "absent",
          "状态码：absent");
    check(std::string(aiWorkerCredentialStatusCode(AiWorkerCredentialStatus::kDenied)) ==
              "denied",
          "状态码：denied");
    check(std::string(aiWorkerCredentialStatusCode(AiWorkerCredentialStatus::kValid)) ==
              "valid",
          "状态码：valid");
    AiWorkerCredentialResolution denied;
    denied.m_eStatus = AiWorkerCredentialStatus::kDenied;
    check(!aiWorkerCredentialValid(denied), "状态码：denied 非 valid");
}

}  // namespace

int main() {
    testGenerationAndDigest();
    testEncodeDecodeStrict();
    testDecodeRejectsShapeAbuse();
    testPureRecheck();
    testResolverStates();
    testResolverAccountAndRegistration();
    testStorageReopen();
    testStatusCodes();

    if (g_nFailures != 0) {
        std::cerr << g_nFailures << " / " << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "AI Worker 专用凭据绑定：" << g_nChecks << " 项检查，失败 0 项\n";
    return 0;
}
