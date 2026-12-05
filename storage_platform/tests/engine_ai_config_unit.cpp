/**
 * @file engine_ai_config_unit.cpp
 * @brief OpenAI 官方端点配置（cv27）与不可用能力的聚焦后端单测。
 *
 * 覆盖：官方根归一化、密钥字段拒绝、命令版本配对、旧成员/在途配置门控、管理员 apply
 * 复核、幂等分域、revision CAS、配置与幂等同批落盘，以及能力恒 disabled。
 */

#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"

#include "engine/ai_config.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/webrecord.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace sp;
using namespace sp::engine;

int64_t currentEpochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

Json validPutBody(uint64_t u64ExpectedRevision, const std::string &strModel) {
    return Json{{"expected_revision", u64ExpectedRevision},
                {"base_url", "https://API.OPENAI.COM/v1/"},
                {"protocol", "openai_response"},
                {"model", strModel},
                {"expected_response_model", strModel}};
}

Json namedPutBody(uint64_t u64ExpectedRevision, const std::string &strModel) {
    Json js = validPutBody(u64ExpectedRevision, strModel);
    js["base_url"] = ai::kOpenAiNamedBaseUrl;
    return js;
}

void testPureHelpers() {
    std::string strCanonical;
    check(ai::normalizeOpenAiBaseUrl("https://api.openai.com/v1", strCanonical) &&
              strCanonical == ai::kOpenAiCanonicalBaseUrl,
          "官方根：标准形式");
    check(ai::normalizeOpenAiBaseUrl("https://API.OPENAI.COM/v1/", strCanonical) &&
              strCanonical == ai::kOpenAiCanonicalBaseUrl,
          "官方根：大小写与尾斜杠归一化");
    check(ai::normalizeOpenAiBaseUrl("https://api.openai.com", strCanonical) &&
              strCanonical == ai::kOpenAiCanonicalBaseUrl,
          "官方根：省略 /v1 归一化");
    check(ai::normalizeOpenAiBaseUrl("https://api.openai.com:443/v1", strCanonical) &&
              strCanonical == ai::kOpenAiCanonicalBaseUrl,
          "官方根：默认 443 端口归一化");
    check(ai::normalizeOpenAiBaseUrl(ai::kOpenAiNamedBaseUrl, strCanonical) &&
              strCanonical == ai::kOpenAiNamedBaseUrl,
          "具名网关：精确规范值接受");
    check(ai::classifyOpenAiBaseUrl(ai::kOpenAiCanonicalBaseUrl) ==
              ai::OpenAiEndpointClass::kOfficial &&
              ai::classifyOpenAiBaseUrl(ai::kOpenAiNamedBaseUrl) ==
                  ai::OpenAiEndpointClass::kNamedSynthetic,
          "白名单分类：official/named_synthetic");
    for (const char *szBad : {"http://api.openai.com/v1",
                              "https://api.openai.com.evil/v1",
                              "https://api.openai.com/v2",
                              "https://api.openai.com/v1?x=1",
                              "https://user@api.openai.com/v1",
                              "https://api.openai.com:444/v1",
                              "https://api.openai.com/v1#frag", ""}) {
        const std::string strBad(szBad);
        check(!ai::normalizeOpenAiBaseUrl(strBad, strCanonical),
              "官方根：拒绝 " + strBad);
    }

    ai::OpenAiConfigPutInput input;
    std::string strMessage;
    check(ai::validateOpenAiConfigPutBody(validPutBody(0, "gpt-4o"), input, strMessage),
          "PUT 白名单：合法正文");
    check(input.m_strBaseUrl == ai::kOpenAiCanonicalBaseUrl, "PUT 白名单：已归一化");
    check(ai::validateOpenAiConfigPutBody(namedPutBody(0, "gpt-4o"), input, strMessage) &&
              input.m_strBaseUrl == ai::kOpenAiNamedBaseUrl,
          "PUT 白名单：具名网关合法并归一化");
    Json jsSecret = validPutBody(0, "gpt-4o");
    jsSecret["apikey"] = "sk-should-not-be-accepted";
    check(!ai::validateOpenAiConfigPutBody(jsSecret, input, strMessage),
          "PUT 白名单：拒绝 apikey");
    Json jsSecret2 = validPutBody(0, "gpt-4o");
    jsSecret2["api_key"] = "sk-should-not-be-accepted";
    check(!ai::validateOpenAiConfigPutBody(jsSecret2, input, strMessage),
          "PUT 白名单：拒绝 api_key");
    Json jsEmptyModel = validPutBody(0, "");
    check(!ai::validateOpenAiConfigPutBody(jsEmptyModel, input, strMessage),
          "PUT 白名单：拒绝空 model");
    Json jsBadProtocol = validPutBody(0, "gpt-4o");
    jsBadProtocol["protocol"] = "openai_responses";
    check(!ai::validateOpenAiConfigPutBody(jsBadProtocol, input, strMessage),
          "PUT 白名单：拒绝非 openai_response 协议");

    const std::string strCommand = ai::encodeAiConfigSetCommand(
        input, "admin-ai", "session-ai", 1000, "idem-ai");
    const Json jsCommand = parseJsonStrict(strCommand, "ai command");
    check(jsCommand.value("op", "") == cmd::kAiConfigSetV1 &&
              jsCommand.value("cv", uint64_t{0}) == cmd::kAiOpenAiCommandVersion,
          "命令配对：op 与 cv27 精确绑定");
    check(cmd::minimumCommandVersionForOp(cmd::kAiConfigSetV1) ==
              cmd::kAiOpenAiCommandVersion &&
              cmd::kAiControlCommandVersion == 28 &&
              cmd::kAiFrozenTaskCommandVersion == 29 &&
              cmd::kAiAnnotationProvenanceCommandVersion == 30 &&
              cmd::kAiAnnotationDraftCommandVersion == 31 &&
              cmd::kAiAnnotationSubmitCommandVersion == 32 &&
              cmd::kAiProductionCommandVersion == 33 &&
              cmd::kAiConfigMetadataCommandVersion == 34 &&
               cmd::kAiQcActivationCommandVersion == 35 &&
               cmd::kAiQcEpisodeCommandVersion == 36 &&
               cmd::kAiQcSyncEpisodeCommandVersion == 37 &&
               cmd::kAnnotationRebindPreviewCommandVersion == 38 &&
               cmd::kSelectWebProjectV2CommandVersion == 39 &&
               cmd::kTrainingFreezeUniqueSourceCommandVersion == 40 &&
               cmd::kCurrentCommandVersion >=
                   cmd::kTrainingFreezeUniqueSourceCommandVersion &&
               cmd::kStateConsistencyCommandVersion == 26,
           "命令版本：AI 配置 op=27，cv38 预览重绑/39 选项目/40 训练冻结边界，"
           "当前最高不低于 40，历史 26..37 不变");
    check(strCommand.find("apikey") == std::string::npos &&
              strCommand.find("api_key") == std::string::npos,
          "命令：不含密钥字段");
}

