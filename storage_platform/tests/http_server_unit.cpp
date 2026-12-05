// HTTP 接入层单测（P3-4）：用 mock Transport 驱动 serveConnection，
// 不依赖真实网络、端口或 TLS 证书。
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

#include "common/config.h"
#include "common/error.h"
#include "http/router.h"
#include "http/server.h"
#include "http/tls.h"

namespace {

int g_nFailures = 0;
int g_nChecks = 0;

void check(bool bCondition, const std::string &strWhat) {
    ++g_nChecks;
    if (!bCondition) {
        ++g_nFailures;
        std::cout << "FAIL  " << strWhat << "\n";
    }
}

class MockTransport final : public sp::Transport {
public:
    MockTransport(std::string strInput, std::string *pOutput, bool *pDrained)
        : m_strInput(std::move(strInput)), m_pOutput(pOutput), m_pDrained(pDrained) {}

    size_t read(char *pBuffer, size_t nSize) override {
        if (m_nPos >= m_strInput.size()) {
            return 0;
        }
        const size_t nCopy = std::min(nSize, m_strInput.size() - m_nPos);
        std::memcpy(pBuffer, m_strInput.data() + m_nPos, nCopy);
        m_nPos += nCopy;
        return nCopy;
    }
    void writeAll(const char *szData, size_t nSize,
                  std::chrono::steady_clock::time_point) override {
        m_pOutput->append(szData, nSize);
    }
    void gracefulShutdown(int) override {}
    void drainBeforeClose(std::chrono::steady_clock::time_point, uint64_t) override {
        if (m_pDrained != nullptr) {
            *m_pDrained = true;
        }
    }
    int releaseFd() override { return -1; }
    bool tls() const override { return false; }

private:
    std::string m_strInput;
    size_t m_nPos = 0;
    std::string *m_pOutput;
    bool *m_pDrained;
};

class TestPipeline final : public sp::RequestPipeline {
public:
    explicit TestPipeline(bool bRejectAuth = false) : m_bRejectAuth(bRejectAuth) {}
    void authenticate(sp::RequestContext &) override {
        if (m_bRejectAuth) {
            throw sp::err::unauthorized("缺少凭据");
        }
    }
    void acquirePermit(sp::RequestContext &) override {}
    void releasePermit(sp::RequestContext &) override {}
    void handle(sp::RequestContext &ctxRequest) override {
        ctxRequest.m_resResponse = sp::Response::json(200, {{"ok", true}});
    }
    void finish(const sp::RequestContext &, double, int) override {}

private:
    bool m_bRejectAuth;
};

sp::Router makeRouter(bool bRequireAuth) {
    sp::Router router;
    sp::Route route;
    route.m_strMethod = "GET";
    route.m_strPattern = "/health";
    route.m_strName = "GET /health";
    route.m_bRequireAuth = bRequireAuth;
    route.m_eAuthMode = bRequireAuth ? sp::AuthMode::kLegacyOrSession : sp::AuthMode::kNone;
    // 认证失败用例需要携带正文：kNone 会在认证前以“不接受请求体”拒绝。
    route.m_eBodyMode = sp::BodyMode::kBuffered;
    route.m_fnHandler = [](sp::RequestContext &ctxRequest) {
        ctxRequest.m_resResponse = sp::Response::json(200, {{"ok", true}});
    };
    router.add(std::move(route));
    return router;
}

class TestServer final : public sp::Server {
public:
    TestServer(const sp::Config &config, sp::Router router, sp::RequestPipeline &pipeline,
               std::string strInput, std::string *pOutput, bool *pDrained)
        : Server(config, std::move(router), pipeline),
          m_strInput(std::move(strInput)), m_pOutput(pOutput), m_pDrained(pDrained) {}

    void run(int hFd, const std::string &strPeer, const std::string &strPeerIp) {
        serveConnectionForTest(hFd, strPeer, strPeerIp);
    }

protected:
    std::unique_ptr<sp::Transport> makeConnectionTransport(int) override {
        return std::make_unique<MockTransport>(m_strInput, m_pOutput, m_pDrained);
    }

private:
    std::string m_strInput;
    std::string *m_pOutput;
    bool *m_pDrained;
};

class ThrowingServer final : public sp::Server {
public:
    ThrowingServer(const sp::Config &config, sp::Router router, sp::RequestPipeline &pipeline)
        : Server(config, std::move(router), pipeline) {}

