/** @brief cv33 生产 AI 激活/凭据最小真实烟测：单节点引擎、临时 RocksDB、无网络/模型。 */
#include "support/engine_unit_offline_fixtures.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "common/timeutil.h"
#include "engine/ai_config.h"
#include "engine/ai_project_activation.h"
#include "engine/ai_worker_credential.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/webrecord.h"

namespace {
using namespace sp;
using namespace sp::engine;
using namespace sp::engine::ai;

std::string idOf(char cChar) {
    const unsigned int nValue = static_cast<unsigned char>(cChar);
    const std::string strPair{"0123456789abcdef"[(nValue >> 4) & 0xFu],
                              "0123456789abcdef"[nValue & 0xFu]};
    std::string strOut;
    while (strOut.size() < 32) strOut += strPair;
    return strOut;
}
std::string digestOf(char cChar) {
    std::string strOut;
    const std::string strPair = idOf(cChar).substr(0, 2);
    while (strOut.size() < 64) strOut += strPair;
    return strOut;
}

AiProjectConfigSnapshot configSnapshot() {
    AiProjectConfigSnapshot config;
    config.m_u64Revision = 1;
    config.m_strBaseUrl = kOpenAiNamedBaseUrl;
    config.m_strProtocol = kOpenAiChatCompletionsProtocol;
    config.m_strModel = "deepseek-v4.1-flash";
    config.m_strExpectedResponseModel = config.m_strModel;
    config.m_strOutputMode = kOpenAiOutputModePromptJson;
    config.m_strChatTokenField = kOpenAiChatTokenFieldMaxTokens;
    config.m_strReasoningEffort = "low";
    config.m_optContextWindowTokens = 128000;
    config.m_optMaxOutputWindowTokens = 4096;
    config.m_strSha256 = aiProjectConfigDigest(config);
    return config;
}

Json activationBody(const std::string &strWorkerId,
                    const AiProjectConfigSnapshot &config, std::int64_t i64Now) {
    return Json{
        {"expected_revision", 0},
        {"authorization_generation", "1"},
        {"profile", Json{{"id", "smoke-annotation"}, {"kind", "annotation"}}},
        {"config",
         Json{{"revision", config.m_u64Revision},
              {"sha256", config.m_strSha256},
              {"base_url", config.m_strBaseUrl},
              {"protocol", config.m_strProtocol},
              {"model", config.m_strModel},
              {"expected_response_model", config.m_strExpectedResponseModel},
              {"output_mode", config.m_strOutputMode},
              {"chat_token_field", config.m_strChatTokenField}}},
        {"worker",
         Json{{"registration_id", strWorkerId},
              {"registration_revision", 3},
              {"credential_generation", "3"}}},
        {"camera", "observation.images.head_0_rgb"},
        {"labels", Json::array({Json{{"label_id", "grasp"}, {"kind", "point"}}})},
        {"window",
         Json{{"window_us", 2500000},
              {"input_mode", "image"},
              {"max_calls_per_attempt", 1},
              {"max_output_tokens", 256}}},
        {"evidence",
         Json{{"source", kAiProjectActivationEvidenceSourceLocalAdmin},
              {"kind", kAiProjectActivationEvidenceKindOperatorDeclaration},
              {"artifact_sha256", digestOf('e')},
              {"attested_by", "smoke-admin"},
              {"attested_at_ms", i64Now - 1000},
              {"expires_at_ms", i64Now + 3600000},
              {"base_url", config.m_strBaseUrl},
              {"model", config.m_strModel},
              {"config_sha256", config.m_strSha256},
              {"credential_generation", "3"}}},
    };
}

Json workerRegistration(const std::string &strProject, const std::string &strWorkerId,
                        const std::string &strUser) {
    return Json{{"schema", kAiWorkerRegistrationSchema},
                {"worker_registration_id", strWorkerId},
                {"user_id", strUser},
                {"project_id", strProject},
                {"enabled", true},
                {"can_check_profiles", false},
                {"revision", 3},
                {"updated_at_ms", 1000},
                {"updated_by", "smoke-admin"}};
}

void seedSession(MetaState &meta, const std::string &strUserId, const std::string &strRaw,
                 bool bAdmin) {
    WebUserRecord user;
    user.m_strUserId = strUserId;
    user.m_strUsername = "smoke-" + strUserId.substr(0, 4);
    user.m_strUsernameNormalized = user.m_strUsername;
    user.m_strPasswordHash = "hash";
    user.m_strDisplayName = user.m_strUsername;
    user.m_bAdmin = bAdmin;
    user.i64CreatedAtMs = 1000;
    check(meta.putGeneric(MetaState::cfMeta(), keyUser(strUserId), encodeWebUser(user)),
          "seed user");
    WebSessionRecord session;
    session.m_strUserId = strUserId;
    session.m_strKind = "program";
    session.m_strScope = "metadata,transfer";
    session.i64CreatedAtMs = epochMsNow() - 1000;
    session.i64LastSeenAtMs = epochMsNow();
    session.i64AbsoluteExpiresMs = epochMsNow() + 3600000;
    check(meta.putGeneric(MetaState::cfMeta(), keyWebSession(tokenDigest(strRaw)),
                          encodeWebSession(session)),
          "seed session");
}

}  // namespace