void testOldMemberVersionGate(const fs::path &pathRoot) {
    sp::Config config = makeEngineConfig(pathRoot / "ai-config-gate");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    ai::OpenAiConfigPutInput input;
    std::string strMessage;
    check(ai::validateOpenAiConfigPutBody(validPutBody(0, "gpt-4o"), input, strMessage),
          "旧成员门控：前置合法正文");
    const std::string strCommand =
        ai::encodeAiConfigSetCommand(input, "admin-ai", "session-ai", 1000, "idem-ai");

    setPeerCommandVersionForTest(engine, "node-2", 26);
    check(!commandVersionAcceptedByPeersForTest(engine, cmd::kAiOpenAiCommandVersion),
          "旧成员门控：peer=26 不支持 cv27");
    const auto optRejected = commitForTest(engine, strCommand);
    check(optRejected.has_value() &&
              parseJsonStrict(*optRejected, "ai gate").value("code", "") ==
                  "cluster_version_too_old",
          "旧成员门控：cv27 在 append 前被版本门控拒绝");
    setPeerCommandVersionForTest(engine, "node-2", cmd::kAiOpenAiCommandVersion);
    check(commandVersionAcceptedByPeersForTest(engine, cmd::kAiOpenAiCommandVersion),
          "旧成员门控：全体支持后放行");
    setPeerCommandVersionForTest(engine, "node-2", 0);
}

void testLearnerVersionGate(const fs::path &pathRoot) {
    const fs::path pathCase = pathRoot / "ai-config-learner";
    fs::remove_all(pathCase);
    sp::Config config = makeEngineConfig(pathCase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}, {"node-2"}),
              "learner 门控：预置 voter node-1 + learner node-2");
        log.close();
    }
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "learner 门控：引擎启动");
    waitEngineLeader(engine, "learner 门控");
    ai::OpenAiConfigPutInput input;
    std::string strMessage;
    check(ai::validateOpenAiConfigPutBody(validPutBody(0, "gpt-4o"), input, strMessage),
          "learner 门控：前置正文");
    const std::string strCommand =
        ai::encodeAiConfigSetCommand(input, "admin-ai", "session-ai", 1000, "idem-ai");

    setPeerCommandVersionForTest(engine, "node-2", 26);
    check(!commandVersionAcceptedByPeersForTest(engine, cmd::kAiOpenAiCommandVersion),
          "learner 门控：已提交 learner 只报 26 时拒绝 cv27");
    const auto optRejected = commitForTest(engine, strCommand);
    check(optRejected.has_value() &&
              parseJsonStrict(*optRejected, "learner gate").value("code", "") ==
                  "cluster_version_too_old",
          "learner 门控：cv27 在提交预检被版本拒绝");
    setPeerCommandVersionForTest(engine, "node-2", cmd::kAiOpenAiCommandVersion);
    check(commandVersionAcceptedByPeersForTest(engine, cmd::kAiOpenAiCommandVersion),
          "learner 门控：已提交 learner 明确支持 27 后才放行");
    setPeerCommandVersionForTest(engine, "node-2", 0);
    engine.stop();
}

