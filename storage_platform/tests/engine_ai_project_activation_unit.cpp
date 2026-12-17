/**
 * @file engine_ai_project_activation_unit.cpp
 * @brief 单项目 AI 外发激活的严格编解码、CAS 计划、撤销、枚举与精确门禁单测。
 *
 * 覆盖：精确键、strict/versioned schema、策略冻结字段、真实临时 MetaState close/reopen、
 * 单调 write-CAS、撤销后阻断新许可、跨项目隔离、配置/Worker/证据漂移与过期、损坏/超限
 * 记录、无旧全局门回退。不启动引擎、不访问网络/模型/Blob、不生成或持久化任何令牌。
 */

#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <unistd.h>

#include "common/config.h"
#include "common/jsonutil.h"
#include "engine/ai_config.h"
#include "engine/ai_project_activation.h"
#include "engine/ai_task_store.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"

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

const std::string kProject = idOf('2');
const std::string kOtherProject = idOf('5');
const std::string kRegistrationId = idOf('3');
const std::string kOtherRegistrationId = idOf('6');
const std::string kModel = "gpt-4.1-mini";
constexpr std::int64_t kNowMs = 100000;

AiProjectConfigSnapshot makeConfig(std::uint64_t u64Revision = 2,
                                   const std::string &strModel = kModel,
                                   const std::string &strBaseUrl = kOpenAiNamedBaseUrl,
                                   const std::string &strProtocol =
                                       kOpenAiChatCompletionsProtocol,
                                   const std::string &strOutputMode =
                                       kOpenAiOutputModePromptJson,
                                   const std::string &strTokenField =
                                       kOpenAiChatTokenFieldMaxTokens) {
    AiProjectConfigSnapshot config;
    config.m_u64Revision = u64Revision;
    config.m_strBaseUrl = strBaseUrl;
    config.m_strProtocol = strProtocol;
    config.m_strModel = strModel;
    config.m_strExpectedResponseModel = strModel;
    config.m_strOutputMode = strOutputMode;
    config.m_strChatTokenField = strTokenField;
    config.m_strSha256 = aiProjectConfigDigest(config);
    return config;
}

std::string configJson(const AiProjectConfigSnapshot &config) {
    const std::string strEndpointClass =
        config.m_strBaseUrl == kOpenAiNamedBaseUrl ? kOpenAiEndpointClassNamedSynthetic
                                                   : kOpenAiEndpointClassOfficial;
    Json js = {
        {"schema", "sp_ai_openai_config_v1"},
        {"revision", config.m_u64Revision},
        {"base_url", config.m_strBaseUrl},
        {"protocol", config.m_strProtocol},
        {"model", config.m_strModel},
        {"expected_response_model", config.m_strExpectedResponseModel},
        {"updated_at_ms", 1000},
        {"updated_by", "admin"},
        {"endpoint_class", strEndpointClass},
        {"output_mode", config.m_strOutputMode},
        {"chat_token_field", config.m_strChatTokenField},
    };
    if (config.m_optContextWindowTokens.has_value()) {
        js["context_window_tokens"] = *config.m_optContextWindowTokens;
    }
    if (config.m_optMaxOutputWindowTokens.has_value()) {
        js["max_output_window_tokens"] = *config.m_optMaxOutputWindowTokens;
    }
    return canonicalJson(js);
}

std::string registrationJson(bool bEnabled, std::uint64_t u64Revision,
                             const std::string &strProject = kProject,
                             const std::string &strId = kRegistrationId) {
    return canonicalJson(
        Json{{"schema", kAiWorkerRegistrationSchema},
             {"worker_registration_id", strId},
             {"user_id", idOf('1')},
             {"project_id", strProject},
             {"enabled", bEnabled},
             {"can_check_profiles", false},
             {"revision", u64Revision},
             {"updated_at_ms", 1000},
             {"updated_by", "admin"}});
}

AiProjectActivationConfigBinding configBindingOf(const AiProjectConfigSnapshot &config) {
    return AiProjectActivationConfigBinding{
        config.m_u64Revision, config.m_strSha256, config.m_strBaseUrl,
        config.m_strProtocol, config.m_strModel,
        config.m_strExpectedResponseModel, config.m_strOutputMode,
        config.m_strChatTokenField};
}

AiProjectActivationRecord makeActivation(const AiProjectConfigSnapshot &config,
                                         const std::string &strProject = kProject) {
    AiProjectActivationRecord record;
    record.m_strProjectId = strProject;
    record.m_u64Revision = 1;
    record.m_strAuthorizationGeneration = "7";
    record.m_bEnabled = true;
    record.m_strProfileId = "profile-annotation-a";
    record.m_strProfileKind = kAiProjectActivationProfileKindAnnotation;
    record.m_config = AiProjectActivationConfigBinding{
        config.m_u64Revision,
        config.m_strSha256,
        config.m_strBaseUrl,
        config.m_strProtocol,
        config.m_strModel,
        config.m_strExpectedResponseModel,
        config.m_strOutputMode,
        config.m_strChatTokenField};
    record.m_worker = AiProjectActivationWorkerBinding{
        kRegistrationId, 3, "3"};
    record.m_strCamera = "observation.images.head_0_rgb";
    record.m_vLabels = {{"open_drawer", kAiProjectActivationLabelKindInterval},
                        {"grasp", kAiProjectActivationLabelKindPoint}};
    record.m_window = AiProjectActivationWindow{
        2500000, kAiProjectActivationInputModeImage, 1,
        kAiProjectActivationMaxOutputTokens};
    record.m_evidence = AiProjectActivationEvidence{
        kAiProjectActivationEvidenceSourceLocalAdmin,
        kAiProjectActivationEvidenceKindOperatorDeclaration, digestOf('e'),
        "local-admin", 1000, 6000000, config.m_strBaseUrl, config.m_strModel,
        config.m_strSha256, "3"};
    return record;
}

AiProjectActivationRecord makeQcSyncActivation(
    const AiProjectConfigSnapshot &config, const std::string &strProject = kProject) {
    AiProjectActivationRecord record = makeActivation(config, strProject);
    record.m_strProfileId = "profile-qc-sync-a";
    record.m_strProfileKind = kAiProjectActivationProfileKindQc;
    record.m_strCamera.clear();
    record.m_vCameraKeys = {"observation.images.base_0_rgb",
                            "observation.images.left_0_rgb",
                            "observation.images.right_0_rgb"};
    record.m_window = AiProjectActivationWindow{
        15000000, kAiProjectActivationInputModeImage, 1,
        kAiProjectActivationQcMaxOutputTokens};
    return record;
}

Config makeMetaConfig(const std::filesystem::path &pathRoot) {
    Config config;
    config.m_pathRoot = pathRoot;
    return config;
}

std::filesystem::path makeRoot(const std::string &strName) {
    return std::filesystem::path("/tmp/opencode") /
           ("sp-ai-project-activation-" + strName + "-" +
            std::to_string(static_cast<long long>(::getpid())));
}

void putValue(MetaState &meta, const std::string &strKey, const std::string &strValue,
              const std::string &strWhat) {
    check(meta.putGeneric(MetaState::cfMeta(), strKey, strValue), strWhat);
}

void removeKey(MetaState &meta, const std::string &strKey, const std::string &strWhat) {
    check(meta.applyBatch({MetaState::rawDelete(MetaState::cfMeta(), strKey)}), strWhat);
}

void seedConfig(MetaState &meta, const AiProjectConfigSnapshot &config) {
    putValue(meta, kOpenAiConfigCurrentKey, configJson(config), "预置当前配置");
}

void seedWorker(MetaState &meta, bool bEnabled = true, std::uint64_t u64Revision = 3,
                const std::string &strProject = kProject,
                const std::string &strId = kRegistrationId) {
    putValue(meta, aiWorkerRegistrationKey(strId),
             registrationJson(bEnabled, u64Revision, strProject, strId), "预置 Worker 登记");
}

std::string rawOf(MetaState &meta, const std::string &strKey) {
    const std::optional<std::string> opt = meta.getGeneric(MetaState::cfMeta(), strKey);
    check(opt.has_value(), "读取原始记录 " + strKey);
    return opt.value_or(std::string());
}