int main() {
    const std::filesystem::path pathRoot = "/tmp/opencode/sp-ai-production-smoke";
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    const std::string strProject = idOf('2');
    const std::string strAdmin = idOf('1');
    const std::string strWorkerUser = idOf('4');
    const std::string strWorkerId = idOf('3');
    const std::string strAdminToken = std::string(128, 'a');
    const AiProjectConfigSnapshot config = configSnapshot();

    Config engineConfig = makeEngineConfig(pathRoot);
    DistributedEngine engine(engineConfig);
    check(engine.start(), "engine start");
    waitEngineLeader(engine, "cv33 smoke");
    MetaState &meta = engine.metaForTest();
    const std::int64_t i64Now = epochMsNow();
    seedSession(meta, strAdmin, strAdminToken, true);
    seedSession(meta, strWorkerUser, std::string(128, 'b'), false);
    check(meta.putGeneric(MetaState::cfMeta(), keyUserProject(strWorkerUser, strProject),
                          encodeUserProject(WebUserProjectRecord{
                              strWorkerUser, strProject, false,
                              Json::array({"data.convert"})})),
          "seed worker grant");
    check(meta.putProject(strProject,
                          canonicalJson(Json{{"project_id", strProject},
                                             {"project_name", "smoke"}})),
          "seed project");
    const std::string strSessionDigest = tokenDigest(strAdminToken);
    const Json jsConfig = Json{
        {"expected_revision", 0},
        {"base_url", config.m_strBaseUrl},
        {"protocol", config.m_strProtocol},
        {"model", config.m_strModel},
        {"expected_response_model", config.m_strExpectedResponseModel},
        {"output_mode", config.m_strOutputMode},
        {"chat_token_field", config.m_strChatTokenField},
        {"reasoning_effort", config.m_strReasoningEffort},
        {"context_window_tokens", *config.m_optContextWindowTokens},
        {"max_output_window_tokens", *config.m_optMaxOutputWindowTokens}};
    const EngineResult saved = engine.aiOpenAiConfigPut(
        strAdmin, strSessionDigest, jsConfig, "smoke-model-config");
    const auto model = engine.aiOpenAiConfigGet();
    check(saved.m_nStatus == 200 && model.m_nStatus == 200 &&
              model.m_jsBody.value("activation_sha256", std::string()) == config.m_strSha256,
          "saved Chat model parameters are bound to the activation digest");
    check(meta.putGeneric(MetaState::cfMeta(), aiWorkerRegistrationKey(strWorkerId),
                          canonicalJson(workerRegistration(strProject, strWorkerId,
                                                           strWorkerUser))),
          "seed worker");

    const auto initial = engine.aiProjectActivationGet(strProject);
    check(initial.m_nStatus == 200 && initial.m_jsBody.value("revision", 1) == 0 &&
              !initial.m_jsBody.value("effective", true),
          "unconfigured project has a disabled revision-zero admin view");
    EngineResult put = engine.aiProjectActivationPut(
        strAdmin, strSessionDigest, strProject,
        activationBody(strWorkerId, config, i64Now), "smoke-put");
    check(put.m_nStatus == 200, "activation PUT 200");

    EngineResult get = engine.aiProjectActivationGet(strProject);
    check(get.m_nStatus == 200 && get.m_jsBody.value("enabled", false) &&
              get.m_jsBody.value("effective", false) &&
              get.m_jsBody["evidence"].value("attested_by", std::string()) == strAdmin,
          "activation GET reports effective policy and authenticated administrator");

    EngineResult issue = engine.aiWorkerCredentialIssue(
        strAdmin, strSessionDigest, strWorkerId,
        Json{{"expected_registration_revision", 3},
             {"expires_at_ms", i64Now + 3600000}},
        "smoke-issue");
    check(issue.m_nStatus == 201, "credential issue 201");
    const std::string strToken = issue.m_jsBody.value("token", std::string());
    bool bHex = strToken.size() == 128;
    for (char ch : strToken) {
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) bHex = false;
    }
    check(bHex, "token is 128 lowercase hex");
    const std::string strDigest = tokenDigest(strToken);
    check(strDigest != strToken, "only digest stored");
    check(meta.getGeneric(MetaState::cfMeta(), aiWorkerCredentialKey(strDigest))
              .has_value(),
          "credential digest persisted");
    check(resolveAiWorkerCredential(meta, strDigest, i64Now).m_eStatus ==
              AiWorkerCredentialStatus::kValid,
          "credential resolves valid");

    EngineResult revoke = engine.aiWorkerCredentialRevoke(
        strAdmin, strSessionDigest, strWorkerId,
        Json{{"session_digest", strDigest}, {"expected_generation", 3}},
        "smoke-revoke");
    check(revoke.m_nStatus == 200, "credential revoke 200");
    check(resolveAiWorkerCredential(meta, strDigest, i64Now).m_eStatus ==
              AiWorkerCredentialStatus::kDenied,
          "revoked credential denied");

    EngineResult disable = engine.aiProjectActivationDisable(
        strAdmin, strSessionDigest, strProject, 1, "smoke-disable");
    check(disable.m_nStatus == 200, "activation disable 200");
    get = engine.aiProjectActivationGet(strProject);
    check(get.m_nStatus == 200 && !get.m_jsBody.value("enabled", true),
          "activation GET disabled");

    engine.stop();
    std::filesystem::remove_all(pathRoot, ecRemove);
    if (g_nEngineFailures != 0) {
        std::cerr << g_nEngineFailures << " / " << g_nEngineChecks << " checks failed\n";
        return 1;
    }
    std::cout << "cv33 production smoke: " << g_nEngineChecks << " checks, 0 failed\n";
    return 0;
}