void testAdminConfigLifecycle(const fs::path &pathRoot) {
    const fs::path pathCase = pathRoot / "ai-config-lifecycle";
    fs::remove_all(pathCase);
    sp::Config config = makeEngineConfig(pathCase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "配置生命周期：引擎启动");
    waitEngineLeader(engine, "配置生命周期");
    const int64_t i64Now = currentEpochMs();
    const auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-ai", "admin-ai", i64Now - 1000, i64Now + 3600000);

    EngineResult resultDefault = engine.aiOpenAiConfigGet();
    check(resultDefault.m_nStatus == 200 &&
              !resultDefault.m_jsBody.value("configured", true) &&
              resultDefault.m_jsBody.value("revision", uint64_t{1}) == 0 &&
              resultDefault.m_jsBody.value("base_url", std::string()) ==
                  ai::kOpenAiCanonicalBaseUrl &&
              resultDefault.m_jsBody.value("protocol", std::string()) ==
                  ai::kOpenAiProtocol &&
              resultDefault.m_jsBody["model"].is_null() &&
              resultDefault.m_jsBody["expected_response_model"].is_null(),
          "配置：未配置返回默认官方根与 revision=0");

    EngineResult resultCapability = engine.aiCapability("project-1");
    check(resultCapability.m_nStatus == 200 &&
              !resultCapability.m_jsBody.value("enabled", true) &&
              !resultCapability.m_jsBody.value("profile_enabled", true) &&
              !resultCapability.m_jsBody.value("annotation_enabled", true) &&
              !resultCapability.m_jsBody.value("qc_enabled", true) &&
              resultCapability.m_jsBody.value("command_version", uint64_t{0}) ==
                  cmd::kAiControlCommandVersion &&
              resultCapability.m_jsBody.value("execution_blocker", std::string()) ==
                  "ai_feature_disabled",
          "能力：默认全关，且给出稳定 blocker");

    EngineResult resultPut =
        engine.aiOpenAiConfigPut(strAdmin, strSession, validPutBody(0, "gpt-4o-2024-08-06"),
                                 "idem-ai-1");
    check(resultPut.m_nStatus == 200 &&
              resultPut.m_jsBody.value("configured", false) &&
              resultPut.m_jsBody.value("revision", uint64_t{0}) == 1 &&
              resultPut.m_jsBody.value("base_url", std::string()) ==
                  ai::kOpenAiCanonicalBaseUrl &&
              resultPut.m_jsBody.value("protocol", std::string()) == ai::kOpenAiProtocol &&
              resultPut.m_jsBody.value("model", std::string()) == "gpt-4o-2024-08-06",
          "配置：PUT revision 1 applied 并归一化官方根");
    check(resultPut.m_jsBody.find("apikey") == resultPut.m_jsBody.end() &&
              resultPut.m_jsBody.find("api_key") == resultPut.m_jsBody.end(),
          "配置：响应不含密钥字段");

    EngineResult resultGet = engine.aiOpenAiConfigGet();
    check(resultGet.m_nStatus == 200 && resultGet.m_jsBody.value("configured", false) &&
              resultGet.m_jsBody.value("revision", uint64_t{0}) == 1,
          "配置：GET 返回已配置 revision 1");
    check(metaStateForTest(engine)
              ->getGeneric(MetaState::cfMeta(), ai::openAiConfigRevisionKey(1))
              .has_value(),
          "配置：revision 键已保留");

    const std::string strReplayBody = dumpJson(validPutBody(0, "gpt-4o-2024-08-06"));
    EngineResult resultReplay = engine.aiOpenAiConfigPut(
        strAdmin, strSession, parseJsonStrict(strReplayBody, "replay body"), "idem-ai-1");
    check(resultReplay.m_nStatus == 200 &&
              resultReplay.m_jsBody.value("revision", uint64_t{0}) == 1,
          "幂等：同 key 同指纹返回原 revision");
    check(!metaStateForTest(engine)
               ->getGeneric(MetaState::cfMeta(), ai::openAiConfigRevisionKey(2))
               .has_value(),
          "幂等：重放不写第二个 revision");

    EngineResult resultConflict = engine.aiOpenAiConfigPut(
        strAdmin, strSession, validPutBody(0, "gpt-4o-mini"), "idem-ai-1");
    check(resultConflict.m_nStatus == 409 &&
              resultConflict.m_jsBody["error"].value("code", std::string()) ==
                  "idempotency_conflict",
          "幂等：同 key 异内容 409");

    EngineResult resultStale = engine.aiOpenAiConfigPut(
        strAdmin, strSession, validPutBody(0, "gpt-4o-mini"), "idem-ai-2");
    check(resultStale.m_nStatus == 409 &&
              resultStale.m_jsBody["error"].value("code", std::string()) ==
                  "ai_revision_conflict" &&
              resultStale.m_jsBody["error"].contains("details") &&
              resultStale.m_jsBody["error"]["details"].value("current_revision",
                                                              uint64_t{0}) == 1,
          "revision CAS：stale expected 返回当前 revision");

    EngineResult resultNext = engine.aiOpenAiConfigPut(
        strAdmin, strSession, validPutBody(1, "gpt-4o-mini"), "idem-ai-3");
    check(resultNext.m_nStatus == 200 &&
              resultNext.m_jsBody.value("revision", uint64_t{0}) == 2,
          "revision CAS：匹配 expected 后写 revision 2");
    check(metaStateForTest(engine)
              ->getGeneric(MetaState::cfMeta(), ai::openAiConfigRevisionKey(2))
              .has_value(),
          "配置：revision 2 键保留");

    Json jsSecret = validPutBody(2, "gpt-4o");
    jsSecret["apikey"] = "sk-must-not-be-accepted";
    EngineResult resultSecret =
        engine.aiOpenAiConfigPut(strAdmin, strSession, jsSecret, "idem-ai-4");
    check(resultSecret.m_nStatus == 400 &&
              resultSecret.m_jsBody["error"].value("code", std::string()) ==
                  "invalid_request",
          "密钥：apikey 字段被 400 拒绝");
    Json jsAlternate = validPutBody(2, "gpt-4o");
    jsAlternate["base_url"] = "https://api.openai.com.evil/v1";
    EngineResult resultAlternate =
        engine.aiOpenAiConfigPut(strAdmin, strSession, jsAlternate, "idem-ai-5");
    check(resultAlternate.m_nStatus == 400,
          "地址：非官方域被 400 拒绝");
    check(engine.aiOpenAiConfigGet().m_jsBody.value("revision", uint64_t{0}) == 2,
          "拒绝的写入不改变当前 revision");

    // 具名合成网关：管理员元数据可保存，但能力仍恒 disabled；PUT 不等于运行时调用批准。
    EngineResult resultNamed =
        engine.aiOpenAiConfigPut(strAdmin, strSession, namedPutBody(2, "gpt-4o"),
                                 "idem-ai-named");
    check(resultNamed.m_nStatus == 200 &&
              resultNamed.m_jsBody.value("base_url", std::string()) ==
                  ai::kOpenAiNamedBaseUrl &&
              resultNamed.m_jsBody.value("revision", uint64_t{0}) == 3,
          "具名网关：PUT 元数据保存为 revision 3");
    check(engine.aiOpenAiConfigGet().m_jsBody.value("base_url", std::string()) ==
              ai::kOpenAiNamedBaseUrl,
          "具名网关：GET 返回已归一化具名根");
    const auto optNamedRecord = metaStateForTest(engine)->getGeneric(
        MetaState::cfMeta(), ai::openAiConfigRevisionKey(3));
    check(optNamedRecord.has_value() &&
              parseJsonStrict(*optNamedRecord, "named config")
                      .value("endpoint_class", std::string()) ==
                  ai::kOpenAiEndpointClassNamedSynthetic,
          "具名网关：revision 元数据记录 named_synthetic");
    EngineResult resultNamedCapability = engine.aiCapability("project-1");
    check(!resultNamedCapability.m_jsBody.value("enabled", true) &&
              !resultNamedCapability.m_jsBody.value("annotation_enabled", true) &&
              !resultNamedCapability.m_jsBody.value("qc_enabled", true),
          "具名网关：能力仍全 disabled（PUT 非运行时批准）");

    for (const char *szBad : {"https://api.r4.codes.evil/v1",
                              "https://api.r4.codes/v2",
                              "https://api.r4.codes/v1/extra",
                              "https://api.r4.codes",
                              "https://api.r4.codes/v1/",
                              "https://API.R4.CODES/v1",
                              "https://api.r4.codes:443/v1",
                              "http://api.r4.codes/v1",
                              "https://user@api.r4.codes/v1",
                              "https://api.r4.codes:444/v1",
                              "https://api.r4.codes/v1?x=1"}) {
        Json jsBad = namedPutBody(3, "gpt-4o");
        jsBad["base_url"] = szBad;
        EngineResult resultBad = engine.aiOpenAiConfigPut(
            strAdmin, strSession, jsBad, std::string("idem-ai-bad-") + szBad);
        check(resultBad.m_nStatus == 400,
              std::string("具名网关：绕过变体被拒 ") + szBad);
    }
    check(engine.aiOpenAiConfigGet().m_jsBody.value("revision", uint64_t{0}) == 3,
          "具名网关：绕过变体不改变 revision");
    Json jsNamedSecret = namedPutBody(3, "gpt-4o");
    jsNamedSecret["apikey"] = "sk-must-not-be-accepted";
    check(engine.aiOpenAiConfigPut(strAdmin, strSession, jsNamedSecret, "idem-ai-named-key")
                  .m_nStatus == 400,
          "具名网关：密钥字段仍被拒绝");

    (void)applyCommandForTest(
        engine, cmd::encodeCreateWebUser("user-non-admin", "user-non-admin",
                                         "user-non-admin", "unused-hash", "Non Admin",
                                         i64Now - 1000, /*bAdmin=*/false));
    const std::string strNonAdminSession = sha256Hex("ws-user-non-admin");
    (void)applyCommandForTest(
        engine, cmd::encodeCreateWebSession(strNonAdminSession, "user-non-admin", "",
                                            "browser", "metadata,transfer", i64Now - 1000,
                                            i64Now + 3600000,
                                            sha256Hex("csrf-user-non-admin")));
    EngineResult resultForbidden = engine.aiOpenAiConfigPut(
        "user-non-admin", strNonAdminSession, validPutBody(2, "gpt-4o"), "idem-ai-6");
    check(resultForbidden.m_nStatus == 403 &&
              resultForbidden.m_jsBody["error"].value("code", std::string()) == "forbidden",
          "鉴权：非管理员 PUT 被 apply 拒绝");
    check(engine.aiOpenAiConfigGet().m_jsBody.value("revision", uint64_t{0}) == 3,
          "鉴权：拒绝的写入不改变当前 revision");

    engine.stop();
}

