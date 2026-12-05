/**
 * @file api_http_auth_unit.cpp
 * @brief 专用 AI Worker 凭据的真实 HTTP 认证入口单测。
 *
 * 用真实 DistributedEngine + ApiService + Router/Server（仅回环）验证：
 *   - 专用凭据必须且只能通过 Bearer 提交；Cookie/混合/项目或用户覆盖一律终态 403；
 *   - 已识别但损坏/撤销/账户不满足的键 → 403，绝不回落普通会话或旧项目 Token；
 *   - 普通 browser/program 会话行为不变（能力读取仍 200）；
 *   - 白名单路由（by-ID claim/begin-call/result、带双头的精确 Blob）通过认证后由引擎
 *     继续拒绝（501/403），非白名单路由在认证层被拒。
 *
 * 只用确定性合成摘要与本地临时 RocksDB；不接真实凭据/Provider/网络服务。
 */

#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "api/service.h"
#include "common/config.h"
#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/ai_config.h"
#include "engine/ai_worker_credential.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/webrecord.h"
#include "http/router.h"
#include "http/server.h"

namespace {

using namespace sp;
using namespace sp::engine;
using namespace sp::engine::ai;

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
const std::string kUser = idOf('1');
const std::string kRegistrationId = idOf('3');
const std::string kTask = idOf('7');
const std::string kWindow = idOf('8');
const std::string kBlob = idOf('9');
const std::string kLease = digestOf('d');

struct RawHttpResponse {
    int m_nStatus = 0;
    std::string m_strBody;
};

int connectLoopback(int nPort) {
    for (int nTry = 0; nTry < 200; ++nTry) {
        const int nFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (nFd < 0) return -1;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(nPort));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(nFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
            return nFd;
        }
        ::close(nFd);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return -1;
}

struct HttpOptions {
    std::string m_strBearer;
    std::string m_strCookieName;
    std::string m_strCookieValue;
    std::string m_strBody;
    std::vector<std::pair<std::string, std::string>> m_vHeaders;
};

RawHttpResponse httpRequest(int nPort, const std::string &strMethod,
                            const std::string &strPath, const HttpOptions &options) {
    RawHttpResponse response;
    const int nFd = connectLoopback(nPort);
    if (nFd < 0) return response;
    std::string strRequest = strMethod + " " + strPath + " HTTP/1.1\r\n";
    strRequest += "Host: 127.0.0.1\r\n";
    strRequest += "Connection: close\r\n";
    if (!options.m_strBearer.empty()) {
        strRequest += "Authorization: Bearer " + options.m_strBearer + "\r\n";
    }
    if (!options.m_strCookieName.empty() && !options.m_strCookieValue.empty()) {
        strRequest += "Cookie: " + options.m_strCookieName + "=" +
                      options.m_strCookieValue + "\r\n";
    }
    for (const auto &[strName, strValue] : options.m_vHeaders) {
        strRequest += strName + ": " + strValue + "\r\n";
    }
    if (!options.m_strBody.empty()) {
        strRequest += "Content-Type: application/json\r\n";
        strRequest += "Content-Length: " + std::to_string(options.m_strBody.size()) + "\r\n";
    }
    strRequest += "\r\n";
    strRequest += options.m_strBody;
    size_t nSent = 0;
    while (nSent < strRequest.size()) {
        const ssize_t nWrite =
            ::send(nFd, strRequest.data() + nSent, strRequest.size() - nSent, 0);
        if (nWrite <= 0) {
            ::close(nFd);
            return response;
        }
        nSent += static_cast<size_t>(nWrite);
    }
    std::string strRaw;
    char arrBuffer[4096];
    for (;;) {
        const ssize_t nRead = ::recv(nFd, arrBuffer, sizeof(arrBuffer), 0);
        if (nRead <= 0) break;
        strRaw.append(arrBuffer, static_cast<size_t>(nRead));
    }
    ::close(nFd);
    const size_t nStatusEnd = strRaw.find(' ');
    if (nStatusEnd != std::string::npos) {
        response.m_nStatus = std::atoi(strRaw.c_str() + nStatusEnd + 1);
    }
    const size_t nBody = strRaw.find("\r\n\r\n");
    if (nBody != std::string::npos) response.m_strBody = strRaw.substr(nBody + 4);
    return response;
}

Json responseJson(const RawHttpResponse &response) {
    try {
        return parseJsonStrict(response.m_strBody, "http response");
    } catch (const std::exception &) {
        return Json::object();
    }
}

std::string responseErrorCode(const RawHttpResponse &response) {
    const Json js = responseJson(response);
    return js.contains("error") ? js["error"].value("code", std::string()) : std::string();
}

std::string responseErrorMessage(const RawHttpResponse &response) {
    const Json js = responseJson(response);
    return js.contains("error") ? js["error"].value("message", std::string()) : std::string();
}

void expectResponse(const RawHttpResponse &response, int nStatus,
                    const std::string &strCode, const std::string &strMessagePart,
                    const std::string &strWhat) {
    const std::string strCodeActual = responseErrorCode(response);
    const std::string strMessageActual = responseErrorMessage(response);
    const bool bMessageOk =
        strMessagePart.empty() || strMessageActual.find(strMessagePart) != std::string::npos;
    check(response.m_nStatus == nStatus && strCodeActual == strCode && bMessageOk,
          strWhat + "（得到 " + std::to_string(response.m_nStatus) + "/" + strCodeActual +
              "/" + strMessageActual + "，期望 " + std::to_string(nStatus) + "/" + strCode +
              "/" + strMessagePart + "）");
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

std::string userJson(const std::string &strUserId, bool bDisabled, bool bAdmin) {
    WebUserRecord user;
    user.m_strUserId = strUserId;
    user.m_strUsername = "worker-" + strUserId.substr(0, 4);
    user.m_strUsernameNormalized = user.m_strUsername;
    user.m_strPasswordHash = "hash";
    user.m_strDisplayName = "worker";
    user.m_bDisabled = bDisabled;
    user.m_bAdmin = bAdmin;
    user.i64CreatedAtMs = 1000;
    return encodeWebUser(user);
}

std::string grantJson(const std::string &strUserId, const std::string &strProjectId,
                      bool bCanConvert) {
    WebUserProjectRecord grant;
    grant.m_strUserId = strUserId;
    grant.m_strProjectId = strProjectId;
    grant.m_bCanWrite = false;
    grant.m_jsPermissions =
        bCanConvert ? Json::array({"data.convert"}) : Json::array({"data.read"});
    return encodeUserProject(grant);
}

void seedWorker(MetaState &meta, const std::string &strUserId,
                const std::string &strRegistrationId, bool bUserDisabled,
                bool bUserAdmin, bool bCanConvert, bool bRegistrationEnabled,
                std::uint64_t u64Revision, const std::string &strRawToken,
                bool bRevoked) {
    const int64_t i64Now = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    check(meta.putGeneric(MetaState::cfMeta(), keyUser(strUserId),
                          userJson(strUserId, bUserDisabled, bUserAdmin)),
          "预置账户 " + strUserId);
    check(meta.putGeneric(MetaState::cfMeta(), keyUserProject(strUserId, kProject),
                          grantJson(strUserId, kProject, bCanConvert)),
          "预置项目授权 " + strUserId);
    check(meta.putGeneric(MetaState::cfMeta(), aiWorkerRegistrationKey(strRegistrationId),
                          registrationJson(bRegistrationEnabled, u64Revision, strUserId,
                                           kProject, strRegistrationId)),
          "预置 Worker 登记 " + strUserId);
    AiWorkerCredentialRecord record;
    record.m_strSessionDigest = tokenDigest(strRawToken);
    record.m_strUserId = strUserId;
    record.m_strProjectId = kProject;
    record.m_strWorkerRegistrationId = strRegistrationId;
    record.m_strCredentialGeneration = std::to_string(u64Revision);
    record.m_i64IssuedAtMs = i64Now - 1000;
    record.m_i64ExpiresAtMs = i64Now + 3600000;
    record.m_bRevoked = bRevoked;
    if (bRevoked) {
        record.m_bHasRevokedAtMs = true;
        record.m_i64RevokedAtMs = i64Now - 1;
    }
    const std::string strEncoded = encodeAiWorkerCredentialRecord(record);
    check(!strEncoded.empty(), "编码专用凭据 " + strUserId);
    check(meta.putGeneric(MetaState::cfMeta(),
                          aiWorkerCredentialKey(record.m_strSessionDigest), strEncoded),
          "预置专用凭据 " + strUserId);
}

void seedOrdinarySession(MetaState &meta, const std::string &strUserId,
                         const std::string &strKind, const std::string &strRawToken) {
    const int64_t i64Now = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    WebSessionRecord session;
    session.m_strUserId = strUserId;
    session.m_strProjectId = kProject;
    session.m_strKind = strKind;
    session.m_strScope = "metadata,transfer";
    session.m_strCsrfDigest = "";
    session.i64CreatedAtMs = i64Now - 1000;
    session.i64LastSeenAtMs = i64Now;
    session.i64AbsoluteExpiresMs = i64Now + 3600000;
    session.m_bRevoked = false;
    check(meta.putGeneric(MetaState::cfMeta(),
                          keyWebSession(tokenDigest(strRawToken)),
                          encodeWebSession(session)),
          "预置普通 " + strKind + " 会话");
}

void waitReady(int nPort) {
    for (int nTry = 0; nTry < 200; ++nTry) {
        HttpOptions options;
        const RawHttpResponse response =
            httpRequest(nPort, "GET", "/health/ready", options);
        if (response.m_nStatus == 200) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    check(false, "HTTP：服务未在期限内就绪");
}

RawHttpResponse post(int nPort, const std::string &strPath, const std::string &strBearer,
                     const std::string &strBody,
                     const std::vector<std::pair<std::string, std::string>> &vHeaders = {}) {
    HttpOptions options;
    options.m_strBearer = strBearer;
    options.m_strBody = strBody;
    options.m_vHeaders = vHeaders;
    return httpRequest(nPort, "POST", strPath, options);
}

RawHttpResponse get(int nPort, const std::string &strPath, const std::string &strBearer,
                    const std::vector<std::pair<std::string, std::string>> &vHeaders = {}) {
    HttpOptions options;
    options.m_strBearer = strBearer;
    options.m_vHeaders = vHeaders;
    return httpRequest(nPort, "GET", strPath, options);
}

void runHttpAuthTests(const fs::path &pathRoot) {
    const fs::path pathData = pathRoot / "http-auth";
    std::error_code ecRemove;
    fs::remove_all(pathData, ecRemove);

    const std::string strValidRaw = "synthetic-dedicated-valid-token";
    const std::string strRevokedRaw = "synthetic-dedicated-revoked-token";
    const std::string strCorruptRaw = "synthetic-dedicated-corrupt-token";
    const std::string strDisabledRaw = "synthetic-dedicated-disabled-token";
    const std::string strAdminRaw = "synthetic-dedicated-admin-token";
    const std::string strBrowserRaw = "synthetic-browser-session-token";
    const std::string strProgramRaw = "synthetic-program-session-token";

    Config config = makeEngineConfig(pathData);
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    engine.start();
    waitEngineLeader(engine, "HTTP 认证");
    MetaState &meta = *metaStateForTest(engine);
    // A project ID on the session is not enough: session resolution clears
    // the selection if its project record does not exist.
    check(meta.putProject(kProject, dumpJson({{"project_id", kProject},
                                             {"project_name", "AI HTTP fixture"}})),
          "预置普通会话选中的项目");
    seedWorker(meta, kUser, kRegistrationId, false, false, true, true, 3, strValidRaw,
               false);
    seedWorker(meta, kUser, idOf('a'), false, false, true, true, 3, strRevokedRaw, true);
    seedWorker(meta, idOf('4'), idOf('b'), true, false, true, true, 3, strDisabledRaw,
               false);
    seedWorker(meta, idOf('5'), idOf('c'), false, true, true, true, 3, strAdminRaw, false);
    seedOrdinarySession(meta, kUser, "browser", strBrowserRaw);
    seedOrdinarySession(meta, kUser, "program", strProgramRaw);
    // 损坏记录：键存在但值不可解析，必须 403 且不回落。
    check(meta.putGeneric(MetaState::cfMeta(),
                          aiWorkerCredentialKey(tokenDigest(strCorruptRaw)), "{"),
          "预置损坏专用凭据");
    engine.stop();

    config.m_nPort = pickFreeLoopbackPort();
    check(config.m_nPort != 0, "HTTP：取得回环端口");
    ApiService api(config);
    std::string strError;
    check(api.startEngine(strError), "HTTP：ApiService 启动 " + strError);
    Router router = api.buildRouter();
    Server server(config, std::move(router), api, &api.store());
    server.start();
    std::thread threadServer([&server]() { server.run(); });
    waitReady(config.m_nPort);

    const std::string strClaimPath = "/v1/ai-tasks/" + kTask + "/claim";
    const std::string strBeginPath =
        "/v1/ai-tasks/" + kTask + "/windows/" + kWindow + "/begin-call";
    const std::string strResultPath =
        "/v1/ai-tasks/" + kTask + "/windows/" + kWindow + "/result";
    const std::string strBlobPath = "/v1/blobs/" + kBlob;
    const std::vector<std::pair<std::string, std::string>> vBlobHeaders = {
        {"X-AI-Task-ID", kTask}, {"X-AI-Lease-Token", kLease}};

    // 允许面：认证通过，进入引擎后被真实处理器按"任务不存在"拒绝（未放宽专用身份）。
    // claim 先做执行身份/隔离闸门判定，因此尚未冻结执行描述符时返回 501；begin-call、
    // result 与 Blob 先按路径/双头定位任务，未预置任务时返回 404。两者都不是 401/403
    // 认证拒绝，证明专用 Bearer 已通过认证层。
    expectResponse(post(config.m_nPort, strClaimPath, strValidRaw, "{}"), 501,
                   "ai_execution_unavailable", "",
                   "专用 bearer：by-ID claim 通过认证，引擎按现有隔离闸门拒绝");
    expectResponse(post(config.m_nPort, strBeginPath, strValidRaw, "{}"), 404,
                   "not_found", "任务不存在",
                   "专用 bearer：begin-call 通过认证，引擎按任务查找拒绝");
    expectResponse(post(config.m_nPort, strResultPath, strValidRaw, "{}"), 404,
                   "not_found", "任务不存在",
                   "专用 bearer：result 通过认证，引擎按任务查找拒绝");
    expectResponse(get(config.m_nPort, strBlobPath, strValidRaw, vBlobHeaders), 404,
                   "not_found", "任务不存在",
                   "专用 bearer：带双头 Blob 通过认证，引擎按任务查找拒绝");
    HttpOptions headOptions;
    headOptions.m_strBearer = strValidRaw;
    headOptions.m_vHeaders = vBlobHeaders;
    // HEAD 按契约不回正文；只断言认证通过后的终态状态码。
    expectResponse(httpRequest(config.m_nPort, "HEAD", strBlobPath, headOptions), 404, "",
                   "", "专用 bearer：HEAD Blob 通过认证，引擎按任务查找拒绝");

    // 非白名单：认证层拒绝（不进入普通 handler）。
    for (const auto &[strMethod, strPath, strBody] :
         {std::tuple<std::string, std::string, std::string>{"GET", "/v1/ai-tasks/" + kTask, ""},
          std::tuple<std::string, std::string, std::string>{"POST", "/v1/ai-tasks", "{}"},
          std::tuple<std::string, std::string, std::string>{"GET", "/v1/packages", ""},
          std::tuple<std::string, std::string, std::string>{"POST", "/v1/packages", "{}"},
          std::tuple<std::string, std::string, std::string>{"POST", "/v1/uploads", "{}"},
          std::tuple<std::string, std::string, std::string>{"GET", "/v1/admin/ai-workers", ""},
          std::tuple<std::string, std::string, std::string>{"POST", "/v1/auth/logout", "{}"},
          std::tuple<std::string, std::string, std::string>{"GET", "/v1/ai/capability", ""},
          std::tuple<std::string, std::string, std::string>{"GET",
                                                           "/v1/ai-tasks/" + kTask + "/result",
                                                           ""}}) {
        HttpOptions options;
        options.m_strBearer = strValidRaw;
        options.m_strBody = strBody;
        const RawHttpResponse response =
            httpRequest(config.m_nPort, strMethod, strPath, options);
        expectResponse(response, 403, "forbidden", "专用会话仅允许 AI 任务执行路由",
                       "专用 bearer：拒绝 " + strMethod + " " + strPath);
    }

    // 绑定头/方法/路径精确性。
    expectResponse(get(config.m_nPort, strBlobPath, strValidRaw), 403, "forbidden",
                   "专用会话仅允许 AI 任务执行路由", "专用 bearer：Blob 缺少双头");
    expectResponse(get(config.m_nPort, strBlobPath, strValidRaw,
                       {{"X-AI-Task-ID", kTask}}),
                   403, "forbidden", "专用会话仅允许 AI 任务执行路由",
                   "专用 bearer：Blob 只有 task 头");
    expectResponse(get(config.m_nPort, strBlobPath, strValidRaw,
                       {{"X-AI-Task-ID", kTask}, {"X-AI-Lease-Token", "not-hex"}}),
                   403, "forbidden", "专用会话仅允许 AI 任务执行路由",
                   "专用 bearer：Blob lease 头非法");
    expectResponse(post(config.m_nPort, strClaimPath, strValidRaw, "{}", vBlobHeaders), 403,
                   "forbidden", "专用会话仅允许 AI 任务执行路由",
                   "专用 bearer：生命周期不得携带 Blob 绑定头");
    expectResponse(post(config.m_nPort, strClaimPath + "?project_id=other", strValidRaw,
                        "{}"),
                   403, "forbidden", "专用会话仅允许 AI 任务执行路由",
                   "专用 bearer：拒绝 query 覆盖");

    // 仅 Bearer：Cookie 或混合一律拒绝。
    HttpOptions cookieOnly;
    cookieOnly.m_strCookieName = config.m_strWebAuthCookieName;
    cookieOnly.m_strCookieValue = strValidRaw;
    cookieOnly.m_strBody = "{}";
    expectResponse(httpRequest(config.m_nPort, "POST", strClaimPath, cookieOnly), 403,
                   "forbidden", "专用会话必须且只能使用 Bearer",
                   "专用凭据：Cookie 入口拒绝");
    HttpOptions mixed = cookieOnly;
    mixed.m_strBearer = strValidRaw;
    expectResponse(httpRequest(config.m_nPort, "POST", strClaimPath, mixed), 403,
                   "forbidden", "专用会话必须且只能使用 Bearer",
                   "专用凭据：Cookie+Bearer 混合拒绝");
    {
        HttpOptions options;
        options.m_strBearer = strValidRaw;
        options.m_strBody = "{}";
        options.m_vHeaders = {{"X-Project-ID", kProject}};
        expectResponse(httpRequest(config.m_nPort, "POST", strClaimPath, options), 403,
                       "forbidden", "专用会话不接受项目或用户覆盖",
                       "专用凭据：X-Project-ID 拒绝");
        options.m_vHeaders = {{"X-User-ID", idOf('4')}};
        expectResponse(httpRequest(config.m_nPort, "POST", strClaimPath, options), 403,
                       "forbidden", "专用会话不接受项目或用户覆盖",
                       "专用凭据：X-User-ID 拒绝");
    }

    // 已识别但无效的键：终态 generic 403，绝不回落普通会话/旧令牌。
    for (const char *szRaw : {strRevokedRaw.c_str(), strCorruptRaw.c_str(),
                              strDisabledRaw.c_str(), strAdminRaw.c_str()}) {
        const RawHttpResponse response =
            get(config.m_nPort, "/v1/packages", szRaw);
        expectResponse(response, 403, "forbidden", "专用会话无效",
                       "已识别无效键：拒绝且不回退 " + std::string(szRaw));
        check(response.m_nStatus != 401, "已识别无效键：不是 401 旧令牌回退");
    }

    // 普通 browser/program 会话行为不变。
    {
        HttpOptions browser;
        browser.m_strCookieName = config.m_strWebAuthCookieName;
        browser.m_strCookieValue = strBrowserRaw;
        expectResponse(httpRequest(config.m_nPort, "GET", "/v1/ai/capability", browser), 200,
                       "", "", "普通 browser 会话：能力读取仍 200");
        const RawHttpResponse program =
            get(config.m_nPort, "/v1/ai/capability", strProgramRaw);
        expectResponse(program, 200, "", "", "普通 program 会话：能力读取仍 200");
    }

    server.stop();
    threadServer.join();
    fs::remove_all(pathData, ecRemove);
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
    const fs::path pathRoot = (szRoot != nullptr && *szRoot != '\0')
                                  ? fs::path(szRoot)
                                  : fs::path("/tmp/sp-engine-unit");
    runHttpAuthTests(pathRoot);
    std::cout << (g_nEngineFailures == 0 ? "HTTP 专用认证入口全部通过"
                                         : "HTTP 专用认证入口存在失败")
              << ": " << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures << " 项\n";
    return g_nEngineFailures == 0 ? 0 : 1;
}
