/**
 * @file auth_handlers.cpp
 * @brief 账号登录会话端点的协议翻译。
 *
 * 约束：
 *   - 只解析请求、调用 WebAuthBackend、拼 JSON 与 Set-Cookie；不执行 SQL，不读用户表。
 *   - 登录体上限 16 KiB，切换项目体上限 4 KiB，按声明的 Content-Length 判定。
 *   - 浏览器会话的会话明文只进 Set-Cookie；程序会话只在 JSON 正文返回一次。
 *   - 会话 Cookie 固定 HttpOnly、Secure、SameSite=Strict。
 */

#include <string>

#include "api/service.h"
#include "common/crypto.h"
#include "common/error.h"
#include "common/log.h"
#include "common/textutil.h"

namespace sp {
namespace {

// 登录请求体最大 16 KiB；项目切换 4 KiB（设计文档 §5.3）。
constexpr size_t kMaxLoginBytes = 16 * 1024;
constexpr size_t kMaxAuthBodyBytes = 4 * 1024;

// 取必须存在的字符串字段并校验字节长度上限，缺失、类型不符或超长即 400。
std::string requireStringField(const Json &jsBody, const std::string &strField,
                               size_t nMaxBytes) {
    if (!jsBody.contains(strField) || !jsBody[strField].is_string()) {
        throw err::invalidRequest("字段类型错误: " + strField);
    }
    const std::string strValue = jsBody[strField].get<std::string>();
    if (strValue.size() > nMaxBytes) {
        throw err::invalidRequest("字段过长: " + strField);
    }
    return strValue;
}

// 解析 Content-Type 的媒体类型（去掉参数，转小写，去首尾空白）。
std::string mediaTypeOf(std::string_view vRawContentType) {
    const size_t nSemicolon = vRawContentType.find(';');
    const std::string_view vMedia =
        nSemicolon == std::string_view::npos ? vRawContentType : vRawContentType.substr(0, nSemicolon);
    const size_t nFirst = vMedia.find_first_not_of(" \t");
    if (nFirst == std::string_view::npos) {
        return std::string();
    }
    const size_t nLast = vMedia.find_last_not_of(" \t");
    std::string strOut(vMedia.substr(nFirst, nLast - nFirst + 1));
    for (char &cChar : strOut) {
        if (cChar >= 'A' && cChar <= 'Z') {
            cChar = static_cast<char>(cChar - 'A' + 'a');
        }
    }
    return strOut;
}

// CORS 白名单匹配：逗号分隔列表，逐项去空白后精确匹配。
//
// - 与 src/http/server.cpp 的 corsOriginAllowed 同语义。
// - 这里独立实现：那个函数不在公开头文件里，接入层不为此改动头文件。
bool originInAllowList(const std::string &strOrigin, const std::string &strAllowed) {
    if (strOrigin.empty() || strAllowed.empty()) {
        return false;
    }
    size_t nStart = 0;
    for (;;) {
        const size_t nEnd = strAllowed.find(',', nStart);
        const size_t nStop = nEnd == std::string::npos ? strAllowed.size() : nEnd;
        const size_t nFirst = strAllowed.find_first_not_of(" \t", nStart);
        if (nFirst != std::string::npos && nFirst < nStop) {
            const size_t nLast = strAllowed.find_last_not_of(" \t", nStop - 1);
            if (nLast != std::string::npos &&
                strAllowed.compare(nFirst, nLast - nFirst + 1, strOrigin) == 0) {
                return true;
            }
        }
        if (nEnd == std::string::npos) {
            return false;
        }
        nStart = nEnd + 1;
    }
}

// ASCII 小写化；用于 Origin authority 与 Host 的大小写无关比较。
std::string lowerAscii(std::string strText) {
    for (char &cChar : strText) {
        if (cChar >= 'A' && cChar <= 'Z') {
            cChar = static_cast<char>(cChar - 'A' + 'a');
        }
    }
    return strText;
}

// 取 Origin 的 authority 部分（去掉 scheme）并小写。
//
// - 只比 authority，不比 scheme：TLS 在反向代理终止时服务端看到的是 http，浏览器
//   发出的同源 Origin 却是 https，按 scheme 严格比较会误拒同源登录。
// - host:port 必须与 Host 头一致，跨站来源（攻击者页面的 host）因此无法匹配。
std::string originAuthority(std::string_view vOrigin) {
    const size_t nScheme = vOrigin.find("://");
    const std::string_view vRest =
        nScheme == std::string_view::npos ? vOrigin : vOrigin.substr(nScheme + 3);
    const size_t nSlash = vRest.find('/');
    return lowerAscii(std::string(nSlash == std::string_view::npos ? vRest : vRest.substr(0, nSlash)));
}

// 登录可达性防护（§3.15）：门槛必须卡在协议层。
//
// - 浏览器表单（enctype="text/plain"）能拼出恰好合法的 JSON 正文，把受害者静默登录
//   进攻击者账号。
// - 因此强制 application/json：跨站表单无法设置该媒体类型，只能走 CORS 预检。
// - Origin 存在时只接受白名单内或与请求自身同源的来源。
// - Origin 缺失时拒绝 Sec-Fetch-Site: cross-site。浏览器跨站 POST 一定带 Origin，
//   到不了这一步，这条是纵深防御。
// - 无 Origin 头必须放行：那是非浏览器客户端与同源请求的正常形态。
void requireTrustedLoginRequest(const RequestContext &ctxRequest, const Config &config) {
    const std::string strMedia =
        mediaTypeOf(ctxRequest.m_request.headerOr("content-type", std::string()));
    if (strMedia != "application/json") {
        throw err::invalidRequest("登录请求必须使用 Content-Type: application/json");
    }
    const std::optional<std::string> optOrigin = ctxRequest.m_request.joinedHeader("origin");
    if (optOrigin.has_value() && !optOrigin->empty()) {
        if (originInAllowList(*optOrigin, config.m_strCorsAllowedOrigin)) {
            return;
        }
        // 白名单之外的 Origin：同源请求（浏览器对同源 POST 也会发 Origin）仍放行。
        const std::string strHost = ctxRequest.m_request.headerOr("host", std::string());
        if (!strHost.empty() && originAuthority(*optOrigin) == lowerAscii(strHost)) {
            return;
        }
        throw err::forbidden("拒绝来自未授权来源的登录请求");
    }
    if (ctxRequest.m_request.headerOr("sec-fetch-site", std::string()) == "cross-site") {
        throw err::forbidden("拒绝跨站登录请求");
    }
}

// 拼会话 Cookie 的 Set-Cookie 值；Secure 总是设置，HttpOnly 阻止脚本读取（§3.4）。
std::string buildSessionCookie(const std::string &strName, const std::string &strValue,
                               int nMaxAgeSeconds) {
    return strName + "=" + strValue +
           "; Path=/; HttpOnly; Secure; SameSite=Strict; Max-Age=" + std::to_string(nMaxAgeSeconds);
}

// 会话查询/切换共用的公开 JSON（user + projects + 当前项目 + CSRF + 过期）。
Json sessionPublicJson(const WebSessionInfo &infoSession, const Json &jsProjects,
                       const std::string &strCsrfPlain) {
    return {{"user",
             {{"id", infoSession.m_strUserId},
              {"username", infoSession.m_strUsername},
              {"display_name", infoSession.m_strDisplayName},
              {"admin", infoSession.m_bAdmin}}},
            {"projects", jsProjects},
            {"current_project_id",
             infoSession.m_strProjectId.empty() ? Json(nullptr) : Json(infoSession.m_strProjectId)},
            {"csrf_token", strCsrfPlain},
            {"expires_at", infoSession.m_strExpiresAt}};
}

}  // namespace

void ApiService::handleAuthLogin(RequestContext &ctxRequest) {
    // §3.15：先卡协议层门槛（Content-Type、Sec-Fetch-Site、Origin），再做解析与鉴权。
    requireTrustedLoginRequest(ctxRequest, m_config);
    // 尺寸上限必须按声明的 Content-Length 判定。
    //
    // - 正文超过 BODY_MEMORY_LIMIT 时接入层已把它溢写到临时文件并清空 m_strBody，
    //   只比 m_strBody.size() 在溢写路径上恒为 0，上限形同虚设。
    // - 内存长度检查保留作纵深：对未溢写的小体零成本，也能覆盖"声明长度与实收不一致"
    //   的实现缺陷。
    if (ctxRequest.m_request.m_u64ContentLength > kMaxLoginBytes ||
        ctxRequest.m_strBody.size() > kMaxLoginBytes) {
        throw err::requestTooLarge("登录请求体超过上限");
    }
    const Json jsBody = ctxRequest.parseBodyJson("登录请求体");
    if (!jsBody.is_object()) {
        throw err::invalidRequest("登录请求体必须是 JSON 对象");
    }
    // 字段白名单：只允许 username/password/client，多字段即 400。
    for (const auto &[strKey, jsValue] : jsBody.items()) {
        (void)jsValue;
        if (strKey != "username" && strKey != "password" && strKey != "client") {
            throw err::invalidRequest("登录请求包含未知字段: " + strKey);
        }
    }
    const std::string strUsername = requireStringField(jsBody, "username", 256);
    const std::string strPassword = requireStringField(jsBody, "password", 1024);
    const std::string strClient = requireStringField(jsBody, "client", 16);
    if (strClient != "browser" && strClient != "program") {
        throw err::invalidRequest("client 只能是 browser 或 program");
    }
    WebAuthLogin resLogin;
    std::optional<std::string> optOldSessionDigest;
    if (strClient == "browser" &&
        ctxRequest.m_request.cookieCount(m_config.m_strWebAuthCookieName) == 1) {
        // 只在唯一同名 Cookie 时清理旧会话（§3.4）。
        //
        // - 重复名不择一使用，也不因此拒绝登录：登录凭据在正文里，此时 Cookie 只用于
        //   撤销上一个会话。
        // - 这里返回 401 会让用户连"重新登录恢复"的路径都没有。
        if (const auto optCookie = ctxRequest.m_request.cookieValue(m_config.m_strWebAuthCookieName);
            optCookie.has_value() && !optCookie->empty()) {
            optOldSessionDigest = tokenDigest(*optCookie);
        }
    }
    // 并发许可在正文完整读取、尺寸与结构、来源验证之后才取（§3.1）。
    //
    // - 正文接收期不占用 WEB_LOGIN_CONCURRENCY：慢速客户端无法靠"只发头不发正文"
    //   占满许可。
    // - 取得点晚于上面全部校验、早于 Argon2 验证，正是许可要保护的资源边界。
    acquireLoginPermit(ctxRequest);
    try {
        resLogin = m_upWebAuth->login(strUsername, strPassword, strClient,
                                      ctxRequest.m_strClientIp);
    } catch (const sp::Error &errorLogin) {
        Json jsFields = {{"client", strClient},
                        {"username", sp::usernameFingerprint(normalizeUsername(strUsername))}};
        std::string strReason;
        for (const auto &[strKey, strValue] : errorLogin.m_vAudit) {
            if (strKey == "reason") {
                strReason = strValue;
            }
            jsFields[strKey] = strValue;
        }
        // 锁定与限流各自单独成事件（§8.5 事件清单），再统一记一条 auth.login 失败。
        if (strReason == "locked") {
            auditAuth(ctxRequest, "auth.locked", "failure", jsFields);
        } else if (strReason == "rate_limited") {
            auditAuth(ctxRequest, "auth.rate_limited", "failure", jsFields);
        }
        auditAuth(ctxRequest, "auth.login", "failure", jsFields);
        throw;
    }

    Json jsOut = resLogin.m_jsPublic;
    if (optOldSessionDigest.has_value()) {
        try {
            m_upWebAuth->logout(*optOldSessionDigest);
        } catch (const sp::Error &) {
            // 旧 Cookie 可能已失效；新登录不能因清理失败而失败。
        }
    }
    if (strClient == "browser") {
        // 浏览器会话：会话明文只用于 Set-Cookie，不放进 JSON 正文（§4.1）。
        jsOut.erase("session_token");
    } else {
        // 程序会话：返回会话值，不设置 Cookie。
        jsOut["session_token"] = resLogin.m_strSessionPlain;
    }
    ctxRequest.m_resResponse = Response::json(200, jsOut);
    if (strClient == "browser") {
        ctxRequest.m_resResponse.setHeader(
            "Set-Cookie",
            buildSessionCookie(m_config.m_strWebAuthCookieName, resLogin.m_strSessionPlain,
                               m_config.m_nWebSessionAbsoluteSeconds));
    }
    logInfo("http.auth_login", {{"client", strClient}, {"result", "ok"}});
    auditAuth(ctxRequest, "auth.login", "ok",
              {{"client", strClient},
               {"username", sp::usernameFingerprint(normalizeUsername(strUsername))}});
}

void ApiService::handleAuthSession(RequestContext &ctxRequest) {
    // 认证层已解析会话并存于 ctxRequest.m_infoSession，此处只组装公开视图。
    // 每次查询重新签发 CSRF Token（§4.2）。
    const WebSessionInfo &infoSession = ctxRequest.m_infoSession;
    const std::string strCsrfPlain = randomCsrfToken();
    m_upWebAuth->renewCsrf(infoSession, strCsrfPlain);
    const Json jsProjects = m_upWebAuth->projectsForSession(infoSession);
    ctxRequest.m_resResponse =
        Response::json(200, sessionPublicJson(infoSession, jsProjects, strCsrfPlain));
}

void ApiService::handleAuthProject(RequestContext &ctxRequest) {
    // 浏览器会话用 Cookie 加 CSRF，程序会话用 Bearer 选定其工作项目（§6.5）。
    //
    // - 登录响应的 current_project_id 为 null，程序客户端必须有途径绑定一个项目。
    // - 切换项目体上限 4 KiB，同样按声明长度判定（溢写路径会清空 m_strBody，
    //   见 handleAuthLogin 的说明）；内存检查保留作纵深。
    if (ctxRequest.m_request.m_u64ContentLength > kMaxAuthBodyBytes ||
        ctxRequest.m_strBody.size() > kMaxAuthBodyBytes) {
        throw err::requestTooLarge("请求体超过上限");
    }
    const Json jsBody = ctxRequest.parseBodyJson("切换项目请求体");
    const std::string strProjectId = requireStringField(jsBody, "project_id", 64);
    // §8.5：选项目成功与失败（含无权 404）都要留痕。
    Json jsOut;
    try {
        jsOut = m_upWebAuth->selectProject(ctxRequest.m_infoSession, strProjectId);
    } catch (const sp::Error &errorSelect) {
        auditAuth(ctxRequest, "auth.project_select", "failure",
                  {{"project_id", strProjectId}, {"status", errorSelect.m_nStatus}});
        throw;
    }
    auditAuth(ctxRequest, "auth.project_select", "ok", {{"project_id", strProjectId}});
    // 切换成功后重新签发 CSRF（§4.3）。
    const std::string strCsrfPlain = randomCsrfToken();
    m_upWebAuth->renewCsrf(ctxRequest.m_infoSession, strCsrfPlain);
    jsOut["csrf_token"] = strCsrfPlain;
    ctxRequest.m_resResponse = Response::json(200, jsOut);
}

void ApiService::handleAuthLogout(RequestContext &ctxRequest) {
    // 认证层已解析会话；撤销当前会话（幂等）。程序会话不需要 CSRF。
    m_upWebAuth->logout(ctxRequest.m_infoSession.m_strDigest);
    auditAuth(ctxRequest, "auth.logout", "ok", Json::object());
    ctxRequest.m_resResponse.m_nStatus = 204;
    ctxRequest.m_resResponse.m_strBody.clear();
    ctxRequest.m_resResponse.m_vHeaders.clear();
    // 浏览器同时清理同名 Cookie（§4.4）。
    if (ctxRequest.m_infoSession.m_strKind == "browser") {
        ctxRequest.m_resResponse.setHeader(
            "Set-Cookie", buildSessionCookie(m_config.m_strWebAuthCookieName, "", 0));
    }
}

}  // namespace sp
