/**
 * @file engine_ai_worker_scope_unit.cpp
 * @brief AI Worker 生产入口范围判定的纯策略单测。
 *
 * 覆盖：精确路由/方法白名单、通用读/写/管理拒绝、租约头语法与绑定、专用身份与
 * program/browser 的显式区分、项目/登记/generation 固定、撤销/过期/停用、花费前
 * 二次判定，以及旧隔离夹具只在隔离模式生效。不启动引擎、不读 RocksDB、不访问网络。
 */

#include <cstdint>
#include <iostream>
#include <string>
#include <utility>

#include "engine/ai_worker_scope.h"

namespace {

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

const std::string kProject = "0123456789abcdef0123456789abcdef";
const std::string kUser = "fedcba9876543210fedcba9876543210";
const std::string kTask = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
const std::string kWindow = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
const std::string kBlob = "cccccccccccccccccccccccccccccccc";
const std::string kLease =
    "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
const std::string kSessionDigest(64u, 'e');
const std::string kRegistrationId = "11111111111111111111111111111111";
const std::string kGeneration = "dep-2026-12-01";
constexpr std::int64_t kNowMs = 1800000000000;

std::string claimPath() { return "/v1/ai-tasks/" + kTask + "/claim"; }
std::string beginPath() {
    return "/v1/ai-tasks/" + kTask + "/windows/" + kWindow + "/begin-call";
}
std::string resultPath() {
    return "/v1/ai-tasks/" + kTask + "/windows/" + kWindow + "/result";
}
std::string blobPath() { return "/v1/blobs/" + kBlob; }

AiWorkerScopeInput dedicatedInput(const std::string &strMethod,
                                  const std::string &strPath) {
    AiWorkerScopeInput input;
    input.m_eMode = AiWorkerScopeMode::kProduction;
    input.m_i64NowMs = kNowMs;
    input.m_request.m_strMethod = strMethod;
    input.m_request.m_strPath = strPath;
    input.m_request.m_strProjectId = kProject;
    input.m_session.m_strSessionKind = kAiWorkerDedicatedSessionKind;
    input.m_session.m_strUserId = kUser;
    input.m_session.m_strSessionDigest = kSessionDigest;
    input.m_session.m_strProjectId = kProject;
    input.m_session.m_i64AbsoluteExpiresMs = kNowMs + 600000;
    input.m_session.m_strWorkerRegistrationId = kRegistrationId;
    input.m_session.m_strCredentialGeneration = kGeneration;
    input.m_registration.m_bFound = true;
    input.m_registration.m_strId = kRegistrationId;
    input.m_registration.m_strUserId = kUser;
    input.m_registration.m_strProjectId = kProject;
    input.m_registration.m_bEnabled = true;
    input.m_registration.m_strCredentialGeneration = kGeneration;
    return input;
}

AiWorkerScopeInput programInput(const std::string &strMethod,
                                const std::string &strPath) {
    AiWorkerScopeInput input;
    input.m_eMode = AiWorkerScopeMode::kProduction;
    input.m_i64NowMs = kNowMs;
    input.m_request.m_strMethod = strMethod;
    input.m_request.m_strPath = strPath;
    input.m_request.m_strProjectId = kProject;
    input.m_session.m_strSessionKind = kAiWorkerSessionKindProgram;
    input.m_session.m_strUserId = kUser;
    input.m_session.m_strSessionDigest = kSessionDigest;
    input.m_session.m_strProjectId = kProject;
    input.m_session.m_i64AbsoluteExpiresMs = kNowMs + 600000;
    input.m_registration.m_bFound = true;
    input.m_registration.m_strId = kRegistrationId;
    input.m_registration.m_strUserId = kUser;
    input.m_registration.m_strProjectId = kProject;
    input.m_registration.m_bEnabled = true;
    return input;
}

void setBlobHeaders(AiWorkerScopeInput &input) {
    input.m_request.m_bHasTaskHeader = true;
    input.m_request.m_strTaskIdHeader = kTask;
    input.m_request.m_bHasLeaseHeader = true;
    input.m_request.m_strLeaseTokenHeader = kLease;
}

void expect(const AiWorkerScopeInput &input, AiWorkerScopeDecision eExpected,
            const std::string &strWhat) {
    const AiWorkerScopeDecision eActual = evaluateAiWorkerScope(input);
    check(eActual == eExpected,
          strWhat + "：期望 " + aiWorkerScopeDecisionCode(eExpected) + "，实际 " +
              aiWorkerScopeDecisionCode(eActual));
}

void testRouteParsing() {
    AiWorkerIngressRoute route =
        parseAiWorkerIngressRoute("POST", "/v1/ai-tasks/" + kTask + "/claim");
    check(route.m_eKind == AiWorkerRouteKind::kClaim && route.m_bPathRecognized &&
              route.m_strTaskId == kTask,
          "路由：by-ID claim 精确解析");

    route = parseAiWorkerIngressRoute("POST", beginPath());
    check(route.m_eKind == AiWorkerRouteKind::kBeginCall && route.m_bPathRecognized &&
              route.m_strTaskId == kTask && route.m_strWindowId == kWindow,
          "路由：begin-call 精确解析");

    route = parseAiWorkerIngressRoute("POST", resultPath());
    check(route.m_eKind == AiWorkerRouteKind::kWindowResult && route.m_bPathRecognized,
          "路由：result 精确解析");

    route = parseAiWorkerIngressRoute("GET", blobPath());
    check(route.m_eKind == AiWorkerRouteKind::kLeaseScopedBlob && route.m_bPathRecognized &&
              route.m_strBlobId == kBlob,
          "路由：GET 精确 Blob");

    route = parseAiWorkerIngressRoute("HEAD", blobPath());
    check(route.m_eKind == AiWorkerRouteKind::kLeaseScopedBlob,
          "路由：HEAD 精确 Blob");

    route = parseAiWorkerIngressRoute("GET", "/v1/ai-tasks/" + kTask + "/claim");
    check(route.m_eKind == AiWorkerRouteKind::kDenied && route.m_bPathRecognized,
          "路由：claim 只接受 POST");

    route = parseAiWorkerIngressRoute("PUT", blobPath());
    check(route.m_eKind == AiWorkerRouteKind::kDenied && route.m_bPathRecognized,
          "路由：Blob 只接受 GET/HEAD");

    for (const std::string &strPath :
         {"/v1/ai-tasks/" + kTask + "/claim/",
          "/v1/ai-tasks/" + kTask + "/claim?x=1",
          "/v1/ai-tasks/" + kTask + "/claim/extra",
          "/v1/ai-tasks/" + kTask + "/claim//",
          "/v1/ai-tasks/" + kTask + "/../claim",
          "/v1/ai-tasks/" + kTask + "/claim%00",
          "v1/ai-tasks/" + kTask + "/claim"}) {
        route = parseAiWorkerIngressRoute("POST", strPath);
        check(route.m_eKind == AiWorkerRouteKind::kDenied && !route.m_bPathRecognized,
              "路由：拒绝可疑路径 " + strPath);
    }

    route = parseAiWorkerIngressRoute(
        "POST", "/v1/ai-tasks/" + std::string(32u, 'A') + "/claim");
    check(route.m_eKind == AiWorkerRouteKind::kDenied && !route.m_bPathRecognized,
          "路由：大写/非 hex ID 拒绝");

    route = parseAiWorkerIngressRoute(
        "POST", "/v1/ai-tasks/" + std::string(200u, 'a'));
    check(route.m_eKind == AiWorkerRouteKind::kDenied && !route.m_bPathRecognized,
          "路由：超过 128 字节的路径先拒绝");

    route = parseAiWorkerIngressRoute(
        "POST", "/v1/ai-tasks/" + kTask + "/windows/" + kWindow + "/begin-call/x");
    check(route.m_eKind == AiWorkerRouteKind::kDenied && !route.m_bPathRecognized,
          "路由：超过六段的路径拒绝");

    for (const std::string &strPath :
         {std::string("/v1/ai-tasks/") + kTask, std::string("/v1/ai-tasks"),
          std::string("/v1/ai-tasks/claim"), std::string("/v1/packages"),
          std::string("/v1/uploads"), std::string("/v1/admin/ai-workers"),
          std::string("/v1/ai-tasks/") + kTask + "/heartbeat",
          std::string("/v1/ai-tasks/") + kTask + "/complete",
          std::string("/v1/ai-tasks/") + kTask + "/fail"}) {
        route = parseAiWorkerIngressRoute("POST", strPath);
        check(route.m_eKind == AiWorkerRouteKind::kDenied && !route.m_bPathRecognized,
              "路由：白名单外路径拒绝 " + strPath);
    }
}

void testLeaseSyntax() {
    check(isAiWorkerScopeId(kTask), "租约语法：32hex ID 合法");
    check(!isAiWorkerScopeId(std::string(32u, 'A')), "租约语法：大写 ID 非法");
    check(!isAiWorkerScopeId(std::string(31u, 'a')), "租约语法：31hex 非法");
    check(!isAiWorkerScopeId(std::string(33u, 'a')), "租约语法：33hex 非法");
    check(!isAiWorkerScopeId("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"), "租约语法：非 hex 非法");
    check(!isAiWorkerScopeId(""), "租约语法：空 ID 非法");

    check(isAiWorkerScopeDigest(kLease), "租约语法：64hex token 合法");
    check(!isAiWorkerScopeDigest(std::string(63u, 'd')), "租约语法：63hex token 非法");
    check(!isAiWorkerScopeDigest(std::string(64u, 'D')), "租约语法：大写 token 非法");
    check(!isAiWorkerScopeDigest(""), "租约语法：空 token 非法");
}

void testDedicatedAllowlist() {
    expect(dedicatedInput("POST", claimPath()), AiWorkerScopeDecision::kAllow,
           "专用：claim 允许");
    expect(dedicatedInput("POST", beginPath()), AiWorkerScopeDecision::kAllow,
           "专用：begin-call 允许");
    expect(dedicatedInput("POST", resultPath()), AiWorkerScopeDecision::kAllow,
           "专用：result 允许");

    AiWorkerScopeInput blob = dedicatedInput("GET", blobPath());
    setBlobHeaders(blob);
    expect(blob, AiWorkerScopeDecision::kAllow, "专用：带双头 GET Blob 允许");

    blob = dedicatedInput("HEAD", blobPath());
    setBlobHeaders(blob);
    expect(blob, AiWorkerScopeDecision::kAllow, "专用：带双头 HEAD Blob 允许");

    blob = dedicatedInput("GET", blobPath());
    setBlobHeaders(blob);
    blob.m_request.m_strExpectedTaskId = kTask;
    expect(blob, AiWorkerScopeDecision::kAllow, "专用：固定 task 匹配允许");
}

void testQcQueueScope() {
    const std::string strPath = "/v1/ai-tasks/next-qc";
    const auto route = parseAiWorkerIngressRoute("GET", strPath);
    check(route.m_eKind == AiWorkerRouteKind::kNextQcTask && route.m_strTaskId.empty(),
          "QC 队列：只匹配字面量路径，不被当作任务 ID");
    auto input = dedicatedInput("GET", strPath);
    expect(input, AiWorkerScopeDecision::kAllow, "QC 队列：允许专用凭据");
    input.m_request.m_strQuery = "project_id=other";
    expect(input, AiWorkerScopeDecision::kDenyRouteNotAllowed, "QC 队列：拒绝查询串");
    input = dedicatedInput("GET", strPath);
    setBlobHeaders(input);
    expect(input, AiWorkerScopeDecision::kDenyUnexpectedLeaseHeader, "QC 队列：不得携带租约头");
    expect(dedicatedInput("POST", strPath), AiWorkerScopeDecision::kDenyMethodNotAllowed,
           "QC 队列：不接受写请求");
    input = programInput("GET", strPath);
    input.m_eMode = AiWorkerScopeMode::kIsolatedFixture;
    input.m_registration.m_bLegacyFixture = true;
    expect(input, AiWorkerScopeDecision::kDenyNotDedicated,
           "QC 队列：即使隔离夹具也不能以普通程序凭据取任务");
}

void testDenyGeneralReadWriteAdmin() {
    expect(dedicatedInput("GET", claimPath()), AiWorkerScopeDecision::kDenyMethodNotAllowed,
           "拒绝：claim 使用 GET");
    expect(dedicatedInput("POST", blobPath()), AiWorkerScopeDecision::kDenyMethodNotAllowed,
           "拒绝：Blob 使用 POST");

    for (const std::pair<std::string, std::string> &item :
         {std::make_pair(std::string("GET"), "/v1/ai-tasks/" + kTask),
          std::make_pair(std::string("POST"), std::string("/v1/ai-tasks")),
          std::make_pair(std::string("GET"), std::string("/v1/packages")),
          std::make_pair(std::string("POST"), std::string("/v1/uploads")),
          std::make_pair(std::string("GET"), std::string("/v1/admin/ai-workers")),
          std::make_pair(std::string("PUT"),
                         std::string("/v1/admin/ai/openai-config")),
          std::make_pair(std::string("GET"), claimPath() + "/extra"),
          std::make_pair(std::string("POST"),
                         "/v1/ai-tasks/" + kTask + "/heartbeat")}) {
        expect(dedicatedInput(item.first, item.second),
               AiWorkerScopeDecision::kDenyRouteNotAllowed,
               "拒绝：通用读/写/管理或白名单外路由 " + item.first + " " + item.second);
    }
}

void testBlobHeaderBinding() {
    AiWorkerScopeInput blob = dedicatedInput("GET", blobPath());
    expect(blob, AiWorkerScopeDecision::kDenyLeaseMissing, "Blob：缺少双头");

    blob = dedicatedInput("GET", blobPath());
    blob.m_request.m_bHasTaskHeader = true;
    blob.m_request.m_strTaskIdHeader = kTask;
    expect(blob, AiWorkerScopeDecision::kDenyLeaseMissing, "Blob：只有 task 头");

    blob = dedicatedInput("GET", blobPath());
    blob.m_request.m_bHasLeaseHeader = true;
    blob.m_request.m_strLeaseTokenHeader = kLease;
    expect(blob, AiWorkerScopeDecision::kDenyLeaseMissing, "Blob：只有 lease 头");

    blob = dedicatedInput("GET", blobPath());
    setBlobHeaders(blob);
    blob.m_request.m_strTaskIdHeader = std::string(31u, 'a');
    expect(blob, AiWorkerScopeDecision::kDenyLeaseInvalid, "Blob：task 头形状非法");

    blob = dedicatedInput("GET", blobPath());
    setBlobHeaders(blob);
    blob.m_request.m_strLeaseTokenHeader = std::string(63u, 'd');
    expect(blob, AiWorkerScopeDecision::kDenyLeaseInvalid, "Blob：lease 头长度非法");

    blob = dedicatedInput("GET", blobPath());
    setBlobHeaders(blob);
    blob.m_request.m_strLeaseTokenHeader = std::string(64u, 'D');
    expect(blob, AiWorkerScopeDecision::kDenyLeaseInvalid, "Blob：lease 头大写非法");

    blob = dedicatedInput("GET", blobPath());
    setBlobHeaders(blob);
    blob.m_request.m_strExpectedTaskId = std::string(32u, 'b');
    expect(blob, AiWorkerScopeDecision::kDenyLeaseTaskMismatch,
           "Blob：固定 task 与头不一致");

    AiWorkerScopeInput claim = dedicatedInput("POST", claimPath());
    claim.m_request.m_bHasTaskHeader = true;
    claim.m_request.m_strTaskIdHeader = kTask;
    claim.m_request.m_bHasLeaseHeader = true;
    claim.m_request.m_strLeaseTokenHeader = kLease;
    expect(claim, AiWorkerScopeDecision::kDenyUnexpectedLeaseHeader,
           "生命周期调用不得携带 Blob 绑定头");
}

void testIdentityExplicit() {
    AiWorkerScopeInput input = dedicatedInput("POST", claimPath());
    input.m_session.m_strSessionKind.clear();
    expect(input, AiWorkerScopeDecision::kDenyNoIdentity, "身份：缺少会话类别");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_strSessionKind = "api_worker";
    expect(input, AiWorkerScopeDecision::kDenyNoIdentity, "身份：未知会话类别");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_strSessionKind = kAiWorkerSessionKindBrowser;
    expect(input, AiWorkerScopeDecision::kDenyNotDedicated,
           "身份：browser 不是专用 Worker");

    input = programInput("POST", claimPath());
    expect(input, AiWorkerScopeDecision::kDenyNotDedicated,
           "身份：program 不是专用 Worker");

    input = programInput("POST", claimPath());
    input.m_registration.m_bLegacyFixture = true;
    expect(input, AiWorkerScopeDecision::kDenyLegacyFixtureInProduction,
           "身份：生产拒绝 legacy fixture program");

    input = programInput("POST", claimPath());
    input.m_eMode = AiWorkerScopeMode::kIsolatedFixture;
    input.m_registration.m_bLegacyFixture = true;
    expect(input, AiWorkerScopeDecision::kAllow, "隔离夹具：program + legacy claim 允许");

    input = programInput("GET", blobPath());
    input.m_eMode = AiWorkerScopeMode::kIsolatedFixture;
    input.m_registration.m_bLegacyFixture = true;
    setBlobHeaders(input);
    expect(input, AiWorkerScopeDecision::kAllow, "隔离夹具：program + legacy Blob 允许");

    // 旧夹具同样失败关闭：缺失到期时间不再视为“无期限”。
    input = programInput("POST", claimPath());
    input.m_eMode = AiWorkerScopeMode::kIsolatedFixture;
    input.m_registration.m_bLegacyFixture = true;
    input.m_session.m_i64AbsoluteExpiresMs = 0;
    expect(input, AiWorkerScopeDecision::kDenySessionExpired,
           "隔离夹具：缺失到期时间失败关闭");

    input = programInput("POST", claimPath());
    input.m_eMode = AiWorkerScopeMode::kIsolatedFixture;
    input.m_registration.m_bLegacyFixture = true;
    input.m_session.m_strSessionKind = kAiWorkerSessionKindBrowser;
    expect(input, AiWorkerScopeDecision::kDenyNotDedicated,
           "隔离夹具：browser 仍拒绝");

    input = dedicatedInput("POST", claimPath());
    input.m_registration.m_bLegacyFixture = true;
    expect(input, AiWorkerScopeDecision::kDenyLegacyFixtureInProduction,
           "身份：专用凭据不得建立在 legacy fixture 上");
}

void testDedicatedBinding() {
    AiWorkerScopeInput input = dedicatedInput("POST", claimPath());
    input.m_session.m_bRevoked = true;
    expect(input, AiWorkerScopeDecision::kDenySessionRevoked, "绑定：会话已撤销");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_i64AbsoluteExpiresMs = kNowMs;
    expect(input, AiWorkerScopeDecision::kDenySessionExpired, "绑定：会话恰好到期");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_i64AbsoluteExpiresMs = kNowMs - 1;
    expect(input, AiWorkerScopeDecision::kDenySessionExpired, "绑定：会话已过期");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_i64AbsoluteExpiresMs = 0;
    expect(input, AiWorkerScopeDecision::kDenySessionExpired,
           "绑定：缺失到期时间失败关闭");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_i64AbsoluteExpiresMs = -1;
    expect(input, AiWorkerScopeDecision::kDenySessionExpired,
           "绑定：负到期时间失败关闭");

    input = dedicatedInput("POST", claimPath());
    input.m_i64NowMs = 0;
    expect(input, AiWorkerScopeDecision::kDenyContextInvalid, "绑定：缺少可信时间");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_bAdmin = true;
    expect(input, AiWorkerScopeDecision::kDenyAdminNotAllowed, "绑定：专用 Worker 不得为管理员");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_strProjectId = std::string(32u, '0');
    expect(input, AiWorkerScopeDecision::kDenyProjectMismatch, "绑定：会话项目与请求不符");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_strProjectId.clear();
    expect(input, AiWorkerScopeDecision::kDenyProjectMismatch, "绑定：会话未选择项目");

    input = dedicatedInput("POST", claimPath());
    input.m_registration.m_strProjectId = std::string(32u, '0');
    expect(input, AiWorkerScopeDecision::kDenyProjectMismatch, "绑定：登记项目与请求不符");

    input = dedicatedInput("POST", claimPath());
    input.m_registration.m_bFound = false;
    expect(input, AiWorkerScopeDecision::kDenyRegistrationMissing, "绑定：登记缺失");

    input = dedicatedInput("POST", claimPath());
    input.m_registration.m_bEnabled = false;
    expect(input, AiWorkerScopeDecision::kDenyRegistrationDisabled, "绑定：登记已停用");

    input = dedicatedInput("POST", claimPath());
    input.m_registration.m_strId = std::string(32u, '2');
    expect(input, AiWorkerScopeDecision::kDenyRegistrationMismatch, "绑定：登记 ID 不符");

    input = dedicatedInput("POST", claimPath());
    input.m_registration.m_strUserId = std::string(32u, '3');
    expect(input, AiWorkerScopeDecision::kDenyRegistrationMismatch, "绑定：登记用户不符");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_strWorkerRegistrationId.clear();
    expect(input, AiWorkerScopeDecision::kDenyRegistrationMismatch,
           "绑定：会话未固定登记 ID");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_strCredentialGeneration = "dep-other";
    expect(input, AiWorkerScopeDecision::kDenyGenerationMismatch,
           "绑定：generation 不符");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_strCredentialGeneration.clear();
    expect(input, AiWorkerScopeDecision::kDenyGenerationMismatch,
           "绑定：generation 缺失失败关闭");

    input = dedicatedInput("POST", claimPath());
    input.m_session.m_strSessionDigest.clear();
    expect(input, AiWorkerScopeDecision::kDenyNoIdentity, "绑定：缺少会话摘要");
}

void testLifecycleTaskBinding() {
    const std::string strOther = "99999999999999999999999999999999";
    for (const std::string &strPath : {claimPath(), beginPath(), resultPath()}) {
        AiWorkerScopeInput input = dedicatedInput("POST", strPath);
        input.m_request.m_strExpectedTaskId = kTask;
        expect(input, AiWorkerScopeDecision::kAllow,
               "生命周期：固定 task 匹配允许 " + strPath);
        input = dedicatedInput("POST", strPath);
        input.m_request.m_strExpectedTaskId = strOther;
        expect(input, AiWorkerScopeDecision::kDenyLeaseTaskMismatch,
               "生命周期：固定 task 跨 ID 拒绝 " + strPath);
    }
    // Blob 的 task 来自双头；固定 task 不符时使用同一 stable code。
    AiWorkerScopeInput blob = dedicatedInput("GET", blobPath());
    setBlobHeaders(blob);
    blob.m_request.m_strExpectedTaskId = strOther;
    expect(blob, AiWorkerScopeDecision::kDenyLeaseTaskMismatch,
           "生命周期：Blob 固定 task 跨 ID 拒绝");
}

void testPreSpendRecheck() {
    AiWorkerScopeInput input = dedicatedInput("POST", beginPath());
    check(recheckAiWorkerScopeBeforeSpend(input) == AiWorkerScopeDecision::kAllow,
          "花费前：有效 begin-call 允许");

    input = dedicatedInput("POST", claimPath());
    check(recheckAiWorkerScopeBeforeSpend(input) ==
              AiWorkerScopeDecision::kDenyRouteNotAllowed,
          "花费前：非 begin-call 拒绝");

    input = dedicatedInput("POST", beginPath());
    check(evaluateAiWorkerScope(input) == AiWorkerScopeDecision::kAllow,
          "花费前：准入先允许");
    input.m_session.m_bRevoked = true;
    check(recheckAiWorkerScopeBeforeSpend(input) ==
              AiWorkerScopeDecision::kDenySessionRevoked,
          "花费前：准入后撤销立即拒绝");

    input = dedicatedInput("POST", beginPath());
    input.m_registration.m_bEnabled = false;
    check(recheckAiWorkerScopeBeforeSpend(input) ==
              AiWorkerScopeDecision::kDenyRegistrationDisabled,
          "花费前：准入后停用立即拒绝");

    input = dedicatedInput("POST", beginPath());
    input.m_registration.m_strCredentialGeneration = "dep-rotated";
    check(recheckAiWorkerScopeBeforeSpend(input) ==
              AiWorkerScopeDecision::kDenyGenerationMismatch,
          "花费前：generation 轮换立即拒绝");
}

void testSurfaceClassifier() {
    AiWorkerIngressRequest request;
    request.m_strMethod = "POST";
    request.m_strPath = claimPath();
    check(classifyAiWorkerIngressSurface(request) == AiWorkerScopeDecision::kAllow,
          "表面闸门：claim 允许");

    request.m_strQuery = "project_id=other";
    check(classifyAiWorkerIngressSurface(request) ==
              AiWorkerScopeDecision::kDenyRouteNotAllowed,
          "表面闸门：拒绝任意 query");

    request.m_strQuery.clear();
    request.m_strPath = beginPath();
    request.m_bHasTaskHeader = true;
    request.m_strTaskIdHeader = kTask;
    check(classifyAiWorkerIngressSurface(request) ==
              AiWorkerScopeDecision::kDenyUnexpectedLeaseHeader,
          "表面闸门：生命周期拒绝 Blob 绑定头");

    request.m_bHasTaskHeader = false;
    request.m_bHasLeaseHeader = false;
    request.m_strMethod = "GET";
    request.m_strPath = blobPath();
    check(classifyAiWorkerIngressSurface(request) == AiWorkerScopeDecision::kDenyLeaseMissing,
          "表面闸门：Blob 缺少双头");

    request.m_bHasTaskHeader = true;
    request.m_strTaskIdHeader = kTask;
    request.m_bHasLeaseHeader = true;
    request.m_strLeaseTokenHeader = kLease;
    check(classifyAiWorkerIngressSurface(request) == AiWorkerScopeDecision::kAllow,
          "表面闸门：Blob 双头允许");

    request.m_strExpectedTaskId = std::string(32u, 'b');
    check(classifyAiWorkerIngressSurface(request) ==
              AiWorkerScopeDecision::kDenyLeaseTaskMismatch,
          "表面闸门：固定 task 不符拒绝");
}

void testNoOrdinaryFallback() {
    // 识别到专用凭据后，任何非白名单请求都必须是显式拒绝，不能“回落”成普通 API。
    for (const std::pair<std::string, std::string> &item :
         {std::make_pair(std::string("GET"), "/v1/ai-tasks/" + kTask),
          std::make_pair(std::string("GET"), std::string("/v1/packages")),
          std::make_pair(std::string("POST"), std::string("/v1/packages")),
          std::make_pair(std::string("GET"), std::string("/v1/admin/ai-workers")),
          std::make_pair(std::string("DELETE"), std::string("/v1/uploads/x"))}) {
        const AiWorkerScopeDecision eDecision =
            evaluateAiWorkerScope(dedicatedInput(item.first, item.second));
        check(!aiWorkerScopeAllowed(eDecision),
              "无回退：专用凭据不得放行普通路由 " + item.first + " " + item.second);
    }

    AiWorkerScopeInput input = dedicatedInput("POST", claimPath());
    input.m_registration.m_bFound = false;
    check(!aiWorkerScopeAllowed(evaluateAiWorkerScope(input)),
          "无回退：登记缺失时不得放行 claim");
}

void testStableCodes() {
    check(std::string(aiWorkerScopeDecisionCode(AiWorkerScopeDecision::kAllow)) == "allow",
          "稳定码：allow");
    check(std::string(aiWorkerScopeDecisionCode(
              AiWorkerScopeDecision::kDenyLeaseTaskMismatch)) ==
              "ai_worker_scope_lease_task_mismatch",
          "稳定码：lease task mismatch");
    check(std::string(aiWorkerScopeDecisionCode(
              AiWorkerScopeDecision::kDenyLegacyFixtureInProduction)) ==
              "ai_worker_scope_legacy_fixture_in_production",
          "稳定码：legacy fixture in production");
    check(std::string(aiWorkerRouteKindCode(AiWorkerRouteKind::kBeginCall)) == "begin_call",
          "稳定码：begin_call 路由");
    check(classifyAiWorkerIdentityKind(kAiWorkerDedicatedSessionKind) ==
              AiWorkerIdentityKind::kDedicatedWorker,
          "稳定码：显式专用类别");
}

}  // namespace

int main() {
    testRouteParsing();
    testLeaseSyntax();
    testDedicatedAllowlist();
    testQcQueueScope();
    testDenyGeneralReadWriteAdmin();
    testBlobHeaderBinding();
    testIdentityExplicit();
    testDedicatedBinding();
    testLifecycleTaskBinding();
    testSurfaceClassifier();
    testPreSpendRecheck();
    testNoOrdinaryFallback();
    testStableCodes();

    std::cout << "AI Worker 入口范围：" << g_nChecks << " 项检查，失败 " << g_nFailures
              << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