void testAdminFeatureAndWorkerLifecycle(const fs::path &pathRoot) {
    const fs::path pathCase = pathRoot / "ai-feature-worker";
    fs::remove_all(pathCase);
    sp::Config config = makeEngineConfig(pathCase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "能力开关：引擎启动");
    waitEngineLeader(engine, "能力开关");
    MetaState &meta = *metaStateForTest(engine);
    const int64_t i64Now = currentEpochMs();
    const auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-feature", "admin-feature", i64Now - 1000,
                            i64Now + 3600000);
    const std::string strProject = "project-feature";
    const std::string strOtherProject = "project-other";
    check(meta.putProject(strProject, dumpJson({{"project_id", strProject},
                                                {"project_name", "Feature"}})) &&
              meta.putProject(strOtherProject,
                              dumpJson({{"project_id", strOtherProject},
                                        {"project_name", "Other"}})),
          "能力开关：项目记录");
    // 目标 Worker 账户：存在且拥有该项目 data.convert（legacy can_write 覆盖全部权限）。
    (void)applyCommandForTest(
        engine, cmd::encodeCreateWebUser("worker-user", "worker-user", "worker-user",
                                         "unused-hash", "Worker", i64Now - 1000,
                                         /*bAdmin=*/false));
    WebUserProjectRecord grant;
    grant.m_strUserId = "worker-user";
    grant.m_strProjectId = strProject;
    grant.m_bCanWrite = true;
    check(meta.putGeneric(MetaState::cfMeta(), keyUserProject("worker-user", strProject),
                          encodeUserProject(grant)),
          "能力开关：Worker 账户 data.convert");
    // 另一个项目没有授权：登记应被拒绝。
    WebUserProjectRecord grantOther;
    grantOther.m_strUserId = "worker-user";
    grantOther.m_strProjectId = strOtherProject;
    grantOther.m_bCanWrite = false;
    check(meta.putGeneric(MetaState::cfMeta(),
                          keyUserProject("worker-user", strOtherProject),
                          encodeUserProject(grantOther)),
          "能力开关：第二项目只读授权");

    // 默认全关：连能力开关都没有。
    EngineResult capability = engine.aiCapability(strProject);
    check(capability.m_nStatus == 200 && !capability.m_jsBody.value("enabled", true) &&
              !capability.m_jsBody.value("feature_enabled", true) &&
              !capability.m_jsBody.value("profile_enabled", true) &&
              !capability.m_jsBody.value("annotation_enabled", true) &&
              !capability.m_jsBody.value("qc_enabled", true) &&
              capability.m_jsBody.value("execution_blocker", std::string()) ==
                  "ai_feature_disabled" &&
              capability.m_jsBody.value("command_version", uint64_t{0}) ==
                  cmd::kAiControlCommandVersion &&
              capability.m_jsBody["protocol"].is_null() &&
              capability.m_jsBody["output_mode"].is_null() &&
              capability.m_jsBody["protocols"].size() == 2 &&
              capability.m_jsBody["output_modes"].size() == 3,
          "能力：默认全关且给出稳定 blocker");

    // 管理员鉴权：非管理员会话不能写开关。
    (void)applyCommandForTest(
        engine, cmd::encodeCreateWebUser("user-plain", "user-plain", "user-plain",
                                         "unused-hash", "Plain", i64Now - 1000,
                                         /*bAdmin=*/false));
    const std::string strPlainSession = sha256Hex("ws-user-plain");
    (void)applyCommandForTest(
        engine, cmd::encodeCreateWebSession(strPlainSession, "user-plain", "",
                                            "browser", "metadata,transfer", i64Now - 1000,
                                            i64Now + 3600000,
                                            sha256Hex("csrf-user-plain")));
    Json jsFeature = {{"expected_revision", 0},
                      {"profile_enabled", true},
                      {"annotation_enabled", true},
                      {"qc_enabled", false}};
    check(engine.aiSetFeatures("user-plain", strPlainSession, jsFeature, "idem-f-nonadmin")
                  .m_nStatus == 403,
          "能力开关：非管理员 403");

    // revision CAS：首次 0 成功，再以 0 提交冲突。
    EngineResult featureSet =
        engine.aiSetFeatures(strAdmin, strSession, jsFeature, "idem-f-1");
    check(featureSet.m_nStatus == 200 &&
              featureSet.m_jsBody.value("revision", uint64_t{0}) == 1 &&
              featureSet.m_jsBody.value("profile_enabled", false) &&
              featureSet.m_jsBody.value("annotation_enabled", false),
          "能力开关：管理员写入 revision 1");
    check(engine.aiGetFeatures().m_jsBody.value("revision", uint64_t{0}) == 1,
          "能力开关：GET 返回当前 revision");
    check(engine.aiSetFeatures(strAdmin, strSession, jsFeature, "idem-f-2").m_nStatus ==
              409,
          "能力开关：stale expected_revision 409");
    Json jsFeatureChanged = jsFeature;
    jsFeatureChanged["qc_enabled"] = true;
    check(engine.aiSetFeatures(strAdmin, strSession, jsFeatureChanged, "idem-f-1")
                  .m_nStatus == 409,
          "能力开关：同键异内容 409");

    // 只开开关、没有 Worker：能力仍不成立。
    EngineResult baseConfig = engine.aiOpenAiConfigPut(
        strAdmin, strSession, validPutBody(0, "gpt-4o"), "idem-cfg-base");
    check(baseConfig.m_nStatus == 200 &&
              baseConfig.m_jsBody.value("revision", uint64_t{0}) == 1 &&
              baseConfig.m_jsBody.value("protocol", std::string()) == "openai_response" &&
              baseConfig.m_jsBody.value("output_mode", std::string()) == "json_schema" &&
              baseConfig.m_jsBody["chat_token_field"].is_null(),
          "配置：Responses 默认 json_schema，chat_token_field 为空");
    capability = engine.aiCapability(strProject);
    check(!capability.m_jsBody.value("feature_enabled", true) &&
              !capability.m_jsBody.value("enabled", true) &&
              capability.m_jsBody.value("execution_blocker", std::string()) ==
                  "ai_worker_not_registered",
          "能力：无 Worker 不得声称开启");

    // 登记：跨项目无 data.convert、未知用户、非管理员都被拒绝。
    Json jsWorker = {{"user_id", "worker-user"}, {"project_id", strOtherProject},
                     {"enabled", true}};
    check(engine.aiRegisterWorker(strAdmin, strSession, jsWorker, "idem-w-badproj")
                  .m_nStatus == 409,
          "Worker：目标账户缺 data.convert 409");
    Json jsUnknownUser = {{"user_id", "no-such-user"}, {"project_id", strProject},
                          {"enabled", true}};
    check(engine.aiRegisterWorker(strAdmin, strSession, jsUnknownUser, "idem-w-nouser")
                  .m_nStatus == 400,
          "Worker：未知账户 400");
    Json jsWorkerOk = {{"user_id", "worker-user"}, {"project_id", strProject},
                       {"enabled", true}};
    check(engine.aiRegisterWorker("user-plain", strPlainSession, jsWorkerOk, "idem-w-na")
                  .m_nStatus == 403,
          "Worker：非管理员 403");
    EngineResult registered =
        engine.aiRegisterWorker(strAdmin, strSession, jsWorkerOk, "idem-w-1");
    const std::string strWorkerId =
        registered.m_jsBody.value("worker_registration_id", std::string());
    check(registered.m_nStatus == 201 && !strWorkerId.empty() &&
              registered.m_jsBody.value("revision", uint64_t{0}) == 1 &&
              registered.m_jsBody.value("enabled", false) &&
              !registered.m_jsBody.value("can_check_profiles", true) &&
              registered.m_jsBody.value("project_id", std::string()) == strProject &&
              registered.m_jsBody.value("user_id", std::string()) == "worker-user",
          "Worker：登记 201 且默认 can_check_profiles=false");
    EngineResult replay = engine.aiRegisterWorker(strAdmin, strSession, jsWorkerOk,
                                                  "idem-w-1");
    check(replay.m_nStatus == 201 &&
              replay.m_jsBody.value("worker_registration_id", std::string()) ==
                  strWorkerId,
          "Worker：同键重放返回同一登记");
    check(engine.aiGetWorker(strWorkerId).m_jsBody.value("enabled", false),
          "Worker：GET 单条可见");
    check(engine.aiListWorkers(strProject, 50).m_jsBody["items"].size() == 1,
          "Worker：列表按项目过滤");

    // 现在开关+配置+Worker 都在，但执行快照/租约范围 blob 授权未落地：仍 disabled。
    capability = engine.aiCapability(strProject);
    check(capability.m_jsBody.value("feature_enabled", false) &&
              !capability.m_jsBody.value("enabled", true) &&
              capability.m_jsBody.value("execution_blocker", std::string()) ==
                  "ai_isolated_execution_not_enabled" &&
              !capability.m_jsBody.value("execution_supported", true),
          "能力：前置满足但执行闸门未落地，仍 disabled");
    EngineResult claimAttempt = engine.aiClaimTask(
        strProject, std::string(32, 'a'),
        Json{{"expected_attempt", 0},
             {"lease_digest", std::string(64, 'b')},
             {"lease_expires_ms", i64Now + 300000}},
        "worker-user", strPlainSession);
    check(claimAttempt.m_nStatus == 501 &&
              claimAttempt.m_jsBody["error"].value("code", std::string()) ==
                  "ai_execution_unavailable",
          "Worker：非夹具路径不领取真实任务（fail-closed）");

    // Chat 协议必须在新的 cv28 配置写入里显式选择；Responses 不接受 chat_token_field。
    Json jsChatNoMode = {{"expected_revision", 1},
                         {"base_url", ai::kOpenAiNamedBaseUrl},
                         {"protocol", "chat_completions"},
                         {"model", "gpt-4o"},
                         {"expected_response_model", "gpt-4o"},
                         {"chat_token_field", "max_tokens"}};
    check(engine.aiOpenAiConfigPut(strAdmin, strSession, jsChatNoMode, "idem-cfg-chat0")
                  .m_nStatus == 400,
          "配置：从 Responses 切 Chat 省略 output_mode 400");
    Json jsChat = {{"expected_revision", 1},
                   {"base_url", ai::kOpenAiNamedBaseUrl},
                   {"protocol", "chat_completions"},
                   {"model", "gpt-4o"},
                   {"expected_response_model", "gpt-4o"},
                   {"output_mode", "prompt_json"},
                   {"chat_token_field", "max_tokens"}};
    EngineResult chatPut = engine.aiOpenAiConfigPut(strAdmin, strSession, jsChat,
                                                   "idem-cfg-chat");
    check(chatPut.m_nStatus == 200 &&
              chatPut.m_jsBody.value("protocol", std::string()) == "chat_completions" &&
              chatPut.m_jsBody.value("output_mode", std::string()) == "prompt_json" &&
              chatPut.m_jsBody.value("chat_token_field", std::string()) == "max_tokens",
          "配置：Chat + prompt_json + max_tokens 显式保存");
    capability = engine.aiCapability(strProject);
    check(capability.m_jsBody.value("protocol", std::string()) == "chat_completions" &&
              capability.m_jsBody.value("output_mode", std::string()) == "prompt_json" &&
              capability.m_jsBody.value("execution_blocker", std::string()) ==
                  "ai_protocol_execution_not_implemented",
          "能力：Chat 已配置但本节点未实现执行协议");
    // 同协议下省略 output_mode 时沿用当前值（显式选择后才允许）。
    Json jsChatKeep = jsChat;
    jsChatKeep["expected_revision"] = 2;
    jsChatKeep.erase("output_mode");
    EngineResult chatKeep = engine.aiOpenAiConfigPut(strAdmin, strSession, jsChatKeep,
                                                     "idem-cfg-chat-keep");
    check(chatKeep.m_nStatus == 200 &&
              chatKeep.m_jsBody.value("output_mode", std::string()) == "prompt_json" &&
              chatKeep.m_jsBody.value("chat_token_field", std::string()) == "max_tokens",
          "配置：同协议省略 output_mode 沿用旧值");
    Json jsResponsesToken = jsChat;
    jsResponsesToken["expected_revision"] = 3;
    jsResponsesToken["protocol"] = "openai_response";
    jsResponsesToken.erase("output_mode");
    check(engine.aiOpenAiConfigPut(strAdmin, strSession, jsResponsesToken,
                                   "idem-cfg-resp")
                  .m_nStatus == 400,
          "配置：Responses 携带 chat_token_field 400");
    Json jsBadToken = jsChat;
    jsBadToken["expected_revision"] = 3;
    jsBadToken["chat_token_field"] = "max_output_tokens";
    check(engine.aiOpenAiConfigPut(strAdmin, strSession, jsBadToken, "idem-cfg-bad")
                  .m_nStatus == 400,
          "配置：未知 chat_token_field 400");

    // 关闭登记立即撤销能力；revision CAS 与 GET 同步。
    Json jsDisableBad = {{"expected_revision", 999}, {"enabled", false}};
    check(engine.aiUpdateWorker(strAdmin, strSession, strWorkerId, jsDisableBad,
                                "idem-w-dis-bad")
                  .m_nStatus == 409,
          "Worker：错误 revision 409");
    Json jsDisable = {{"expected_revision", 1}, {"enabled", false}};
    EngineResult disabledWorker =
        engine.aiUpdateWorker(strAdmin, strSession, strWorkerId, jsDisable, "idem-w-dis-ok");
    check(disabledWorker.m_nStatus == 200 &&
              disabledWorker.m_jsBody.value("revision", uint64_t{0}) == 2 &&
              !disabledWorker.m_jsBody.value("enabled", true),
          "Worker：停用写 revision 2");
    capability = engine.aiCapability(strProject);
    check(!capability.m_jsBody.value("feature_enabled", true) &&
              capability.m_jsBody.value("execution_blocker", std::string()) ==
                  "ai_worker_not_registered",
          "Worker：停用立即撤销能力");
    check(engine.aiGetWorker(strWorkerId).m_jsBody.value("enabled", false) == false,
          "Worker：GET 反映停用");

    engine.stop();
}