    void run(int hFd, const std::string &strPeer, const std::string &strPeerIp) {
        serveConnectionForTest(hFd, strPeer, strPeerIp);
    }

protected:
    std::unique_ptr<sp::Transport> makeConnectionTransport(int) override {
        throw std::runtime_error("mock handshake failure");
    }
};

struct RunResult {
    std::string m_strOutput;
    bool m_bDrained = false;
    bool m_bFdClosed = false;
};

RunResult runConnection(const std::string &strInput, bool bRequireAuth, bool bRejectAuth) {
    RunResult result;
    sp::Config config;
    config.m_nHeaderTimeoutSeconds = 5;
    config.m_nResponseTimeoutSeconds = 5;
    config.m_nIdleTimeoutSeconds = 5;
    config.m_nMaxConnectionsPerIp = 0;
    TestPipeline pipeline(bRejectAuth);
    TestServer server(config, makeRouter(bRequireAuth), pipeline, strInput,
                      &result.m_strOutput, &result.m_bDrained);

    int arrFds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, arrFds) != 0) {
        check(false, "创建 socketpair");
        return result;
    }
    server.run(arrFds[0], "127.0.0.1:1234", "127.0.0.1");
    result.m_bFdClosed = ::fcntl(arrFds[0], F_GETFD) == -1;
    ::close(arrFds[1]);
    return result;
}

void testKeepAliveAndSecurityHeaders() {
    const std::string strRequest =
        "GET /health HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\n{}"
        "GET /health HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\n{}";
    const RunResult result = runConnection(strRequest, false, false);
    check(result.m_strOutput.find("HTTP/1.1 200") != std::string::npos,
          "正常请求返回 200");
    check(result.m_strOutput.find("HTTP/1.1 200") != result.m_strOutput.rfind("HTTP/1.1 200"),
          "keep-alive 上处理两条请求");
    check(result.m_strOutput.find("X-Content-Type-Options: nosniff") != std::string::npos,
          "响应带 X-Content-Type-Options");
    check(result.m_strOutput.find("X-Frame-Options: DENY") != std::string::npos,
          "响应带 X-Frame-Options");
    check(result.m_strOutput.find("Referrer-Policy: no-referrer") != std::string::npos,
          "响应带 Referrer-Policy");
}

void testMalformedHead() {
    const RunResult result = runConnection(
        "GET /health HTTP/1.1\r\nBadHeader\r\n\r\n", false, false);
    check(result.m_strOutput.find("HTTP/1.1 400") != std::string::npos, "坏头部返回 400");
}

void testMethodMismatch() {
    const RunResult result = runConnection(
        "POST /health HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n", false, false);
    check(result.m_strOutput.find("HTTP/1.1 405") != std::string::npos, "方法不匹配返回 405");
    check(result.m_strOutput.find("Allow: GET") != std::string::npos, "405 带 Allow 头");
}

void testEarlyRejectDrains() {
    const RunResult result = runConnection(
        "GET /health HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nabcdefghij", true, true);
    check(result.m_strOutput.find("HTTP/1.1 401") != std::string::npos, "认证失败返回 401");
    check(result.m_bDrained, "早拒答在关闭前排空正文");
}

void testTransportFactoryFailure() {
    sp::Config config;
    config.m_nHeaderTimeoutSeconds = 5;
    TestPipeline pipeline(false);
    ThrowingServer server(config, makeRouter(false), pipeline);
    int arrFds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, arrFds) != 0) {
        check(false, "创建 socketpair");
        return;
    }
    server.run(arrFds[0], "127.0.0.1:1234", "127.0.0.1");
    check(::fcntl(arrFds[0], F_GETFD) == -1, "握手失败后 fd 被关闭");
    ::close(arrFds[1]);
}

}  // namespace

int runHttpServerUnitTests() {
    g_nFailures = 0;
    g_nChecks = 0;
    testKeepAliveAndSecurityHeaders();
    testMalformedHead();
    testMethodMismatch();
    testEarlyRejectDrains();
    testTransportFactoryFailure();
    return g_nFailures;
}