void applyPlan(MetaState &meta, const AiProjectActivationWritePlan &plan,
               const std::string &strWhat) {
    check(plan.m_bReady, strWhat + "：期望计划就绪，实际 " + plan.m_strCode + "/" +
                             plan.m_strMessage);
    if (plan.m_bReady) {
        check(meta.putGeneric(MetaState::cfMeta(), plan.m_strKey, plan.m_strValue),
              strWhat + "：落盘");
    }
}

void expectGate(const AiProjectActivationEvaluation &evaluation, bool bAllowed,
                const std::string &strCode, const std::string &strWhat) {
    check(evaluation.m_bAllowed == bAllowed && evaluation.m_strCode == strCode,
          strWhat + "：期望 " + (bAllowed ? "allowed" : "denied") + "/" + strCode +
              "，实际 " + (evaluation.m_bAllowed ? "allowed" : "denied") + "/" +
              evaluation.m_strCode);
}

void testKeyAndConfig() {
    check(aiProjectActivationKey(kProject) ==
              std::string(kAiProjectActivationPrefix) + encodeSegment(kProject),
          "键：前缀 + encodeSegment");
    check(aiProjectActivationKey("").empty() &&
              aiProjectActivationKey("bad/project").empty() &&
              aiProjectActivationKey(std::string(201u, 'x')).empty(),
          "键：非法项目返回空串");
    check(isAiProjectActivationProjectId(kProject), "项目：合法");
    check(!isAiProjectActivationProjectId(kOtherProject + "/x"), "项目：拒绝斜杠");

    check(isCanonicalAiProjectActivationGeneration("7"), "generation：'7' 合法");
    check(!isCanonicalAiProjectActivationGeneration("0") &&
              !isCanonicalAiProjectActivationGeneration("07") &&
              !isCanonicalAiProjectActivationGeneration("18446744073709551616"),
          "generation：拒绝非规范值");
    check(isAiProjectActivationSha256(digestOf('a')), "SHA：64hex 合法");
    check(!isAiProjectActivationSha256(std::string(64u, 'A')), "SHA：拒绝大写");

    const AiProjectConfigSnapshot config = makeConfig();
    check(aiProjectConfigDigest(config) == config.m_strSha256,
          "配置摘要：由规范契约字段派生");
    AiProjectConfigSnapshot changed = config;
    changed.m_strModel = "gpt-other";
    check(aiProjectConfigDigest(changed) != config.m_strSha256,
          "配置摘要：模型变化即变化");

    AiProjectConfigSnapshot parsed;
    std::string strMessage;
    check(parseAiProjectConfigRecord(configJson(config), parsed, strMessage),
          "配置解析：合法 cv28 记录 " + strMessage);
    check(parsed.m_u64Revision == 2 && parsed.m_strBaseUrl == kOpenAiNamedBaseUrl &&
              parsed.m_strProtocol == kOpenAiChatCompletionsProtocol &&
              parsed.m_strOutputMode == kOpenAiOutputModePromptJson &&
              parsed.m_strChatTokenField == kOpenAiChatTokenFieldMaxTokens &&
              parsed.m_strSha256 == config.m_strSha256,
          "配置解析：字段与摘要逐字往返");
    check(aiProjectConfigFirstReleaseCompatible(parsed, strMessage),
          "配置策略：R4 Chat/prompt_json/max_tokens 通过");

    Json jsConfig = parseJsonStrict(configJson(config), "config");
    jsConfig["extra"] = true;
    check(!parseAiProjectConfigRecord(canonicalJson(jsConfig), parsed, strMessage),
          "配置解析：拒绝未知键");
    jsConfig = parseJsonStrict(configJson(config), "config");
    jsConfig["schema"] = "sp_ai_openai_config_v2";
    check(!parseAiProjectConfigRecord(canonicalJson(jsConfig), parsed, strMessage),
          "配置解析：拒绝错误 schema");
    jsConfig = parseJsonStrict(configJson(config), "config");
    jsConfig["protocol"] = "other_protocol";
    check(!parseAiProjectConfigRecord(canonicalJson(jsConfig), parsed, strMessage),
          "配置解析：拒绝未知协议");
    jsConfig = parseJsonStrict(configJson(config), "config");
    jsConfig.erase("chat_token_field");
    check(!parseAiProjectConfigRecord(canonicalJson(jsConfig), parsed, strMessage),
          "配置解析：Chat 缺少 token 字段拒绝");

    AiProjectConfigSnapshot official =
        makeConfig(2, kModel, kOpenAiCanonicalBaseUrl);
    check(parseAiProjectConfigRecord(configJson(official), parsed, strMessage) &&
              !aiProjectConfigFirstReleaseCompatible(parsed, strMessage),
          "配置策略：官方端点不是首批 R4");
    AiProjectConfigSnapshot schemaMode =
        makeConfig(2, kModel, kOpenAiNamedBaseUrl, kOpenAiChatCompletionsProtocol,
                   kOpenAiOutputModeJsonSchema);
    check(parseAiProjectConfigRecord(configJson(schemaMode), parsed, strMessage) &&
              !aiProjectConfigFirstReleaseCompatible(parsed, strMessage),
          "配置策略：json_schema 不是首批 prompt_json");
    AiProjectConfigSnapshot completion =
        makeConfig(2, kModel, kOpenAiNamedBaseUrl, kOpenAiChatCompletionsProtocol,
                   kOpenAiOutputModePromptJson,
                   kOpenAiChatTokenFieldMaxCompletionTokens);
    check(parseAiProjectConfigRecord(configJson(completion), parsed, strMessage) &&
              !aiProjectConfigFirstReleaseCompatible(parsed, strMessage),
          "配置策略：max_completion_tokens 不是首批 max_tokens");
    AiProjectConfigSnapshot responses =
        makeConfig(2, kModel, kOpenAiCanonicalBaseUrl, kOpenAiProtocol,
                   kOpenAiOutputModeJsonSchema, std::string());
    check(parseAiProjectConfigRecord(configJson(responses), parsed, strMessage) &&
              !aiProjectConfigFirstReleaseCompatible(parsed, strMessage),
          "配置策略：Responses 不是首批 Chat");
}