void testApplyVersionAndValidation(const fs::path &pathRoot) {    const fs::path pathCase = pathRoot / "ai-config-apply";
    fs::remove_all(pathCase);
    sp::Config config = makeEngineConfig(pathCase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "apply 配对：引擎启动");
    waitEngineLeader(engine, "apply 配对");
    const int64_t i64Now = currentEpochMs();
    const auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-apply", "admin-apply", i64Now - 1000,
                            i64Now + 3600000);

    ai::OpenAiConfigPutInput input;
    std::string strMessage;
    check(ai::validateOpenAiConfigPutBody(validPutBody(0, "gpt-4o"), input, strMessage),
          "apply 配对：前置正文");
    // cv27 的非法根必须在 apply 内拒绝而不是 halt。
    Json jsCommand = parseJsonStrict(
        ai::encodeAiConfigSetCommand(input, strAdmin, strSession, i64Now, "idem-apply-1"),
        "ai command");
    jsCommand["base_url"] = "https://api.openai.com/v1/../x";
    const std::string strApply = applyCommandForTest(engine, dumpJson(jsCommand));
    check(strApply.find("apply_halted") == std::string::npos &&
              parseJsonStrict(strApply, "apply result").value("code", std::string()) ==
                  "invalid_request",
          "apply 配对：cv27 非法根业务拒绝，不 halt");
    check(!engine.applyHalted(), "apply 配对：业务拒绝后未 halt");

    // cv27 成功响应也必须保持旧字节形状：元数据只在 GET/cv34 出现。
    const std::string strV1Apply = applyCommandForTest(
        engine, ai::encodeAiConfigSetCommand(input, strAdmin, strSession, i64Now,
                                             "idem-apply-v1-resp"));
    const Json jsV1Apply = parseJsonStrict(strV1Apply, "v1 apply result");
    check(jsV1Apply.value("ok", false) && jsV1Apply["response"].is_object() &&
              !jsV1Apply["response"].contains("reasoning_effort") &&
              !jsV1Apply["response"].contains("context_window_tokens") &&
              !jsV1Apply["response"].contains("max_output_window_tokens"),
          "apply 配对：cv27 成功响应不含 cv34 元数据字段");

    // 同一 op 的 cv26 必须 halt（精确配对），不能用历史版本解释。
    const std::string strWrongVersion =
        dumpJson(Json{{"op", cmd::kAiConfigSetV1}, {"cv", 26}});
    const std::string strHalted = applyCommandForTest(engine, strWrongVersion);
    check(strHalted.find("apply_halted") != std::string::npos && engine.applyHalted(),
          "apply 配对：ai_config_set_v1 只接受 cv27，cv26 halt");
    engine.stop();
}

