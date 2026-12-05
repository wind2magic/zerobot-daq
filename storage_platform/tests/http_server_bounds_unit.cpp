// HTTP 接入层单测（P3-4）：真实环回 TCP + 真自签证书，只经公开 API
// （Server::start()/run()/stop()）驱动接入层，不依赖任何仅测试可见的私有钩子，
// 因此测到的是生产代码路径而不是 mock。
//
// 每条用例都注明"判别点"：把对应实现分支撤销（截止值改大/分支删除/上限恒真）后，
// 该用例必须失败——否则它只是在记录现状，不能证明实现存在。
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "common/config.h"
#include "common/error.h"
#include "common/log.h"
#include "common/metrics.h"
#include "http/router.h"
#include "http/server.h"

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

// 关键实测量：与判据一起打印，供评审对账时直接引用，不必复跑。
void note(const std::string &strText) {
    std::cout << "NOTE  " << strText << "\n";
}

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void sleepMs(int64_t llMs) {
    std::this_thread::sleep_for(std::chrono::milliseconds(llMs));
}

// ---- 测试服务器：只走公开 API -------------------------------------------------

// 取一个当前空闲的环回端口：先 bind(0) 读回端口再关闭，随后由被测服务器绑定。
// 与服务器之间的竞态窗口极小，且 start() 失败会换端口重试。
int pickFreePort() {
    const int hFd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (hFd < 0) {
        return -1;
    }
    int nOne = 1;
    ::setsockopt(hFd, SOL_SOCKET, SO_REUSEADDR, &nOne, sizeof(nOne));
    struct sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    int nPort = -1;
    if (::bind(hFd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) == 0) {
        socklen_t nLength = sizeof(address);
        if (::getsockname(hFd, reinterpret_cast<struct sockaddr *>(&address), &nLength) == 0) {
            nPort = static_cast<int>(ntohs(address.sin_port));
        }
    }
    ::close(hFd);
    return nPort;
}

int connectTo(int nPort, int nRecvBufBytes = 0) {
    const int hFd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (hFd < 0) {
        return -1;
    }
    if (nRecvBufBytes > 0) {
        ::setsockopt(hFd, SOL_SOCKET, SO_RCVBUF, &nRecvBufBytes, sizeof(nRecvBufBytes));
    }
    struct sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(nPort));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(hFd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) != 0) {
        ::close(hFd);
        return -1;
    }
    return hFd;
}