void testRecordStrict() {
    const AiProjectConfigSnapshot config = makeConfig();
    const AiProjectActivationRecord record = makeActivation(config);
    const std::string strEncoded = encodeAiProjectActivationRecord(record);
    check(!strEncoded.empty(), "记录编码：合法记录非空");

    AiProjectActivationRecord decoded;
    std::string strMessage;
    check(parseAiProjectActivationRecord(strEncoded, kProject, decoded, strMessage),
          "记录解析：合法记录通过 " + strMessage);
    check(decoded.m_strProjectId == kProject && decoded.m_u64Revision == 1 &&
              decoded.m_strAuthorizationGeneration == "7" && decoded.m_bEnabled &&
              decoded.m_strCamera == record.m_strCamera &&
              decoded.m_vLabels.size() == 2 &&
              decoded.m_window.m_u64WindowUs == 2500000 &&
              decoded.m_window.m_u64MaxOutputTokens ==
                  kAiProjectActivationMaxOutputTokens &&
              decoded.m_evidence.m_strKind ==
                  kAiProjectActivationEvidenceKindOperatorDeclaration &&
              decoded.m_evidence.m_strArtifactSha256 == digestOf('e') &&
              decoded.m_evidence.m_i64ExpiresAtMs == 6000000,
          "记录解析：字段逐字往返");

    check(!parseAiProjectActivationRecord(strEncoded, kOtherProject, decoded, strMessage),
          "记录解析：期望项目不符拒绝");

    const auto reject = [&](const std::function<void(Json &)> &mutate,
                            const std::string &strWhat) {
        Json js = parseJsonStrict(strEncoded, "activation");
        mutate(js);
        AiProjectActivationRecord scratch;
        std::string strErr;
        check(!parseAiProjectActivationRecord(canonicalJson(js), kProject, scratch,
                                              strErr),
              strWhat);
    };
    reject([](Json &js) { js["extra"] = true; }, "记录解析：拒绝未知顶层键");
    reject([](Json &js) { js.erase("evidence"); }, "记录解析：拒绝缺失键");
    // 标注白名单可为空：未提升 clip 标签以 note 表达。
    {
        Json jsEmptyLabels = parseJsonStrict(strEncoded, "activation");
        jsEmptyLabels["labels"] = Json::array();
        AiProjectActivationRecord scratch;
        std::string strErr;
        check(parseAiProjectActivationRecord(canonicalJson(jsEmptyLabels), kProject, scratch,
                                             strErr) &&
                  scratch.m_vLabels.empty(),
              "记录解析：标注接受空标签白名单");
    }
    reject([](Json &js) { js["labels"][0]["kind"] = "attribute"; },
           "记录解析：拒绝未知标签 kind");
    reject([](Json &js) { js["labels"][0]["extra"] = true; },
           "记录解析：拒绝标签未知键");
    reject([](Json &js) { js["window"]["window_us"] = 60000001; },
           "记录解析：拒绝超过 60 秒标注窗口");
    reject([](Json &js) { js["window"]["max_calls_per_attempt"] = 2; },
           "记录解析：拒绝每次尝试多次调用");
    reject([](Json &js) { js["window"]["max_output_tokens"] = 4097; },
           "记录解析：拒绝超过输出 token 上限");
    reject([](Json &js) { js["window"]["max_output_tokens"] = 0; },
           "记录解析：拒绝零输出 token 预算");
    reject([](Json &js) { js["window"]["input_mode"] = "video"; },
           "记录解析：拒绝非图像输入");
    reject([](Json &js) { js["authorization_generation"] = "07"; },
           "记录解析：拒绝非规范 generation");
    reject([](Json &js) { js["revision"] = 0; }, "记录解析：拒绝零 revision");
    reject([](Json &js) { js["profile"]["kind"] = "qc"; },
           "记录解析：拒绝非标注 Profile");
    reject([](Json &js) { js["camera"] = ""; }, "记录解析：拒绝空相机");
    reject([](Json &js) { js["config"]["output_mode"] = kOpenAiOutputModeJsonSchema; },
           "记录解析：拒绝非 prompt_json 绑定");
    reject([](Json &js) { js["config"]["sha256"] = std::string(64u, 'A'); },
           "记录解析：拒绝大写配置摘要");
    reject([](Json &js) { js["worker"]["credential_generation"] = "04"; },
           "记录解析：拒绝非规范凭据 generation");
    reject([](Json &js) { js["worker"]["credential_generation"] = "4"; },
           "记录解析：拒绝与登记 revision 不一致的 generation");
    reject([](Json &js) {
               js["evidence"]["source"] = "synthetic_model_call";
           },
           "记录解析：拒绝非本地管理员 attestation");
    reject([](Json &js) {
               js["evidence"]["kind"] = "witnessed_probe";
           },
           "记录解析：拒绝把声明伪装成 witnessed probe");
    reject([](Json &js) { js["evidence"]["artifact_sha256"] = std::string(64u, 'A'); },
           "记录解析：拒绝非规范证据 artifact SHA");
    reject([](Json &js) { js["evidence"]["expires_at_ms"] = 1000; },
           "记录解析：拒绝到期不晚于签发");
    reject([](Json &js) { js["evidence"]["expires_at_ms"] = 1000 + 3000000000LL; },
           "记录解析：拒绝超过证据有效期上限");
    reject([](Json &js) { js["evidence"]["base_url"] = kOpenAiCanonicalBaseUrl; },
           "记录解析：拒绝非 R4 证据端点");

    AiProjectActivationRecord wide = record;
    wide.m_window.m_u64WindowUs = 15949000;
    check(!encodeAiProjectActivationRecord(wide).empty() &&
              parseAiProjectActivationRecord(encodeAiProjectActivationRecord(wide),
                                             kProject, decoded, strMessage) &&
              decoded.m_window.m_u64WindowUs == 15949000,
          "记录解析：15.949 秒标注窗口接受");
    wide.m_window.m_u64WindowUs = kAiProjectActivationAnnotationMaxWindowUs;
    check(!encodeAiProjectActivationRecord(wide).empty(),
          "记录解析：恰好 60 秒标注窗口接受");
    wide.m_window.m_u64WindowUs = kAiProjectActivationAnnotationMaxWindowUs + 1;
    check(!validateAiProjectActivationRecord(wide, kProject, strMessage) &&
              strMessage == "标注窗口必须为正且不超过 60 秒",
          "记录校验：60 秒以上使用标注专用拒绝文案");
    AiProjectActivationRecord qcShort = record;
    qcShort.m_strProfileKind = kAiProjectActivationProfileKindQc;
    qcShort.m_strProfileId = "profile-qc";
    qcShort.m_vLabels.clear();
    qcShort.m_window.m_u64WindowUs = 5000001;
    check(!validateAiProjectActivationRecord(qcShort, kProject, strMessage,
                                             AiProjectActivationPurpose::kQc),
          "记录校验：QC 短窗仍以 5 秒为界");

    check(!parseAiProjectActivationRecord(std::string(17000u, 'x'), kProject, decoded,
                                          strMessage),
          "记录解析：超过字节上限拒绝");
    check(!parseAiProjectActivationRecord("{}", kProject, decoded, strMessage),
          "记录解析：空对象拒绝");

    AiProjectActivationRecord invalid = record;
    invalid.m_strProjectId = "bad/project";
    check(encodeAiProjectActivationRecord(invalid).empty(), "记录编码：拒绝非法项目");
    invalid = record;
    invalid.m_vLabels.clear();
    check(!encodeAiProjectActivationRecord(invalid).empty(),
          "记录编码：标注接受空标签白名单");
    invalid = record;
    invalid.m_window.m_u64MaxCallsPerAttempt = 2;
    check(encodeAiProjectActivationRecord(invalid).empty(),
          "记录编码：拒绝多次调用窗口");
}