void testConfigMetadataV3(const fs::path &pathRoot) {
    const fs::path pathCase = pathRoot / "ai-config-metadata";
    fs::remove_all(pathCase);
    sp::Config config = makeEngineConfig(pathCase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "元数据：引擎启动");
    waitEngineLeader(engine, "元数据");
    const int64_t i64Now = currentEpochMs();
    const auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-meta", "admin-meta", i64Now - 1000,
                            i64Now + 3600000);

    EngineResult resultDefault = engine.aiOpenAiConfigGet();
    check(resultDefault.m_nStatus == 200 &&
              !resultDefault.m_jsBody.value("configured", true) &&
              resultDefault.m_jsBody.value("reasoning_effort", std::string()) ==
                  ai::kOpenAiReasoningEffortDefault &&
              resultDefault.m_jsBody["context_window_tokens"].is_null() &&
              resultDefault.m_jsBody["max_output_window_tokens"].is_null(),
          "元数据：未配置返回 default/null/null");

    // 旧 cv28 路径（不带新字段）仍可用，GET 以 default/null/null 解释历史记录。
    EngineResult legacy = engine.aiOpenAiConfigPut(strAdmin, strSession,
                                                   validPutBody(0, "gpt-4o"),
                                                   "idem-meta-legacy");
    check(legacy.m_nStatus == 200 &&
              legacy.m_jsBody.find("reasoning_effort") == legacy.m_jsBody.end() &&
              legacy.m_jsBody.find("context_window_tokens") == legacy.m_jsBody.end() &&
              legacy.m_jsBody.find("max_output_window_tokens") == legacy.m_jsBody.end(),
          "元数据：旧 cv28 apply 响应不携带 cv34 字段");
    EngineResult legacyGet = engine.aiOpenAiConfigGet();
    check(legacyGet.m_jsBody.value("reasoning_effort", std::string()) ==
                  ai::kOpenAiReasoningEffortDefault &&
              legacyGet.m_jsBody["context_window_tokens"].is_null() &&
              legacyGet.m_jsBody["max_output_window_tokens"].is_null(),
          "元数据：旧记录 GET 仍展示 default/null/null");

    Json jsMeta = validPutBody(1, "gpt-4o");
    jsMeta["reasoning_effort"] = "high";
    jsMeta["context_window_tokens"] = 128000;
    jsMeta["max_output_window_tokens"] = 8192;
    EngineResult v3 = engine.aiOpenAiConfigPut(strAdmin, strSession, jsMeta,
                                               "idem-meta-v3");
    check(v3.m_nStatus == 200 && v3.m_jsBody.value("revision", uint64_t{0}) == 2 &&
              v3.m_jsBody.value("reasoning_effort", std::string()) == "high" &&
              v3.m_jsBody.value("context_window_tokens", uint64_t{0}) == 128000 &&
              v3.m_jsBody.value("max_output_window_tokens", uint64_t{0}) == 8192,
          "元数据：cv34 PUT 保存 reasoning/context/output 并回显");
    EngineResult afterV3 = engine.aiOpenAiConfigGet();
    check(afterV3.m_jsBody.value("reasoning_effort", std::string()) == "high" &&
              afterV3.m_jsBody.value("context_window_tokens", uint64_t{0}) == 128000 &&
              afterV3.m_jsBody.value("max_output_window_tokens", uint64_t{0}) == 8192,
          "元数据：GET 返回已保存值");

    Json jsTooLarge = validPutBody(2, "gpt-4o");
    jsTooLarge["context_window_tokens"] = 10000001;
    check(engine.aiOpenAiConfigPut(strAdmin, strSession, jsTooLarge, "idem-meta-big")
                  .m_nStatus == 400,
          "元数据：context 超过 10,000,000 被拒");
    Json jsBadRelation = validPutBody(2, "gpt-4o");
    jsBadRelation["context_window_tokens"] = 1000;
    jsBadRelation["max_output_window_tokens"] = 2000;
    check(engine.aiOpenAiConfigPut(strAdmin, strSession, jsBadRelation,
                                   "idem-meta-rel")
                  .m_nStatus == 400,
          "元数据：output 大于 context 被拒");
    Json jsBadReason = validPutBody(2, "gpt-4o");
    jsBadReason["reasoning_effort"] = "max";
    check(engine.aiOpenAiConfigPut(strAdmin, strSession, jsBadReason,
                                   "idem-meta-reason")
                  .m_nStatus == 400,
          "元数据：未知 reasoning_effort 被拒");
    Json jsKey = validPutBody(2, "gpt-4o");
    jsKey["reasoning_effort"] = "low";
    jsKey["apikey"] = "sk-must-not-be-accepted";
    check(engine.aiOpenAiConfigPut(strAdmin, strSession, jsKey, "idem-meta-key")
                  .m_nStatus == 400,
          "元数据：新字段请求仍拒绝密钥字段");
    check(engine.aiOpenAiConfigGet().m_jsBody.value("revision", uint64_t{0}) == 2,
          "元数据：被拒写入不改变 revision");

    EngineResult replay = engine.aiOpenAiConfigPut(strAdmin, strSession, jsMeta,
                                                   "idem-meta-v3");
    check(replay.m_nStatus == 200 &&
              replay.m_jsBody.value("revision", uint64_t{0}) == 2,
          "元数据：同键同内容重放返回原 revision");
    Json jsChanged = jsMeta;
    jsChanged["reasoning_effort"] = "medium";
    check(engine.aiOpenAiConfigPut(strAdmin, strSession, jsChanged, "idem-meta-v3")
                  .m_nStatus == 409,
          "元数据：同键异内容 409");

    engine.stop();
}