bool sendAll(int hFd, const std::string &strData) {
    size_t nSent = 0;
    while (nSent < strData.size()) {
        const ssize_t nBytes = ::send(hFd, strData.data() + nSent, strData.size() - nSent,
                                      MSG_NOSIGNAL);
        if (nBytes > 0) {
            nSent += static_cast<size_t>(nBytes);
            continue;
        }
        if (nBytes < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

struct ReadOutcome {
    std::string m_strData;
    bool m_bClosed = false;    // 对端已关闭（FIN 或 RST）
    bool m_bReset = false;     // 关闭方式为 RST（对端未读走数据就 close）
    int64_t m_nClosedAtMs = -1;
};

// 读到连接关闭或总预算到期；预算内无数据时按 nIdleMs 轮询，不提前退出。
ReadOutcome readUntilClose(int hFd, int64_t llTotalMs, int nIdleMs = 200) {
    ReadOutcome outcome;
    const int64_t llStart = nowMs();
    std::array<char, 16 * 1024> arrBuffer {};
    for (;;) {
        const int64_t llElapsed = nowMs() - llStart;
        if (llElapsed >= llTotalMs) {
            return outcome;
        }
        struct pollfd resPoll {};
        resPoll.fd = hFd;
        resPoll.events = POLLIN;
        const int64_t llWait = std::min<int64_t>(nIdleMs, llTotalMs - llElapsed);
        const int nReady = ::poll(&resPoll, 1, static_cast<int>(llWait > 0 ? llWait : 1));
        if (nReady < 0) {
            if (errno == EINTR) {
                continue;
            }
            return outcome;
        }
        if (nReady == 0) {
            continue;
        }
        const ssize_t nBytes = ::recv(hFd, arrBuffer.data(), arrBuffer.size(), 0);
        if (nBytes > 0) {
            outcome.m_strData.append(arrBuffer.data(), static_cast<size_t>(nBytes));
            continue;
        }
        if (nBytes == 0) {
            outcome.m_bClosed = true;
            outcome.m_nClosedAtMs = nowMs() - llStart;
            return outcome;
        }
        if (errno == EINTR) {
            continue;
        }
        // ECONNRESET 等：对端以 RST 终止。
        outcome.m_bClosed = true;
        outcome.m_bReset = true;
        outcome.m_nClosedAtMs = nowMs() - llStart;
        return outcome;
    }
}

// 只窥探不消费：判断服务端是否已关闭连接（用于"占着连接不放"的用例）。
bool peerClosed(int hFd) {
    struct pollfd resPoll {};
    resPoll.fd = hFd;
    resPoll.events = POLLIN;
    if (::poll(&resPoll, 1, 0) <= 0) {
        return false;
    }
    char cByte = 0;
    const ssize_t nBytes = ::recv(hFd, &cByte, 1, MSG_PEEK | MSG_DONTWAIT);
    return nBytes == 0;
}

size_t countOccurrences(const std::string &strText, const std::string &strNeedle) {
    if (strNeedle.empty()) {
        return 0;
    }
    size_t nCount = 0;
    for (size_t nPos = strText.find(strNeedle); nPos != std::string::npos;
         nPos = strText.find(strNeedle, nPos + strNeedle.size())) {
        ++nCount;
    }
    return nCount;
}

int64_t metricValue(const std::string &strName) {
    const std::string strText = sp::Metrics::instance().render();
    size_t nStart = 0;
    while (nStart < strText.size()) {
        const size_t nEnd = strText.find('\n', nStart);
        const std::string strLine =
            strText.substr(nStart, nEnd == std::string::npos ? std::string::npos : nEnd - nStart);
        if (strLine.compare(0, strName.size() + 1, strName + " ") == 0) {
            return std::strtoll(strLine.c_str() + strName.size() + 1, nullptr, 10);
        }
        if (nEnd == std::string::npos) {
            break;
        }
        nStart = nEnd + 1;
    }
    return 0;
}

class TestPipeline final : public sp::RequestPipeline {
public:
    enum class Mode { kJson, kBigBody };

    void authenticate(sp::RequestContext &) override {
        if (m_bRejectAuth) {
            throw sp::err::unauthorized("缺少凭据");
        }
    }
    void acquirePermit(sp::RequestContext &) override {}
    void releasePermit(sp::RequestContext &) override {}
    void handle(sp::RequestContext &ctxRequest) override {
        ctxRequest.m_resResponse = sp::Response::json(200, {{"ok", true}});
        if (m_eMode == Mode::kBigBody) {
            // 慢读客户端用例：正文必须远大于内核收发缓冲区之和，否则一次 send 就能
            // 全部入队，写侧永远不会阻塞，响应截止也就无从触发。
            ctxRequest.m_resResponse.m_strBody.assign(m_nBigBodyBytes, 'x');
        }
    }
    void finish(const sp::RequestContext &, double, int) override {}

    bool m_bRejectAuth = false;
    Mode m_eMode = Mode::kJson;
    size_t m_nBigBodyBytes = 32u << 20;
};

sp::Route makeRoute(const std::string &strMethod, const std::string &strPattern, bool bRequireAuth,
                    sp::BodyMode eBodyMode) {
    sp::Route route;
    route.m_strMethod = strMethod;
    route.m_strPattern = strPattern;
    route.m_strName = strMethod + " " + strPattern;
    route.m_bRequireAuth = bRequireAuth;
    route.m_eAuthMode = bRequireAuth ? sp::AuthMode::kLegacyOrSession : sp::AuthMode::kNone;
    route.m_eBodyMode = eBodyMode;
    route.m_fnHandler = [](sp::RequestContext &ctxRequest) {
        ctxRequest.m_resResponse = sp::Response::json(200, {{"handler", true}});
    };
    return route;
}

sp::Router makeRouter() {
    sp::Router router;
    // 无正文、无认证的健康检查：keep-alive 与 405 用例用。
    router.add(makeRoute("GET", "/health", false, sp::BodyMode::kNone));
    // 需要认证 + 缓冲正文：早拒答（401）用例用。
    router.add(makeRoute("POST", "/secure", true, sp::BodyMode::kBuffered));
    return router;
}

sp::Config makeConfig(int nHeaderTimeoutSeconds, int nResponseTimeoutSeconds,
                      int nIdleTimeoutSeconds, int nConnectionLimit, int nMaxPerIp) {
    sp::Config config;
    config.m_strListenAddress = "127.0.0.1";
    config.m_nConnectionLimit = nConnectionLimit;
    config.m_nMaxConnectionsPerIp = nMaxPerIp;
    config.m_nHeaderTimeoutSeconds = nHeaderTimeoutSeconds;
    config.m_nResponseTimeoutSeconds = nResponseTimeoutSeconds;
    config.m_nIdleTimeoutSeconds = nIdleTimeoutSeconds;
    // 单请求总时长是另一条独立预算：调大，避免它在用例里先于被测预算生效。
    config.m_nReceiveTimeoutSeconds = 600;
    config.m_nHandshakeTimeoutSeconds = 2;
    // 关停宽限调小：用例结束时不让 stop() 白等默认的 10 s。
    config.m_nShutdownGraceSeconds = 1;
    return config;
}

class ServerHarness {
public:
    ServerHarness(const sp::Config &pConfig, sp::Router router, sp::RequestPipeline &refPipeline)
        : m_config(pConfig), m_router(std::move(router)), m_pPipeline(&refPipeline) {}
    ~ServerHarness() { stop(); }

    bool start() {
        for (int nAttempt = 0; nAttempt < 5; ++nAttempt) {
            const int nPort = pickFreePort();
            if (nPort <= 0) {
                return false;
            }
            m_config.m_nPort = nPort;
            try {
                m_upServer = std::make_unique<sp::Server>(m_config, m_router, *m_pPipeline);
                m_upServer->start();
            } catch (const std::exception &pError) {
                std::cout << "启动测试服务器失败: " << pError.what() << "\n";
                m_upServer.reset();
                return false;
            }
            m_nPort = nPort;
            m_thread = std::thread([this] { m_upServer->run(); });
            return true;
        }
        return false;
    }

    void stop() {
        if (m_upServer != nullptr) {
            m_upServer->stop();
        }
        if (m_thread.joinable()) {
            m_thread.join();
        }
        m_upServer.reset();
    }

    int port() const { return m_nPort; }

private:
    sp::Config m_config;
    sp::Router m_router;
    sp::RequestPipeline *m_pPipeline;
    std::unique_ptr<sp::Server> m_upServer;
    std::thread m_thread;
    int m_nPort = -1;
};

// ---- 用例 1：keep-alive 上顺序处理两条请求 ------------------------------------

void testKeepAliveReusesConnection() {
    TestPipeline pipeline;
    ServerHarness server(makeConfig(5, 5, 60, 4, 0), makeRouter(), pipeline);
    if (!server.start()) {
        check(false, "keep-alive：测试服务器启动");
        return;
    }
    const int hFd = connectTo(server.port());
    check(hFd >= 0, "keep-alive：建立连接");
    if (hFd >= 0) {
        // 判别点：若接入层在首个响应后关闭连接（keep-alive 判定被撤销），第二条请求
        // 只能拿到一个 200，计数断言失败。
        const std::string strRequests =
            "GET /health HTTP/1.1\r\nHost: x\r\n\r\n"
            "GET /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        check(sendAll(hFd, strRequests), "keep-alive：一次写出两条请求");
        const ReadOutcome outcome = readUntilClose(hFd, 4000);
        check(countOccurrences(outcome.m_strData, "HTTP/1.1 200") == 2,
              "keep-alive：同一连接依次返回两条 200（实际 " +
                  std::to_string(countOccurrences(outcome.m_strData, "HTTP/1.1 200")) + " 条）");
        check(outcome.m_bClosed, "keep-alive：Connection: close 后服务端关闭连接");
        check(!outcome.m_bReset, "keep-alive：关闭为有序 FIN（不是 RST）");
        ::close(hFd);
    }
    server.stop();
}

// ---- 用例 2：坏请求头 -> 400 --------------------------------------------------

void testMalformedHeadRejected() {
    TestPipeline pipeline;
    ServerHarness server(makeConfig(5, 5, 60, 4, 0), makeRouter(), pipeline);
    if (!server.start()) {
        check(false, "坏头部：测试服务器启动");
        return;
    }
    const int hFd = connectTo(server.port());
    check(hFd >= 0, "坏头部：建立连接");
    if (hFd >= 0) {
        check(sendAll(hFd, "GET /health HTTP/1.1\r\nBadHeader\r\n\r\n"), "坏头部：发送无冒号的头");
        const ReadOutcome outcome = readUntilClose(hFd, 4000);
        check(outcome.m_strData.find("HTTP/1.1 400") != std::string::npos,
              "坏头部：返回 400（实际响应首行: " +
                  outcome.m_strData.substr(0, outcome.m_strData.find("\r\n")) + "）");
        check(outcome.m_bClosed, "坏头部：响应后关闭连接");
        ::close(hFd);
    }
    server.stop();
}

// ---- 用例 3：路径匹配但方法不支持 -> 405 + Allow ------------------------------

void testMethodMismatch() {
    TestPipeline pipeline;
    ServerHarness server(makeConfig(5, 5, 60, 4, 0), makeRouter(), pipeline);
    if (!server.start()) {
        check(false, "405：测试服务器启动");
        return;
    }
    const int hFd = connectTo(server.port());
    check(hFd >= 0, "405：建立连接");
    if (hFd >= 0) {
        check(sendAll(hFd, "POST /health HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n"),
              "405：发送方法不匹配的请求");
        const ReadOutcome outcome = readUntilClose(hFd, 4000);
        check(outcome.m_strData.find("HTTP/1.1 405") != std::string::npos, "405：返回 405");
        // 判别点：Allow 由 Router::allowedMethods 汇总；删除该分支只剩 405 而无 Allow。
        check(outcome.m_strData.find("Allow: GET") != std::string::npos, "405：带 Allow: GET");
        ::close(hFd);
    }
    server.stop();
}

// ---- 用例 4：认证早拒答（未读正文）在关闭前排空 --------------------------------

void testEarlyRejectDrainsBody() {
    TestPipeline pipeline;
    pipeline.m_bRejectAuth = true;
    ServerHarness server(makeConfig(10, 10, 60, 4, 0), makeRouter(), pipeline);
    if (!server.start()) {
        check(false, "早拒答：测试服务器启动");
        return;
    }
    const int hFd = connectTo(server.port());
    check(hFd >= 0, "早拒答：建立连接");
    if (hFd >= 0) {
        // 声明 1 MiB 正文，只写前 10 KiB：认证在正文消费前失败，服务端未读的正文
        // 还留在接收队列里，正是"直接 close 会变 RST"的形态。
        std::string strRequest =
            "POST /secure HTTP/1.1\r\nHost: x\r\nContent-Length: 1000000\r\n\r\n";
        strRequest.append(10 * 1024, 'a');
        check(sendAll(hFd, strRequest), "早拒答：发送请求头与部分正文");
        const ReadOutcome outcome = readUntilClose(hFd, 5000);
        check(outcome.m_strData.find("HTTP/1.1 401") != std::string::npos, "早拒答：返回 401");
        check(outcome.m_bClosed, "早拒答：连接在预算内关闭（未永久占用）");
        // 判别点：撤销 drainBeforeEarlyClose（半关写 + 有界排空）后，接收队列里仍有
        // 未读正文，close 会让内核发 RST，客户端读到 ECONNRESET 而不是 EOF。
        check(!outcome.m_bReset, "早拒答：关闭前排空，客户端读到 FIN 而非 RST");
        check(outcome.m_strData.find("unauthorized") != std::string::npos ||
                  outcome.m_strData.find("\"error\"") != std::string::npos,
              "早拒答：401 带 JSON 错误正文（响应完整可读）");
        ::close(hFd);
    }
    server.stop();
}

// ---- 用例 5：头部超时（HEADER_TIMEOUT_SECONDS） -------------------------------

void testHeaderTimeoutClosesHalfHeader() {
    // 判别点：头部截止从**首个字节**起算且独立于空闲/总时长预算。把该截止退回
    // RECEIVE_TIMEOUT_SECONDS（600 s）后，慢速客户端每 250 ms 送 1 字节就能一直
    // 续期，连接在 5 s 观察窗内不会关闭，本用例失败。
    TestPipeline pipeline;
    ServerHarness server(makeConfig(1, 30, 60, 4, 0), makeRouter(), pipeline);
    if (!server.start()) {
        check(false, "头部超时：测试服务器启动");
        return;
    }
    const int hFd = connectTo(server.port());
    check(hFd >= 0, "头部超时：建立连接");
    if (hFd >= 0) {
        check(sendAll(hFd, "GET /health HTTP/1.1\r\nHost: x\r\n"), "头部超时：发送半截请求头");
        const int64_t llStart = nowMs();
        bool bClosed = false;
        int64_t llClosedAtMs = -1;
        std::string strReceived;
        std::array<char, 4096> arrBuffer {};
        while (nowMs() - llStart < 5000) {
            struct pollfd resPoll {};
            resPoll.fd = hFd;
            resPoll.events = POLLIN;
            const int nReady = ::poll(&resPoll, 1, 250);
            if (nReady > 0) {
                const ssize_t nBytes = ::recv(hFd, arrBuffer.data(), arrBuffer.size(), 0);
                if (nBytes > 0) {
                    strReceived.append(arrBuffer.data(), static_cast<size_t>(nBytes));
                    continue;
                }
                if (nBytes == 0 || (errno != EINTR && errno != EAGAIN)) {
                    bClosed = true;
                    llClosedAtMs = nowMs() - llStart;
                    break;
                }
            }
            // 每轮 1 字节续期：远小于 1 s 的头部截止，慢速客户端不能靠进展重置截止。
            const ssize_t nSent = ::send(hFd, "X", 1, MSG_NOSIGNAL);
            if (nSent <= 0 && errno != EINTR && errno != EAGAIN) {
                bClosed = true;
                llClosedAtMs = nowMs() - llStart;
                break;
            }
        }
        note("头部超时：半截头连接在 " +
             (bClosed ? std::to_string(llClosedAtMs) + " ms 被关闭" : std::string("观察窗内未关闭")) +
             "（HEADER_TIMEOUT_SECONDS=1）");
        check(bClosed, "头部超时：服务端在观察窗内关闭连接（未永久占用连接线程）");
        check(llClosedAtMs >= 900,
              "头部超时：未在首个字节前就被关（实测 " +
                  (llClosedAtMs < 0 ? std::string("未关闭")
                                    : std::to_string(llClosedAtMs) + " ms") + "）");
        check(strReceived.find("HTTP/1.1 200") == std::string::npos,
              "头部超时：未把半截请求头当作完整请求处理");
        ::close(hFd);
    }
    server.stop();
}

// ---- 用例 6：响应/发送超时（RESPONSE_TIMEOUT_SECONDS） ------------------------

void testResponseTimeoutAbortsSlowReader() {
    // 判别点：响应截止是**绝对**的（从开始写最终响应前取一次，部分进展不重置）。
    // 去掉该截止后，服务端会随客户端逐步腾空内核缓冲而写完全部 32 MiB 正文，
    // 客户端最终读满全文，"未写完"断言失败。
    TestPipeline pipeline;
    pipeline.m_eMode = TestPipeline::Mode::kBigBody;
    const size_t nBodyBytes = pipeline.m_nBigBodyBytes;
    ServerHarness server(makeConfig(30, 1, 60, 4, 0), makeRouter(), pipeline);
    if (!server.start()) {
        check(false, "响应超时：测试服务器启动");
        return;
    }
    // 用默认收发缓冲（不刻意缩小）：既保证 32 MiB 一次写不完而阻塞在截止上，
    // 也让"实现被撤销"时客户端仍能快速读完全文——两个断言都能判别。
    const int hFd = connectTo(server.port());
    check(hFd >= 0, "响应超时：建立连接");
    if (hFd >= 0) {
        check(sendAll(hFd, "GET /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"),
              "响应超时：发送请求");
        // 先不读：让内核收/发队列被填满，写侧阻塞在绝对截止上（截止 = 1 s）。
        sleepMs(1500);
        const ReadOutcome outcome = readUntilClose(hFd, 10000);
        note("响应超时：慢读客户端（前 1.5 s 不读）收到 " +
             std::to_string(outcome.m_strData.size()) + " 字节 / 正文 " +
             std::to_string(nBodyBytes) + " 字节，关闭=" + (outcome.m_bClosed ? "是" : "否") +
             "，开始读后 " + std::to_string(outcome.m_nClosedAtMs) +
             " ms 即读到关闭（RESPONSE_TIMEOUT_SECONDS=1）");
        check(outcome.m_bClosed, "响应超时：服务端终止连接（未无限挂在写侧）");
        check(!outcome.m_strData.empty(), "响应超时：已开始写响应头/正文");
        check(outcome.m_strData.size() < nBodyBytes,
              "响应超时：未写完整个正文即中止（已收 " +
                  std::to_string(outcome.m_strData.size()) + " / " +
                  std::to_string(nBodyBytes) + " 字节）");
        ::close(hFd);
    }
    server.stop();
}

// ---- 用例 7：单 IP 并发连接上限（MAX_CONNECTIONS_PER_IP） ---------------------

void testMaxConnectionsPerIp() {
    // 判别点：上限判定在 accept 阶段（acquireIpSlot 恒真则第 3 条连接保持打开，
    // "被关闭"断言失败）；计数字段与拒绝计数同时消失。
    TestPipeline pipeline;
    ServerHarness server(makeConfig(30, 30, 60, 8, 2), makeRouter(), pipeline);
    if (!server.start()) {
        check(false, "单 IP 上限：测试服务器启动");
        return;
    }
    const int64_t llRejectedBefore = metricValue("sp_connections_rejected_ip_total");
    const int hFd1 = connectTo(server.port());
    const int hFd2 = connectTo(server.port());
    check(hFd1 >= 0 && hFd2 >= 0, "单 IP 上限：前两条连接建立");
    sleepMs(500);  // 让 accept 阶段把两个名额都占上
    check(!peerClosed(hFd1) && !peerClosed(hFd2), "单 IP 上限：已占满名额的连接保持打开");

    const int hFd3 = connectTo(server.port());
    check(hFd3 >= 0, "单 IP 上限：第三条连接完成 TCP 握手");
    if (hFd3 >= 0) {
        const ReadOutcome outcome = readUntilClose(hFd3, 3000);
        check(outcome.m_bClosed, "单 IP 上限：第三条连接被服务端关闭（拒绝）");
        check(outcome.m_strData.empty(), "单 IP 上限：拒绝发生在 accept 阶段（无响应字节）");
        const int64_t llRejectedDelta =
            metricValue("sp_connections_rejected_ip_total") - llRejectedBefore;
        note("单 IP 上限：第 3 条连接在 " + std::to_string(outcome.m_nClosedAtMs) +
             " ms 被拒（无响应字节 = accept 阶段关闭），"
             "sp_connections_rejected_ip_total +" + std::to_string(llRejectedDelta));
        check(llRejectedDelta >= 1,
              "单 IP 上限：拒绝计数 sp_connections_rejected_ip_total 增加");
        ::close(hFd3);
    }

    // 占桶与放桶口径一致：释放一个名额后，新连接必须被正常服务。
    if (hFd1 >= 0) {
        ::close(hFd1);
    }
    sleepMs(500);
    const int hFd4 = connectTo(server.port());
    check(hFd4 >= 0, "单 IP 上限：释放名额后新连接建立");
    if (hFd4 >= 0) {
        check(sendAll(hFd4, "GET /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"),
              "单 IP 上限：释放名额后发送请求");
        const ReadOutcome outcome = readUntilClose(hFd4, 4000);
        check(outcome.m_strData.find("HTTP/1.1 200") != std::string::npos,
              "单 IP 上限：名额释放后请求被正常服务（桶计数未泄漏）");
        ::close(hFd4);
    }
    if (hFd2 >= 0) {
        ::close(hFd2);
    }
    if (hFd1 >= 0) {
        ::close(hFd1);
    }
    server.stop();
}

// ---- 用例 8：TLS 握手失败（真实自签证书） ------------------------------------

bool writeSelfSignedCert(const std::filesystem::path &pathCert,
                         const std::filesystem::path &pathKey) {
    EVP_PKEY_CTX *pKeyContext = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    if (pKeyContext == nullptr) {
        return false;
    }
    bool bOk = EVP_PKEY_keygen_init(pKeyContext) == 1 &&
               EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pKeyContext, NID_X9_62_prime256v1) == 1;
    EVP_PKEY *pKey = nullptr;
    if (bOk) {
        bOk = EVP_PKEY_keygen(pKeyContext, &pKey) == 1;
    }
    EVP_PKEY_CTX_free(pKeyContext);
    X509 *pCert = nullptr;
    if (bOk) {
        pCert = X509_new();
        bOk = pCert != nullptr;
    }
    if (bOk) {
        X509_set_version(pCert, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(pCert), 1);
        X509_gmtime_adj(X509_getm_notBefore(pCert), 0);
        X509_gmtime_adj(X509_getm_notAfter(pCert), 3600);
        X509_set_pubkey(pCert, pKey);
        X509_NAME *pName = X509_get_subject_name(pCert);
        bOk = X509_NAME_add_entry_by_txt(pName, "CN", MBSTRING_ASC,
                                         reinterpret_cast<const unsigned char *>("localhost"), -1,
                                         -1, 0) == 1;
        if (bOk) {
            X509_set_issuer_name(pCert, pName);
            bOk = X509_sign(pCert, pKey, EVP_sha256()) > 0;
        }
    }
    if (bOk) {
        BIO *pBioCert = BIO_new_file(pathCert.c_str(), "w");
        BIO *pBioKey = BIO_new_file(pathKey.c_str(), "w");
        bOk = pBioCert != nullptr && pBioKey != nullptr &&
              PEM_write_bio_X509(pBioCert, pCert) == 1 &&
              PEM_write_bio_PrivateKey(pBioKey, pKey, nullptr, nullptr, 0, nullptr, nullptr) == 1;
        if (pBioCert != nullptr) {
            BIO_free(pBioCert);
        }
        if (pBioKey != nullptr) {
            BIO_free(pBioKey);
        }
    }
    if (pCert != nullptr) {
        X509_free(pCert);
    }
    if (pKey != nullptr) {
        EVP_PKEY_free(pKey);
    }
    return bOk;
}

void testTlsHandshakeFailure() {
    // 判别点：用真实自签证书走 TlsContext + makeTlsTransport 的生产路径（不是 mock
    // 工厂抛异常）。撤销"握手失败即关闭"的分支后，明文连接会一直挂着（"被关闭"断言
    // 失败）；撤销失败的 fd 关闭则会泄漏连接。
    namespace fs = std::filesystem;
    const fs::path pathDir =
        fs::temp_directory_path() / ("sp-http-unit-tls-" + std::to_string(::getpid()));
    std::error_code resEc;
    fs::remove_all(pathDir, resEc);
    fs::create_directories(pathDir, resEc);
    const fs::path pathCert = pathDir / "cert.pem";
    const fs::path pathKey = pathDir / "key.pem";
    check(writeSelfSignedCert(pathCert, pathKey), "TLS 握手失败：生成自签证书");

    sp::Config config = makeConfig(30, 30, 60, 4, 0);
    config.m_strTlsCert = pathCert.string();
    config.m_strTlsKey = pathKey.string();
    TestPipeline pipeline;
    ServerHarness server(config, makeRouter(), pipeline);
    if (!server.start()) {
        check(false, "TLS 握手失败：测试服务器启动");
        fs::remove_all(pathDir, resEc);
        return;
    }

    // 1) 对 TLS 端口发明文：握手失败，连接必须被关闭且不能当作 HTTP 处理。
    const int hBadFd = connectTo(server.port());
    check(hBadFd >= 0, "TLS 握手失败：建立明文连接");
    if (hBadFd >= 0) {
        check(sendAll(hBadFd, "GET /health HTTP/1.1\r\nHost: x\r\n\r\n"),
              "TLS 握手失败：向 TLS 端口发送明文请求");
        const ReadOutcome outcome = readUntilClose(hBadFd, 5000);
        check(outcome.m_bClosed, "TLS 握手失败：服务端关闭连接");
        check(outcome.m_nClosedAtMs >= 0 && outcome.m_nClosedAtMs < 5000,
              "TLS 握手失败：关闭发生在握手超时预算内");
        check(outcome.m_strData.find("HTTP/1.1") == std::string::npos,
              "TLS 握手失败：未把明文当 HTTP 请求处理");
        ::close(hBadFd);
    }

    // 2) 握手失败不得影响后续正常连接：真实 TLS 客户端必须完成握手并拿到 200。
    SSL_CTX *pClientContext = SSL_CTX_new(TLS_client_method());
    check(pClientContext != nullptr, "TLS 握手失败：创建客户端上下文");
    if (pClientContext != nullptr) {
        SSL_CTX_set_verify(pClientContext, SSL_VERIFY_NONE, nullptr);
        for (int nRound = 0; nRound < 2; ++nRound) {
            const int hFd = connectTo(server.port());
            check(hFd >= 0, "TLS：正常连接建立（第 " + std::to_string(nRound + 1) + " 轮）");
            if (hFd < 0) {
                continue;
            }
            struct timeval tpTimeout {};
            tpTimeout.tv_sec = 5;
            tpTimeout.tv_usec = 0;
            ::setsockopt(hFd, SOL_SOCKET, SO_RCVTIMEO, &tpTimeout, sizeof(tpTimeout));
            ::setsockopt(hFd, SOL_SOCKET, SO_SNDTIMEO, &tpTimeout, sizeof(tpTimeout));
            SSL *pSsl = SSL_new(pClientContext);
            bool bOk = pSsl != nullptr && SSL_set_fd(pSsl, hFd) == 1 && SSL_connect(pSsl) == 1;
            check(bOk, "TLS 握手失败后：后续客户端仍能完成 TLS 握手");
            if (bOk) {
                const std::string strRequest =
                    "GET /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
                bOk = SSL_write(pSsl, strRequest.data(),
                                static_cast<int>(strRequest.size())) > 0;
                std::string strResponse;
                std::array<char, 4096> arrBuffer {};
                for (;;) {
                    const int nBytes = SSL_read(pSsl, arrBuffer.data(),
                                                static_cast<int>(arrBuffer.size()));
                    if (nBytes <= 0) {
                        break;
                    }
                    strResponse.append(arrBuffer.data(), static_cast<size_t>(nBytes));
                }
                check(bOk && strResponse.find("HTTP/1.1 200") != std::string::npos,
                      "TLS 握手失败后：正常 TLS 请求返回 200");
            }
            if (pSsl != nullptr) {
                SSL_shutdown(pSsl);
                SSL_free(pSsl);
            }
            ::close(hFd);
        }
        SSL_CTX_free(pClientContext);
    }

    server.stop();
    fs::remove_all(pathDir, resEc);
}

}  // namespace

int main() {
    // 服务端的告警日志会在用例中真实触发（超时/拒绝/握手失败）：重定向到临时文件，
    // 保持用例输出只含判据结果，同时保留日志供排查。
    namespace fs = std::filesystem;
    const fs::path pathLogDir =
        fs::temp_directory_path() / ("sp-http-unit-log-" + std::to_string(::getpid()));
    std::error_code resEc;
    fs::create_directories(pathLogDir, resEc);
    sp::logConfigure((pathLogDir / "server.log").string(), (pathLogDir / "audit.log").string(),
                     sp::LogLevel::kError);

    testKeepAliveReusesConnection();
    testMalformedHeadRejected();
    testMethodMismatch();
    testEarlyRejectDrainsBody();
    testHeaderTimeoutClosesHalfHeader();
    testResponseTimeoutAbortsSlowReader();
    testMaxConnectionsPerIp();
    testTlsHandshakeFailure();

    std::cout << (g_nFailures == 0 ? "HTTP 接入层单测全部通过" : "HTTP 接入层单测存在失败")
              << ": " << g_nChecks << " 项检查，失败 " << g_nFailures << " 项\n";
    sp::logShutdown();
    return g_nFailures == 0 ? 0 : 1;
}