void testDurableReadAndCas() {
    const auto pathRoot = makeRoot("cas");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    const AiProjectConfigSnapshot config = makeConfig();
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-activation-cas");
        meta.open();

        const AiProjectActivationReadResult absent =
            readAiProjectActivation(meta, kProject);
        check(absent.m_eStatus == AiProjectActivationReadStatus::kAbsent &&
                  absent.m_strCode == kAiProjectActivationCodeAbsent,
              "读取：未写入 -> absent");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeAbsent, "门禁：未写入 -> absent");

        seedConfig(meta, config);
        seedWorker(meta);
        AiProjectActivationRecord record = makeActivation(config);
        const AiProjectActivationWritePlan initial =
            planAiProjectActivationWrite(std::nullopt, record, 0);
        applyPlan(meta, initial, "CAS：首次写入");
        check(initial.m_strKey == aiProjectActivationKey(kProject),
              "CAS：计划键精确");
        check(readAiProjectActivation(meta, kProject).m_eStatus ==
                  AiProjectActivationReadStatus::kOk,
              "读取：首次写入后可读");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), true,
                   kAiProjectActivationCodeAllowed, "门禁：完整绑定放行");

        const std::string raw1 = rawOf(meta, aiProjectActivationKey(kProject));
        const AiProjectActivationWritePlan stale =
            planAiProjectActivationWrite(raw1, record, 0);
        check(!stale.m_bReady &&
                  stale.m_strCode == kAiProjectActivationCodeWriteConflict,
              "CAS：过期期望 revision 冲突");
        const AiProjectActivationWritePlan dup =
            planAiProjectActivationWrite(raw1, record, 1);
        check(!dup.m_bReady &&
                  dup.m_strCode == kAiProjectActivationCodeWriteForbidden,
              "CAS：revision 未前进拒绝");

        AiProjectActivationRecord next = record;
        next.m_u64Revision = 2;
        const AiProjectActivationWritePlan update =
            planAiProjectActivationWrite(raw1, next, 1);
        applyPlan(meta, update, "CAS：revision 前进");

        AiProjectActivationRecord changedGeneration = next;
        changedGeneration.m_u64Revision = 3;
        changedGeneration.m_strAuthorizationGeneration = "8";
        const std::string raw2 = rawOf(meta, aiProjectActivationKey(kProject));
        const AiProjectActivationWritePlan generationPlan =
            planAiProjectActivationWrite(raw2, changedGeneration, 2);
        check(generationPlan.m_bReady &&
                  generationPlan.m_strCode == kAiProjectActivationCodeWriteReady &&
                  generationPlan.m_strPolicyDigest ==
                      aiProjectActivationPolicyDigest(next),
              "CAS：新代际是全新批准且材料摘要可单独比较");

        AiProjectActivationRecord regressedGeneration = next;
        regressedGeneration.m_u64Revision = 3;
        regressedGeneration.m_strAuthorizationGeneration = "6";
        const AiProjectActivationWritePlan regressionPlan =
            planAiProjectActivationWrite(raw2, regressedGeneration, 2);
        check(!regressionPlan.m_bReady &&
                  regressionPlan.m_strCode == kAiProjectActivationCodeWriteForbidden,
              "CAS：authorization generation 不得回退");

        AiProjectActivationRecord otherProject = makeActivation(config, kOtherProject);
        otherProject.m_u64Revision = 3;
        const AiProjectActivationWritePlan crossProject =
            planAiProjectActivationWrite(raw2, otherProject, 2);
        check(!crossProject.m_bReady &&
                  crossProject.m_strCode == kAiProjectActivationCodeWriteInvalid,
              "CAS：跨项目记录不得覆盖");

        AiProjectActivationRecord badEvidence = next;
        badEvidence.m_u64Revision = 3;
        badEvidence.m_evidence.m_strModel = "another-model";
        const AiProjectActivationWritePlan evidencePlan =
            planAiProjectActivationWrite(raw2, badEvidence, 2);
        check(!evidencePlan.m_bReady &&
                  evidencePlan.m_strCode == kAiProjectActivationCodeEvidenceDrift,
              "CAS：证据漂移拒绝写入");

        meta.close();
    }
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-activation-reopen");
        meta.open();
        const AiProjectActivationReadResult reopened =
            readAiProjectActivation(meta, kProject);
        check(reopened.m_eStatus == AiProjectActivationReadStatus::kOk &&
                  reopened.m_record.m_u64Revision == 2,
              "重开：记录与 revision 持久");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), true,
                   kAiProjectActivationCodeAllowed, "重开：门禁仍放行");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testWideAnnotationWindowReplay() {
    const auto pathRoot = makeRoot("wide-annotation");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    const AiProjectConfigSnapshot config = makeConfig();
    const std::string strWideDigest = [] {
        AiProjectActivationRecord record = makeActivation(makeConfig());
        record.m_window.m_u64WindowUs = 15949000;
        return aiProjectActivationPolicyDigest(record);
    }();
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-activation-wide");
        meta.open();
        seedConfig(meta, config);
        seedWorker(meta);
        AiProjectActivationRecord wide = makeActivation(config);
        wide.m_window.m_u64WindowUs = 15949000;
        applyPlan(meta, planAiProjectActivationWrite(std::nullopt, wide, 0),
                  "宽窗：首次写入 15.949 秒标注授权");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), true,
                   kAiProjectActivationCodeAllowed, "宽窗：15.949 秒授权放行");
        check(aiProjectActivationPolicyDigest(wide) == strWideDigest,
              "宽窗：材料摘要包含批准窗口");
        check(aiProjectActivationAnnotationWindowValid(wide, 0, 15949000, 15949000),
              "宽窗：0..整集且不超过批准窗口接受");
        check(!aiProjectActivationAnnotationWindowValid(wide, 0, 15949001, 15949000),
              "宽窗：窗口超出集时长拒绝");
        check(!aiProjectActivationAnnotationWindowValid(wide, 0, 16000000, 20000000),
              "宽窗：窗口超过批准授权范围拒绝");
        check(aiProjectActivationAnnotationWindowValid(wide, 1000000, 2000000, 15949000),
              "宽窗：历史短窗仍按范围接受，不要求等于整集");
        check(kAiProjectActivationAnnotationMaxWindowUs == 60000000ULL &&
                  kAiProjectActivationMaxWindowUs == 5000000ULL,
              "宽窗：标注 60 秒上限与 QC 5 秒上限分离");
        meta.close();
    }
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-activation-wide-replay");
        meta.open();
        const AiProjectActivationReadResult replayed =
            readAiProjectActivation(meta, kProject);
        check(replayed.m_eStatus == AiProjectActivationReadStatus::kOk &&
                  replayed.m_record.m_window.m_u64WindowUs == 15949000 &&
                  replayed.m_record.m_window.m_u64MaxOutputTokens == 4096,
              "宽窗：重启后记录窗口与预算持久");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), true,
                   kAiProjectActivationCodeAllowed, "宽窗：重启后门禁仍放行");
        check(aiProjectActivationPolicyDigest(replayed.m_record) == strWideDigest,
              "宽窗：重启后材料摘要逐字不变");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testRevocationAndListing() {
    const auto pathRoot = makeRoot("revoke");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    const AiProjectConfigSnapshot config = makeConfig();
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-activation-revoke");
        meta.open();
        seedConfig(meta, config);
        seedWorker(meta);
        AiProjectActivationRecord record = makeActivation(config);
        applyPlan(meta, planAiProjectActivationWrite(std::nullopt, record, 0),
                  "撤销：预置激活");
        const std::string raw1 = rawOf(meta, aiProjectActivationKey(kProject));

        const AiProjectActivationWritePlan staleRevoke =
            planAiProjectActivationRevoke(raw1, kProject, 0);
        check(!staleRevoke.m_bReady &&
                  staleRevoke.m_strCode == kAiProjectActivationCodeWriteConflict,
              "撤销：过期 revision 冲突");

        const AiProjectActivationWritePlan revoke =
            planAiProjectActivationRevoke(raw1, kProject, 1);
        applyPlan(meta, revoke, "撤销：CAS 落盘");
        check(revoke.m_strCode == kAiProjectActivationCodeRevokeReady,
              "撤销：计划码稳定");
        AiProjectActivationRecord disabled;
        std::string strMessage;
        check(parseAiProjectActivationRecord(revoke.m_strValue, kProject, disabled,
                                             strMessage) &&
                  !disabled.m_bEnabled && disabled.m_u64Revision == 2 &&
                  disabled.m_strAuthorizationGeneration == "7",
              "撤销：保留 generation 且 revision 前进");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeDisabled, "撤销：门禁阻断新许可");
        const AiProjectActivationEvaluation disabledEvaluation =
            evaluateProjectAiActivation(meta, kProject, kNowMs);
        check(disabledEvaluation.m_strPolicyDigest ==
                  aiProjectActivationPolicyDigest(record),
              "撤销：门禁仍返回原材料摘要供审计/清理");
        check(revoke.m_strPolicyDigest ==
                  aiProjectActivationPolicyDigest(record),
              "撤销：材料策略摘要不变");

        const std::string raw2 = rawOf(meta, aiProjectActivationKey(kProject));
        const AiProjectActivationWritePlan again =
            planAiProjectActivationRevoke(raw2, kProject, 2);
        check(!again.m_bReady &&
                  again.m_strCode == kAiProjectActivationCodeRevokeNotActive,
              "撤销：重复撤销不激活");

        AiProjectActivationRecord reenable = disabled;
        reenable.m_u64Revision = 3;
        reenable.m_bEnabled = true;
        const AiProjectActivationWritePlan reenablePlan =
            planAiProjectActivationWrite(raw2, reenable, 2);
        check(!reenablePlan.m_bReady &&
                  reenablePlan.m_strCode == kAiProjectActivationCodeWriteForbidden,
              "撤销：同代际不得重新启用");

        AiProjectActivationRecord freshReenable = disabled;
        freshReenable.m_u64Revision = 3;
        freshReenable.m_strAuthorizationGeneration = "8";
        freshReenable.m_bEnabled = true;
        const AiProjectActivationWritePlan freshReenablePlan =
            planAiProjectActivationWrite(raw2, freshReenable, 2);
        check(freshReenablePlan.m_bReady &&
                  freshReenablePlan.m_strCode ==
                      kAiProjectActivationCodeWriteReady,
              "撤销：严格更大的新代际可重新批准启用");

        AiProjectActivationRecord second = makeActivation(config, kOtherProject);
        applyPlan(meta, planAiProjectActivationWrite(std::nullopt, second, 0),
                  "枚举：预置第二个项目");
        const AiProjectActivationPage page1 = listAiProjectActivations(meta, "", 1);
        check(page1.m_bOk && page1.m_vEntries.size() == 1 && page1.m_bHasMore,
              "枚举：有界第一页");
        const std::string after = page1.m_vEntries.empty()
                                      ? std::string()
                                      : page1.m_vEntries.front().m_strKey;
        const AiProjectActivationPage page2 = listAiProjectActivations(meta, after, 8);
        check(page2.m_bOk && page2.m_vEntries.size() == 1 && !page2.m_bHasMore,
              "枚举：第二页结束");
        bool bDisabledSeen = false;
        bool bEnabledSeen = false;
        for (const auto &summary : page1.m_vEntries) {
            if (summary.m_strProjectId == kProject) {
                bDisabledSeen = summary.m_bValid && !summary.m_bEnabled &&
                                summary.m_u64Revision == 2;
            }
        }
        for (const auto &summary : page2.m_vEntries) {
            if (summary.m_strProjectId == kOtherProject) {
                bEnabledSeen = summary.m_bValid && summary.m_bEnabled;
            }
        }
        check(bDisabledSeen && bEnabledSeen,
              "枚举：停用记录仍可枚举，启用记录同时出现");

        const std::string strBadProject = idOf('c');
        const std::string strBadKey = aiProjectActivationKey(strBadProject);
        putValue(meta, strBadKey, "{", "枚举：预置损坏记录");
        const AiProjectActivationPage all = listAiProjectActivations(meta, "", 8);
        bool bInvalidSeen = false;
        for (const auto &summary : all.m_vEntries) {
            if (summary.m_strKey == strBadKey && !summary.m_bValid) bInvalidSeen = true;
        }
        check(all.m_bOk && bInvalidSeen, "枚举：损坏项保留给清理");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testMaterialPolicyDigestAndDrift() {
    const auto pathRoot = makeRoot("material");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    const AiProjectConfigSnapshot config = makeConfig();
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-activation-material");
        meta.open();
        seedConfig(meta, config);
        seedWorker(meta);
        AiProjectActivationRecord record = makeActivation(config);
        applyPlan(meta, planAiProjectActivationWrite(std::nullopt, record, 0),
                  "材料：预置激活");
        const std::string raw1 = rawOf(meta, aiProjectActivationKey(kProject));
        const std::string digest = aiProjectActivationPolicyDigest(record);
        check(!digest.empty(), "材料摘要：合法记录非空");

        AiProjectActivationRecord revisionOnly = record;
        revisionOnly.m_u64Revision = 99;
        check(aiProjectActivationPolicyDigest(revisionOnly) == digest,
              "材料摘要：不包含记录 revision");
        AiProjectActivationRecord generationOnly = record;
        generationOnly.m_strAuthorizationGeneration = "8";
        check(aiProjectActivationPolicyDigest(generationOnly) == digest,
              "材料摘要：不包含 authorization generation");
        AiProjectActivationRecord disabledOnly = record;
        disabledOnly.m_bEnabled = false;
        check(aiProjectActivationPolicyDigest(disabledOnly) == digest,
              "材料摘要：不包含 enabled（撤销不改变同意范围）");
        AiProjectActivationRecord evidenceOnly = record;
        evidenceOnly.m_evidence.m_strAttestedBy = "other-admin";
        evidenceOnly.m_evidence.m_i64AttestedAtMs = 2000;
        evidenceOnly.m_evidence.m_i64ExpiresAtMs = 7000000;
        evidenceOnly.m_evidence.m_strArtifactSha256 = digestOf('f');
        check(aiProjectActivationPolicyDigest(evidenceOnly) == digest,
              "材料摘要：不含证据时间/TTL/by/artifact；artifact 由同代际刷新单独冻结");

        const AiProjectConfigSnapshot otherConfig = makeConfig(2, "gpt-other");
        using Mutator = std::function<void(AiProjectActivationRecord &)>;
        std::vector<std::pair<std::string, Mutator>> vMaterialCases;
        vMaterialCases.emplace_back("相机", [](AiProjectActivationRecord &candidate) {
            candidate.m_strCamera = "observation.images.side_0_rgb";
        });
        vMaterialCases.emplace_back("标签 ID", [](AiProjectActivationRecord &candidate) {
            candidate.m_vLabels[0].m_strLabelId = "place_object";
        });
        vMaterialCases.emplace_back("标签 kind", [](AiProjectActivationRecord &candidate) {
            candidate.m_vLabels[0].m_strKind = kAiProjectActivationLabelKindPoint;
        });
        vMaterialCases.emplace_back("窗口", [](AiProjectActivationRecord &candidate) {
            candidate.m_window.m_u64WindowUs = 3000000;
        });
        vMaterialCases.emplace_back("输出预算", [](AiProjectActivationRecord &candidate) {
            candidate.m_window.m_u64MaxOutputTokens = 128;
        });
        vMaterialCases.emplace_back("Profile", [](AiProjectActivationRecord &candidate) {
            candidate.m_strProfileId = "profile-annotation-b";
        });
        vMaterialCases.emplace_back("配置 revision",
                                    [](AiProjectActivationRecord &candidate) {
            candidate.m_config.m_u64Revision = 3;
        });
        vMaterialCases.emplace_back(
            "配置模型/摘要", [otherConfig](AiProjectActivationRecord &candidate) {
                candidate.m_config = configBindingOf(otherConfig);
                candidate.m_evidence.m_strModel = otherConfig.m_strModel;
                candidate.m_evidence.m_strConfigSha256 = otherConfig.m_strSha256;
            });
        vMaterialCases.emplace_back("Worker 登记 ID",
                                    [](AiProjectActivationRecord &candidate) {
            candidate.m_worker.m_strRegistrationId = kOtherRegistrationId;
        });
        vMaterialCases.emplace_back(
            "Worker revision/凭据 generation",
            [](AiProjectActivationRecord &candidate) {
                candidate.m_worker.m_u64RegistrationRevision = 4;
                candidate.m_worker.m_strCredentialGeneration = "4";
                candidate.m_evidence.m_strCredentialGeneration = "4";
            });

        for (const auto &item : vMaterialCases) {
            AiProjectActivationRecord candidate = record;
            candidate.m_u64Revision = 2;
            item.second(candidate);
            check(aiProjectActivationPolicyDigest(candidate) != digest,
                  "材料摘要：" + item.first + " 变化");
            const AiProjectActivationWritePlan plan =
                planAiProjectActivationWrite(raw1, candidate, 1);
            check(!plan.m_bReady &&
                      plan.m_strCode ==
                          kAiProjectActivationCodeWriteMaterialDrift,
                  "同代际材料漂移拒绝：" + item.first);
        }

        AiProjectActivationRecord badRevoke = record;
        badRevoke.m_u64Revision = 2;
        badRevoke.m_bEnabled = false;
        badRevoke.m_strCamera = "observation.images.side_0_rgb";
        const AiProjectActivationWritePlan badRevokePlan =
            planAiProjectActivationWrite(raw1, badRevoke, 1);
        check(!badRevokePlan.m_bReady &&
                  badRevokePlan.m_strCode ==
                      kAiProjectActivationCodeWriteMaterialDrift,
              "同代际撤销：不得同时改变材料范围");

        AiProjectActivationRecord reordered = record;
        std::swap(reordered.m_vLabels[0], reordered.m_vLabels[1]);
        reordered.m_u64Revision = 2;
        check(aiProjectActivationPolicyDigest(reordered) != digest,
              "材料摘要：标签顺序也算材料字节");
        const AiProjectActivationWritePlan reorderPlan =
            planAiProjectActivationWrite(raw1, reordered, 1);
        check(!reorderPlan.m_bReady &&
                  reorderPlan.m_strCode ==
                      kAiProjectActivationCodeWriteMaterialDrift,
              "同代际：标签顺序变化也需新代际");

        AiProjectActivationRecord overBudget = record;
        overBudget.m_window.m_u64MaxOutputTokens = 4097;
        check(encodeAiProjectActivationRecord(overBudget).empty(),
              "输出预算：4097 超过显式 4096 上限");
        AiProjectActivationRecord exactBudget = record;
        exactBudget.m_u64Revision = 2;
        exactBudget.m_window.m_u64MaxOutputTokens = kAiProjectActivationMaxOutputTokens;
        check(planAiProjectActivationWrite(raw1, exactBudget, 1).m_bReady,
              "输出预算：恰好 4096 是显式上线限制而非试验结论");

        AiProjectActivationRecord refresh = record;
        refresh.m_u64Revision = 2;
        refresh.m_evidence.m_strAttestedBy = "local-admin-2";
        refresh.m_evidence.m_i64AttestedAtMs = 2000;
        refresh.m_evidence.m_i64ExpiresAtMs = 7000000;
        check(aiProjectActivationPolicyDigest(refresh) == digest,
              "等价刷新：材料摘要不变");
        const AiProjectActivationWritePlan refreshPlan =
            planAiProjectActivationWrite(raw1, refresh, 1);
        check(refreshPlan.m_bReady && refreshPlan.m_strPolicyDigest == digest,
              "同代际：等价 attestation 时间/by 刷新允许");

        AiProjectActivationRecord artifactDrift = refresh;
        artifactDrift.m_evidence.m_strArtifactSha256 = digestOf('f');
        const AiProjectActivationWritePlan artifactDriftPlan =
            planAiProjectActivationWrite(raw1, artifactDrift, 1);
        check(!artifactDriftPlan.m_bReady &&
                  artifactDriftPlan.m_strCode ==
                      kAiProjectActivationCodeEvidenceDrift,
              "同代际刷新：证据 artifact 变化拒绝，需新代际重新批准");

        AiProjectActivationRecord evidenceDrift = refresh;
        evidenceDrift.m_evidence.m_strModel = "another-model";
        const AiProjectActivationWritePlan evidenceDriftPlan =
            planAiProjectActivationWrite(raw1, evidenceDrift, 1);
        check(!evidenceDriftPlan.m_bReady &&
                  evidenceDriftPlan.m_strCode ==
                      kAiProjectActivationCodeEvidenceDrift,
              "同代际刷新：证据绑定改变拒绝");

        AiProjectActivationRecord fresh = record;
        fresh.m_u64Revision = 2;
        fresh.m_strAuthorizationGeneration = "8";
        fresh.m_strCamera = "observation.images.side_0_rgb";
        const std::string freshDigest = aiProjectActivationPolicyDigest(fresh);
        check(freshDigest != digest, "新代际：允许材料变化并产生新区摘要");
        const AiProjectActivationWritePlan freshPlan =
            planAiProjectActivationWrite(raw1, fresh, 1);
        check(freshPlan.m_bReady && freshPlan.m_strPolicyDigest == freshDigest,
              "新代际：材料变化需全新批准");
        applyPlan(meta, freshPlan, "材料：新代际批准");
        const AiProjectActivationEvaluation allowed =
            evaluateProjectAiActivation(meta, kProject, kNowMs);
        expectGate(allowed, true, kAiProjectActivationCodeAllowed,
                   "新代际：门禁放行");
        check(allowed.m_strPolicyDigest == freshDigest,
              "路由下一步契约：门禁返回可绑定的材料摘要");

        const std::string raw2 = rawOf(meta, aiProjectActivationKey(kProject));
        AiProjectActivationRecord regressed = fresh;
        regressed.m_u64Revision = 3;
        regressed.m_strAuthorizationGeneration = "7";
        const AiProjectActivationWritePlan regressionPlan =
            planAiProjectActivationWrite(raw2, regressed, 2);
        check(!regressionPlan.m_bReady &&
                  regressionPlan.m_strCode ==
                      kAiProjectActivationCodeWriteForbidden,
              "新代际：不得回退到旧 generation");

        AiProjectActivationRecord revoked = fresh;
        revoked.m_u64Revision = 3;
        revoked.m_bEnabled = false;
        const AiProjectActivationWritePlan revokePlan =
            planAiProjectActivationWrite(raw2, revoked, 2);
        check(revokePlan.m_bReady && revokePlan.m_strPolicyDigest == freshDigest,
              "撤销：同代际允许且材料摘要不变");
        applyPlan(meta, revokePlan, "材料：撤销");
        const std::string raw3 = rawOf(meta, aiProjectActivationKey(kProject));

        AiProjectActivationRecord sameGenerationEnable = revoked;
        sameGenerationEnable.m_u64Revision = 4;
        sameGenerationEnable.m_bEnabled = true;
        const AiProjectActivationWritePlan sameGenerationPlan =
            planAiProjectActivationWrite(raw3, sameGenerationEnable, 3);
        check(!sameGenerationPlan.m_bReady &&
                  sameGenerationPlan.m_strCode ==
                      kAiProjectActivationCodeWriteForbidden,
              "撤销：同代际不得重新启用");

        AiProjectActivationRecord freshEnable = revoked;
        freshEnable.m_u64Revision = 4;
        freshEnable.m_strAuthorizationGeneration = "9";
        freshEnable.m_bEnabled = true;
        const AiProjectActivationWritePlan freshEnablePlan =
            planAiProjectActivationWrite(raw3, freshEnable, 3);
        check(freshEnablePlan.m_bReady &&
                  freshEnablePlan.m_strPolicyDigest == freshDigest,
              "撤销：仅严格更大的新代际可重新批准启用");
        applyPlan(meta, freshEnablePlan, "材料：新代际重新启用");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), true,
                   kAiProjectActivationCodeAllowed,
                   "撤销：新代际重新批准后门禁恢复放行");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testGateDriftAndEvidence() {
    const auto pathRoot = makeRoot("gate");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-activation-gate");
        meta.open();
        const AiProjectConfigSnapshot config = makeConfig();
        const AiProjectActivationRecord record = makeActivation(config);
        seedConfig(meta, config);
        seedWorker(meta);
        applyPlan(meta, planAiProjectActivationWrite(std::nullopt, record, 0),
                  "门禁：预置激活");
        const std::string strActivationKey = aiProjectActivationKey(kProject);
        const std::string strConfigKey = kOpenAiConfigCurrentKey;
        const std::string strWorkerKey = aiWorkerRegistrationKey(kRegistrationId);

        const AiProjectActivationEvaluation baseline =
            evaluateProjectAiActivation(meta, kProject, kNowMs);
        expectGate(baseline, true, kAiProjectActivationCodeAllowed,
                   "门禁：基线放行");
        check(baseline.m_strPolicyDigest ==
                  aiProjectActivationPolicyDigest(record),
              "门禁：基线返回材料摘要");

        expectGate(evaluateProjectAiActivation(meta, kProject, 0), false,
                   kAiProjectActivationCodeContextInvalid, "门禁：缺少可信时间");
        expectGate(evaluateProjectAiActivation(meta, kOtherProject, kNowMs), false,
                   kAiProjectActivationCodeAbsent, "门禁：跨项目 absent");

        removeKey(meta, strConfigKey, "门禁：删除当前配置");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeConfigMissing, "门禁：配置缺失");
        putValue(meta, strConfigKey, "{", "门禁：损坏配置");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeConfigInvalid, "门禁：配置损坏");

        const AiProjectConfigSnapshot driftRevision = makeConfig(3);
        seedConfig(meta, driftRevision);
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeConfigDrift, "门禁：配置 revision 漂移");
        const AiProjectConfigSnapshot driftModel = makeConfig(2, "gpt-other");
        seedConfig(meta, driftModel);
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeConfigDrift, "门禁：配置模型/摘要漂移");

        const AiProjectConfigSnapshot policySchema =
            makeConfig(2, kModel, kOpenAiNamedBaseUrl,
                       kOpenAiChatCompletionsProtocol, kOpenAiOutputModeJsonSchema);
        seedConfig(meta, policySchema);
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodePolicyDrift, "门禁：输出模式策略漂移");
        const AiProjectConfigSnapshot policyOfficial =
            makeConfig(2, kModel, kOpenAiCanonicalBaseUrl);
        seedConfig(meta, policyOfficial);
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodePolicyDrift, "门禁：端点策略漂移");

        AiProjectConfigSnapshot budgetLow = makeConfig();
        budgetLow.m_optMaxOutputWindowTokens = 1024;
        budgetLow.m_strSha256 = aiProjectConfigDigest(budgetLow);
        seedConfig(meta, budgetLow);
        AiProjectActivationRecord overDeclaredBudget = makeActivation(budgetLow);
        overDeclaredBudget.m_window.m_u64MaxOutputTokens = 4096;
        putValue(meta, strActivationKey,
                 encodeAiProjectActivationRecord(overDeclaredBudget),
                 "门禁：预置超过配置声明输出预算的激活");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodePolicyDrift,
                   "门禁：单任务预算超过 max_output_window_tokens");
        AiProjectConfigSnapshot budgetHigh = makeConfig();
        budgetHigh.m_optMaxOutputWindowTokens = 4096;
        budgetHigh.m_strSha256 = aiProjectConfigDigest(budgetHigh);
        seedConfig(meta, budgetHigh);
        AiProjectActivationRecord withinDeclaredBudget = makeActivation(budgetHigh);
        withinDeclaredBudget.m_window.m_u64MaxOutputTokens = 4096;
        putValue(meta, strActivationKey,
                 encodeAiProjectActivationRecord(withinDeclaredBudget),
                 "门禁：预置等于配置声明输出预算的激活");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), true,
                   kAiProjectActivationCodeAllowed,
                   "门禁：预算等于 max_output_window_tokens 放行");
        seedConfig(meta, config);
        putValue(meta, strActivationKey, encodeAiProjectActivationRecord(record),
                 "门禁：恢复基线配置与激活");

        removeKey(meta, strWorkerKey, "门禁：删除登记");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeWorkerMissing, "门禁：Worker 登记缺失");
        seedWorker(meta, false, 3);
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeWorkerDisabled, "门禁：Worker 登记停用");
        seedWorker(meta, true, 4);
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeWorkerDrift, "门禁：登记 revision 漂移");
        seedWorker(meta, true, 3, kOtherProject);
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeWorkerDrift, "门禁：登记项目漂移");
        putValue(meta, strWorkerKey, "{", "门禁：损坏登记");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeWorkerInvalid, "门禁：登记损坏");
        seedWorker(meta);

        AiProjectActivationRecord expired = record;
        expired.m_evidence.m_i64ExpiresAtMs = kNowMs;
        putValue(meta, strActivationKey, encodeAiProjectActivationRecord(expired),
                 "门禁：预置到期证据");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeEvidenceExpired, "门禁：证据到期");
        AiProjectActivationRecord notYet = record;
        notYet.m_evidence.m_i64AttestedAtMs = kNowMs + 1000;
        notYet.m_evidence.m_i64ExpiresAtMs = kNowMs + 2000;
        putValue(meta, strActivationKey, encodeAiProjectActivationRecord(notYet),
                 "门禁：预置未来证据");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeEvidenceNotYetValid, "门禁：证据尚未生效");
        AiProjectActivationRecord evidenceDrift = record;
        evidenceDrift.m_evidence.m_strModel = "another-model";
        putValue(meta, strActivationKey,
                 encodeAiProjectActivationRecord(evidenceDrift),
                 "门禁：预置证据模型漂移");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeEvidenceDrift, "门禁：证据模型漂移");
        AiProjectActivationRecord credentialDrift = record;
        credentialDrift.m_evidence.m_strCredentialGeneration = "4";
        putValue(meta, strActivationKey,
                 encodeAiProjectActivationRecord(credentialDrift),
                 "门禁：预置证据 generation 漂移");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeEvidenceDrift,
                   "门禁：证据凭据 generation 漂移");
        putValue(meta, strActivationKey, encodeAiProjectActivationRecord(record),
                 "门禁：恢复激活");

        putValue(meta, kAiFeatureKey,
                 canonicalJson(Json{{"schema", kAiFeatureSchema},
                                    {"revision", 1},
                                    {"profile_enabled", true},
                                    {"annotation_enabled", true},
                                    {"qc_enabled", true},
                                    {"updated_at_ms", 1000},
                                    {"updated_by", "admin"}}),
                 "门禁：预置旧全局 AI 特性门");
        removeKey(meta, strActivationKey, "门禁：删除激活记录");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeAbsent,
                   "门禁：旧全局门不得替代项目激活");

        putValue(meta, strActivationKey, "{", "门禁：损坏激活记录");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeInvalid, "门禁：损坏记录 invalid");
        putValue(meta, strActivationKey, std::string(17000u, 'x'),
                 "门禁：超限激活记录");
        expectGate(evaluateProjectAiActivation(meta, kProject, kNowMs), false,
                   kAiProjectActivationCodeInvalid, "门禁：超限记录 invalid");

        meta.failNextScanForTest();
        const AiProjectActivationReadResult storageError =
            readAiProjectActivation(meta, kProject);
        check(storageError.m_eStatus == AiProjectActivationReadStatus::kStorageError &&
                  storageError.m_strCode == kAiProjectActivationCodeStorageError,
              "读取：扫描失败 -> storage error（不回落 absent）");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testQcSyncEpisodePolicy() {
    check(std::string(kAiProjectActivationQcScopeEpisodeSync) == "episode_sync" &&
              kAiProjectActivationQcSyncCameraCount == 3,
          "同步整段：scope/段数/相机数常量固定");

    // QC 绑定只接受已验收的 deepseek 模型；使用标注测试模型会让 validate 先失败，
    // 从而掩盖 camera_keys 编码断言。
    const AiProjectConfigSnapshot config =
        makeConfig(2, kAiProjectActivationQcModel);
    AiProjectActivationRecord record = makeQcSyncActivation(config);
    check(aiProjectActivationQcIsSyncPolicy(record) &&
              aiProjectActivationQcMaxSegments(record) ==
                  kAiTaskStoreMaxQcSegments,
          "同步整段：识别为 sync 且使用公共任务协议容量");

    // 默认解析门不放宽：没有显式 sync gate 的记录一律不可编解码。
    check(encodeAiProjectActivationRecord(record).empty() &&
              encodeAiProjectActivationRecord(record, AiProjectActivationPurpose::kQc)
                  .empty(),
          "同步整段：默认门禁拒绝 camera_keys 记录");
    const std::string strEncoded = encodeAiProjectActivationRecord(
        record, AiProjectActivationPurpose::kQc, /*bAllowQcEpisode=*/true,
        /*bAllowQcSyncEpisode=*/true);
    if (strEncoded.empty()) {
        // 不解析空串（parseJsonStrict 会中止进程），并打印窄门拒绝原因，便于今后定位
        // fixture 与生产 QC 绑定（例如模型必须为 deepseek-v4.1-flash）的偏差。
        std::string strWhy;
        (void)validateAiProjectActivationRecord(
            record, kProject, strWhy, AiProjectActivationPurpose::kQc,
            /*bAllowQcEpisode=*/true, /*bAllowQcSyncEpisode=*/true);
        check(false, "同步整段：显式 cv37 门禁应可编码；实际失败：" + strWhy);
    } else {
        const Json jsEncoded = parseJsonStrict(strEncoded, "qc sync activation");
        check(jsEncoded.contains("camera_keys") && !jsEncoded.contains("camera") &&
                  jsEncoded["camera_keys"].is_array() &&
                  jsEncoded["camera_keys"].size() == 3,
              "同步整段：规范 JSON 用 camera_keys 取代 camera");

        AiProjectActivationRecord decoded;
        std::string strMessage;
        check(parseAiProjectActivationRecord(
                  strEncoded, kProject, decoded, strMessage,
                  AiProjectActivationPurpose::kQc, /*bAllowQcEpisode=*/true,
                  /*bAllowQcSyncEpisode=*/true) &&
                  decoded.m_vCameraKeys == record.m_vCameraKeys &&
                  decoded.m_strCamera.empty(),
              "同步整段：camera_keys 逐字往返 " + strMessage);
        check(!parseAiProjectActivationRecord(
                  strEncoded, kProject, decoded, strMessage,
                  AiProjectActivationPurpose::kQc, /*bAllowQcEpisode=*/true,
                  /*bAllowQcSyncEpisode=*/false),
              "同步整段：cv36 门禁拒绝 camera_keys 记录");
        check(!parseAiProjectActivationRecord(
                  strEncoded, kProject, decoded, strMessage,
                  AiProjectActivationPurpose::kAnnotation, /*bAllowQcEpisode=*/true,
                  /*bAllowQcSyncEpisode=*/true),
              "同步整段：标注目的拒绝 camera_keys 记录");
    }

    // 旧 JSON/摘要不变：同一单相机记录在 sync gate 开关下编码与摘要逐字相同。
    const AiProjectActivationRecord legacy = makeActivation(config);
    check(encodeAiProjectActivationRecord(legacy) ==
              encodeAiProjectActivationRecord(
                  legacy, AiProjectActivationPurpose::kAnnotation,
                  /*bAllowQcEpisode=*/false, /*bAllowQcSyncEpisode=*/true),
          "同步整段：旧单相机 JSON 在 sync gate 下逐字不变");
    check(aiProjectActivationPolicyDigest(legacy) ==
              aiProjectActivationPolicyDigest(
                  legacy, AiProjectActivationPurpose::kAnnotation,
                  /*bAllowQcEpisode=*/false, /*bAllowQcSyncEpisode=*/true),
          "同步整段：旧单相机策略摘要逐字不变");

    const std::string strDigest = aiProjectActivationPolicyDigest(
        record, AiProjectActivationPurpose::kQc, true, true);
    AiProjectActivationRecord changed = record;
    changed.m_vCameraKeys[2] = "observation.images.wrist_0_rgb";
    check(!strDigest.empty() &&
              aiProjectActivationPolicyDigest(
                  changed, AiProjectActivationPurpose::kQc, true, true) !=
                  strDigest,
          "同步整段：相机集合变化即策略摘要变化");

    const auto rejectRecord = [&](const std::function<void(AiProjectActivationRecord &)>
                                       &mutate,
                                   const std::string &strWhat) {
        AiProjectActivationRecord scratch = record;
        mutate(scratch);
        std::string strErr;
        check(encodeAiProjectActivationRecord(
                  scratch, AiProjectActivationPurpose::kQc, true, true)
                  .empty(),
              strWhat);
    };
    rejectRecord([](AiProjectActivationRecord &r) { r.m_vCameraKeys.pop_back(); },
                 "同步整段：拒绝少于 3 路相机");
    rejectRecord(
        [](AiProjectActivationRecord &r) {
            r.m_vCameraKeys.push_back("observation.images.wrist_0_rgb");
        },
        "同步整段：拒绝多于 3 路相机");
    rejectRecord(
        [](AiProjectActivationRecord &r) { r.m_vCameraKeys[1] = r.m_vCameraKeys[0]; },
        "同步整段：拒绝重复相机");
    rejectRecord([](AiProjectActivationRecord &r) { r.m_vCameraKeys[0] = "bad/camera"; },
                 "同步整段：拒绝非法相机名");
    rejectRecord(
        [](AiProjectActivationRecord &r) {
            r.m_vCameraKeys[0] = std::string(65u, 'a');
        },
        "同步整段：拒绝超过 64 字节的 camera key");
    rejectRecord([](AiProjectActivationRecord &r) { r.m_vCameraKeys[0] = "obs:base"; },
                 "同步整段：拒绝冒号");
    rejectRecord([](AiProjectActivationRecord &r) { r.m_vCameraKeys[0] = "obs?base"; },
                 "同步整段：拒绝问号");
    rejectRecord([](AiProjectActivationRecord &r) { r.m_vCameraKeys[0] = "obs#base"; },
                 "同步整段：拒绝井号");
    rejectRecord([](AiProjectActivationRecord &r) { r.m_vCameraKeys[0] = "obs\\base"; },
                 "同步整段：拒绝反斜杠");
    rejectRecord([](AiProjectActivationRecord &r) { r.m_vCameraKeys[0] = "obs..base"; },
                 "同步整段：拒绝 .. 路径片段");
    AiProjectActivationRecord maxKey = record;
    maxKey.m_vCameraKeys[0] = std::string(64u, 'a');
    check(!encodeAiProjectActivationRecord(maxKey, AiProjectActivationPurpose::kQc, true,
                                           true)
               .empty(),
          "同步整段：64 字节 camera key 合法");

    // 旧单相机分支不受 descriptorCameraKey 收紧影响（≤200、仅禁 / 的既有语义）。
    AiProjectActivationRecord legacyCamera = makeActivation(config);
    legacyCamera.m_strCamera = std::string(80u, 'a') + ":legacy";
    check(!encodeAiProjectActivationRecord(legacyCamera).empty(),
          "同步语法隔离：历史单相机仍接受 >64 字节与冒号");
    rejectRecord([](AiProjectActivationRecord &r) {
                     r.m_strCamera = "observation.images.base_0_rgb";
                 },
                 "同步整段：拒绝同时声明单相机");
    rejectRecord(
        [](AiProjectActivationRecord &r) {
            r.m_window.m_u64WindowUs =
                kAiProjectActivationQcEpisodeMaxWindowUs + 1;
        },
        "同步整段：拒绝超过 20 秒窗口");
    rejectRecord([](AiProjectActivationRecord &r) {
                     r.m_window.m_u64MaxOutputTokens =
                         kAiProjectActivationQcMaxOutputTokens + 1;
                 },
                 "同步整段：拒绝超过 QC 输出上限");

    AiProjectActivationRecord maxWindow = record;
    maxWindow.m_window.m_u64WindowUs = kAiProjectActivationQcEpisodeMaxWindowUs;
    check(!encodeAiProjectActivationRecord(
               maxWindow, AiProjectActivationPurpose::kQc, true, true)
               .empty(),
          "同步整段：20 秒窗口合法");

    const AiProjectActivationWritePlan plan = planAiProjectActivationWrite(
        std::nullopt, record, 0, AiProjectActivationPurpose::kQc,
        /*bAllowQcEpisode=*/true, /*bAllowQcSyncEpisode=*/true);
    check(plan.m_bReady && !plan.m_strValue.empty() &&
              plan.m_strKey ==
                  aiProjectActivationKey(kProject, AiProjectActivationPurpose::kQc),
          "同步整段：新代际写入计划就绪 " + plan.m_strCode + "/" + plan.m_strMessage);
    check(!planAiProjectActivationWrite(
               std::nullopt, record, 0, AiProjectActivationPurpose::kQc,
               /*bAllowQcEpisode=*/true, /*bAllowQcSyncEpisode=*/false)
               .m_bReady,
          "同步整段：无 sync 门禁不得写 camera_keys 记录");
}