int runEngineAiConfigUnitTests(const fs::path &pathRoot) {
    testPureHelpers();
    testOldMemberVersionGate(pathRoot);
    testLearnerVersionGate(pathRoot);
    testAdminConfigLifecycle(pathRoot);
    testAdminFeatureAndWorkerLifecycle(pathRoot);
    testConfigMetadataV3(pathRoot);
    testApplyVersionAndValidation(pathRoot);
    std::cout << (g_nEngineFailures == 0 ? "引擎全部通过" : "引擎存在失败") << ": "
              << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures << " 项\n";
    return g_nEngineFailures;
}

}  // namespace

int main() {
    if (const char *szFailStopRoot = std::getenv("SP_ENGINE_UNIT_TICKER_FAILSTOP");
        szFailStopRoot != nullptr && *szFailStopRoot != '\0') {
        return runEngineUnitTickerFailStopChild(std::filesystem::path(szFailStopRoot));
    }
    if (seedLegacyProjectsForTest() || seedRepairSnapshotForTest() ||
        seedLegacyManifestForTest()) {
        return 0;
    }
    const char *szRoot = std::getenv("SP_ENGINE_UNIT_ROOT");
    const std::filesystem::path pathRoot =
        (szRoot != nullptr && *szRoot != '\0') ? std::filesystem::path(szRoot)
                                               : std::filesystem::path("/tmp/sp-engine-unit");
    return runEngineAiConfigUnitTests(pathRoot) == 0 ? 0 : 1;
}