void testApplyOrderRaceDiagnosis() {
    // 并发 cv37 升级先落盘后，遗留 cv36 命令到达 apply：
    //   旧实现用窄门解析当前记录 -> 失败 -> storage_failure -> 确定性重试。
    // 新实现先用最宽门确认记录本身合法，再用命令窄门判定“策略比命令新”，返回稳定
    // revision conflict，并把权威 revision 交给客户端重读。这里在模块边界固定该不变量。
    const AiProjectConfigSnapshot config =
        makeConfig(2, kAiProjectActivationQcModel);
    AiProjectActivationRecord current = makeQcSyncActivation(config);
    current.m_u64Revision = 9;
    const std::string strCurrent = encodeAiProjectActivationRecord(
        current, AiProjectActivationPurpose::kQc, /*bAllowQcEpisode=*/true,
        /*bAllowQcSyncEpisode=*/true);
    check(!strCurrent.empty(), "apply 顺序竞态：预置合法 cv37 sync 记录");

    AiProjectActivationRecord narrow;
    std::string strMessage;
    check(!parseAiProjectActivationRecord(
              strCurrent, kProject, narrow, strMessage,
              AiProjectActivationPurpose::kQc, /*bAllowQcEpisode=*/true,
              /*bAllowQcSyncEpisode=*/false),
          "apply 顺序竞态：遗留 cv36 窄门确实无法解析 sync 记录（旧 storage failure 来源）");

    AiProjectActivationRecord broad;
    check(parseAiProjectActivationRecord(
              strCurrent, kProject, broad, strMessage,
              AiProjectActivationPurpose::kQc, /*bAllowQcEpisode=*/true,
              /*bAllowQcSyncEpisode=*/true) &&
              broad.m_u64Revision == 9 && aiProjectActivationQcIsSyncPolicy(broad),
          "apply 顺序竞态：最宽诊断门可解析并给出权威 revision=9（稳定冲突依据）");
    // 与遗留命令期望的旧 revision 不同：apply 应返回 ai_revision_conflict，而不是
    // database_unavailable/storage_failure。这里固定 revision 差异本身。
    check(broad.m_u64Revision != 8, "apply 顺序竞态：权威 revision 与陈旧期望可区分");
}

void testCodes() {
    check(std::string(kAiProjectActivationCodeAllowed) == "project_activation_allowed" &&
              std::string(kAiProjectActivationCodeDisabled) ==
                  "project_activation_disabled" &&
              std::string(kAiProjectActivationCodeWriteMaterialDrift) ==
                  "project_activation_write_material_drift" &&
              std::string(kAiProjectActivationCodeEvidenceExpired) ==
                  "project_activation_evidence_expired",
          "码：稳定文本");
    AiProjectActivationEvaluation denied;
    check(!denied.m_bAllowed, "结果：默认拒绝");
}

}  // namespace

int main() {
    testKeyAndConfig();
    testRecordStrict();
    testDurableReadAndCas();
    testWideAnnotationWindowReplay();
    testRevocationAndListing();
    testMaterialPolicyDigestAndDrift();
    testGateDriftAndEvidence();
    testQcSyncEpisodePolicy();
    testApplyOrderRaceDiagnosis();
    testCodes();

    if (g_nFailures != 0) {
        std::cerr << g_nFailures << " / " << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "单项目 AI 外发激活：" << g_nChecks << " 项检查，失败 0 项\n";
    return 0;
}
