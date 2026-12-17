/**
 * @file server.cpp
 * @brief HTTP/1.x 接入层：监听、连接线程、请求循环与响应写出。
 *
 * 约束：
 *   - 每个连接一个线程，请求级并发由 RequestPipeline 的许可额度控制，超限返回 429。
 *   - 读取缓冲固定大小：头部 16 KiB，正文 64 KiB，不随请求体大小增长。
 *   - 所有等待都有界：收尾、排空与请求总时长各自有绝对截止。
 *   - 监听 fd 只在 start 成功后写入，close 只发生在所有连接线程退出之后。
 *   - 响应已写出后，收尾失败只记日志，不再向客户端追加错误。
 */

#include "http/server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#include "common/crypto.h"
#include "common/error.h"
#include "common/fsutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/netaddr.h"
#include "common/pathcheck.h"
#include "common/timeutil.h"

namespace sp {
namespace {

constexpr size_t kMaxHeadBytes = 32 * 1024;
constexpr size_t kStreamChunk = 64 * 1024;
constexpr size_t kFileChunk = 256 * 1024;
// accept 资源耗尽（EMFILE/ENFILE/ENOBUFS/ENOMEM）的统一可中断退避时长。
constexpr int kAcceptBackoffMs = 100;
// 同类日志限频窗口：窗口内同类事件只写一条，并在下一条附累计抑制次数。
constexpr auto kLogRateWindow = std::chrono::seconds(5);
// 早拒答（读正文之前就拒绝）后关闭连接前的排空预算上限。
//
// - 响应已写出而对端仍在写正文时，直接 close 会让内核发 RST，客户端可能丢掉
//   尚未读走的响应。先半关写（发 FIN），再在这两个预算内丢弃对端正文。
// - 字节与时间都必须有界：无界排空等于把一个连接线程交给对端（Slowloris）。
// - 字节上限与写入侧的 kStreamChunk 同量级；时间上限 2 s，正常客户端收到响应后
//   即刻停止上传，实际远低于该值。
constexpr uint64_t kLingerDrainMaxBytes = 64 * 1024;
constexpr auto kLingerDrainMaxAge = std::chrono::seconds(2);
// 正常关闭前的收尾预算（TLS close_notify 或明文 FIN）。
//
// - 必须有界：对端不读时 SSL_shutdown 会持续 WANT_WRITE，无界等待等于把连接线程
//   交给对端。
constexpr int kGracefulShutdownTimeoutMs = 1000;

// 早退或早拒答后关闭连接前的唯一收尾入口。
//
// - 响应已经写出，但对端可能仍在写请求（正文或半截请求头）；接收队列有未读数据时
//   直接 close 会让内核发 RST，把客户端尚未读走的响应一起丢掉。这里先半关写（明文
//   FIN / TLS close_notify），再在同一组有界预算内丢弃对端数据，之后由调用方 close。
// - 正文阶段（!bKeepAlive）能按 Content-Length 判断是否还有正文，因此只在未读完时
//   调用，避免对已读完的连接白等一个预算。
// - 头部阶段（431 头过大、头解析失败、Content-Length 非法）连请求头都没解析完，
//   无从得知是否还有正文，只能无条件调用。
// - 显式取舍：无条件排空意味着"发了半截头后继续慢慢灌数据"的客户端最坏可占用本连接
//   线程 kLingerDrainMaxAge（2 s）；换来的是已写出的 4xx 不被 RST 吞掉。预算固定为
//   常量且不因对端继续发送而延长。
void drainBeforeEarlyClose(Transport &refTransport,
                           std::chrono::steady_clock::time_point tpDeadline =
                               std::chrono::steady_clock::now() + kLingerDrainMaxAge,
                           uint64_t u64MaxBytes = kLingerDrainMaxBytes) {
    refTransport.drainBeforeClose(tpDeadline, u64MaxBytes);
}

// 状态码到 reason phrase；未列出的状态返回固定占位串。
std::string reasonPhrase(int nStatus) {
    switch (nStatus) {
        case 100: return "Continue";
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 411: return "Length Required";
        case 413: return "Payload Too Large";
        case 414: return "URI Too Long";
        case 416: return "Range Not Satisfiable";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        case 505: return "HTTP Version Not Supported";
        case 507: return "Insufficient Storage";
        default: return "Status";
    }
}

// 设置套接字的收发超时（秒）；小于 1 的值按 1 处理。
void setSocketTimeout(int hFd, int nSeconds) {
    if (nSeconds < 1) {
        nSeconds = 1;
    }
    struct timeval tpTimeout {};
    tpTimeout.tv_sec = nSeconds;
    tpTimeout.tv_usec = 0;
    ::setsockopt(hFd, SOL_SOCKET, SO_RCVTIMEO, &tpTimeout, sizeof(tpTimeout));
    ::setsockopt(hFd, SOL_SOCKET, SO_SNDTIMEO, &tpTimeout, sizeof(tpTimeout));
}

// 距绝对截止时间的剩余秒数（向上取整）；已到期返回 0。
int remainingSecondsTo(std::chrono::steady_clock::time_point tpDeadline) {
    const auto nRemainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  tpDeadline - std::chrono::steady_clock::now())
                                  .count();
    if (nRemainingMs <= 0) {
        return 0;
    }
    return static_cast<int>((nRemainingMs + 999) / 1000);
}

// accept 是否因资源耗尽而失败。
//
// - 这些 errno 表示暂时无法接受新连接但进程仍存活，退避后重试即可。
// - 不区分具体种类：内核资源与内存不足的处理一致。
bool isAcceptResourceExhaustion(int nErrno) {
    return nErrno == EMFILE || nErrno == ENFILE || nErrno == ENOBUFS || nErrno == ENOMEM ||
           nErrno == EAGAIN || nErrno == EWOULDBLOCK;
}

// 判断 Expect 头是否为 100-continue。
//
// - 按 RFC 9110 §10.1.1，Expect 的取值是大小写无关的 token，且允许带参数；不能
//   用 == "100-continue" 精确比较。客户端发 "100-Continue" 时若静默不发 100，
//   会一直拖到请求超时。
// - 只比较首个分号之前的段并去掉首尾 OWS。
// - 其它 Expect 取值返回 false，调用方按 RFC 允许的方式忽略并继续，不回 417：
//   现有客户端与 SDK 都不依赖 417，改成 417 属于契约变更。
bool is100ContinueExpect(std::string_view vExpect) {
    const size_t nSemicolon = vExpect.find(';');
    std::string_view vToken =
        nSemicolon == std::string_view::npos ? vExpect : vExpect.substr(0, nSemicolon);
    const size_t nFirst = vToken.find_first_not_of(" \t");
    if (nFirst == std::string_view::npos) {
        return false;
    }
    const size_t nLast = vToken.find_last_not_of(" \t");
    vToken = vToken.substr(nFirst, nLast - nFirst + 1);
    constexpr std::string_view kContinue = "100-continue";
    if (vToken.size() != kContinue.size()) {
        return false;
    }
    for (size_t nIndex = 0; nIndex < vToken.size(); ++nIndex) {
        char cChar = vToken[nIndex];
        if (cChar >= 'A' && cChar <= 'Z') {
            cChar = static_cast<char>(cChar - 'A' + 'a');
        }
        if (cChar != kContinue[nIndex]) {
            return false;
        }
    }
    return true;
}

// 同类日志限频：同一事件名在窗口内最多一条，并在下一条附累计抑制次数。
//
// - 状态是进程级的，读写都在静态锁内。
// - 退避类 accept 失败在攻击下会高频触发，不限频会洪泛日志甚至写满日志盘。
class RateLimitedLog {
public:
    static void warn(const std::string &strEvent, Json jsFields) {
        static std::mutex mtxState;
        static std::map<std::string, std::pair<std::chrono::steady_clock::time_point, int64_t>>
            mapState;
        const auto tpNow = std::chrono::steady_clock::now();
        int64_t nSuppressed = 0;
        {
            std::lock_guard<std::mutex> lkGuard(mtxState);
            auto &entry = mapState[strEvent];
            // entry.first 非默认值表示本事件此前至少写过一条；窗口内继续抑制。
            if (entry.first != std::chrono::steady_clock::time_point{} &&
                tpNow - entry.first < kLogRateWindow) {
                ++entry.second;
                return;
            }
            nSuppressed = entry.second;
            entry.first = tpNow;
            entry.second = 0;
        }
        if (nSuppressed > 0) {
            jsFields["suppressed"] = nSuppressed;
        }
        logWarn(strEvent, jsFields);
    }
};

// 判断请求来源是否在 CORS 允许列表内（§8）。
//
// - CORS_ALLOWED_ORIGIN 为逗号分隔列表，逐项去空白后精确匹配，不做通配。
bool corsOriginAllowed(const std::string &strOrigin, const std::string &strAllowed) {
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

// 为已通过校验的来源附加 CORS 响应头。
void setCorsHeaders(Response &resResponse, const std::string &strOrigin) {
    resResponse.setHeader("Access-Control-Allow-Origin", strOrigin);
    resResponse.setHeader("Access-Control-Allow-Credentials", "true");
    resResponse.setHeader("Vary", "Origin");
    resResponse.setHeader("Access-Control-Expose-Headers",
                          "X-Request-ID, Content-Length, Content-Range, ETag, "
                          "X-Content-SHA256, Accept-Ranges, Retry-After");
}

// 附加安全响应头（纵深防御）。
//
// - 正常路径与预检路径统一附加，避免只在部分响应上生效。
// - HSTS 只在配置了证书时下发：明文监听上声明 HSTS 会让浏览器锁死 https。
void setSecurityHeaders(Response &resResponse, const Config &config) {
    resResponse.setHeader("X-Content-Type-Options", "nosniff");
    resResponse.setHeader("X-Frame-Options", "DENY");
    resResponse.setHeader("Referrer-Policy", "no-referrer");
    if (!config.m_strTlsCert.empty()) {
        resResponse.setHeader("Strict-Transport-Security",
                              "max-age=63072000; includeSubDomains");
    }
}

// 把整个缓冲写入溢写文件描述符，处理 EINTR 与部分写。
//
// - ENOSPC/EDQUOT 映射为 507，其余 I/O 失败为普通系统错误（500），不吞错误。
void writeAllFd(int hFd, const char *pData, size_t nSize) {
    size_t nWritten = 0;
    while (nWritten < nSize) {
        const ssize_t nResult = ::write(hFd, pData + nWritten, nSize - nWritten);
        if (nResult < 0) {
            if (errno == EINTR) {
                continue;
            }
            throwFsError(errno, "写入溢写文件失败");
        }
        nWritten += static_cast<size_t>(nResult);
    }
}

// 把对端地址格式化成 "地址:端口"；无法解析时返回 "unknown"。
std::string peerAddress(const struct sockaddr_storage &pAddress) {
    char arrBuffer[INET6_ADDRSTRLEN] = {0};
    if (pAddress.ss_family == AF_INET) {
        const auto *pV4 = reinterpret_cast<const struct sockaddr_in *>(&pAddress);
        if (::inet_ntop(AF_INET, &pV4->sin_addr, arrBuffer, sizeof(arrBuffer)) != nullptr) {
            return std::string(arrBuffer) + ":" + std::to_string(ntohs(pV4->sin_port));
        }
    } else if (pAddress.ss_family == AF_INET6) {
        const auto *pV6 = reinterpret_cast<const struct sockaddr_in6 *>(&pAddress);
        if (::inet_ntop(AF_INET6, &pV6->sin6_addr, arrBuffer, sizeof(arrBuffer)) != nullptr) {
            return std::string(arrBuffer) + ":" + std::to_string(ntohs(pV6->sin6_port));
        }
    }
    return "unknown";
}

// 取对端 IP，不含端口。
//
// - 不能靠字符串切分从 peerAddress 去掉端口：IPv6 的 "::1:54321" 本身是合法
//   IPv6 字面量，端口与地址无法区分。
std::string peerIp(const struct sockaddr_storage &pAddress) {
    char arrBuffer[INET6_ADDRSTRLEN] = {0};
    if (pAddress.ss_family == AF_INET) {
        const auto *pV4 = reinterpret_cast<const struct sockaddr_in *>(&pAddress);
        if (::inet_ntop(AF_INET, &pV4->sin_addr, arrBuffer, sizeof(arrBuffer)) != nullptr) {
            return std::string(arrBuffer);
        }
    } else if (pAddress.ss_family == AF_INET6) {
        const auto *pV6 = reinterpret_cast<const struct sockaddr_in6 *>(&pAddress);
        if (::inet_ntop(AF_INET6, &pV6->sin6_addr, arrBuffer, sizeof(arrBuffer)) != nullptr) {
            return std::string(arrBuffer);
        }
    }
    return "unknown";
}

// 请求处理超过绝对截止；调用方映射为 408 并关闭连接（§9.1 有界资源）。
struct RequestTimeout : std::runtime_error {
    RequestTimeout() : std::runtime_error("请求处理超过总时长上限") {}
};

// 请求体读取：先消费接入层移交的待消费字节，再按需从连接读取。
//
// - 移交的字节可能含正文与流水线的下一条请求，必须按顺序先返回。
// - 全程只用固定大小缓冲，不随文件大小增长。
// - fnApplyTimeout 在每次阻塞读取前调用：接入层用它把套接字超时收紧到请求的绝对截止。
class BodyStream : public BodyReader {
public:
    using TimeoutHook = std::function<bool()>;

    BodyStream(Transport &pTransport, std::string strPrefix, uint64_t u64Total,
               TimeoutHook fnApplyTimeout = {})
        : m_pTransport(pTransport), m_strPrefix(std::move(strPrefix)), m_u64Total(u64Total),
          m_fnApplyTimeout(std::move(fnApplyTimeout)) {}
    size_t read(char *pBuffer, size_t nSize) override {
        const uint64_t u64Remaining = m_u64Total - m_u64Served;
        if (u64Remaining == 0) {
            return 0;
        }
        const size_t nWanted = static_cast<size_t>(std::min<uint64_t>(nSize, u64Remaining));
        // 接入层移交的字节先返回（头部读取时多读的部分）。
        if (m_nPrefixOffset < m_strPrefix.size()) {
            const size_t nAvailable = std::min(nWanted, m_strPrefix.size() - m_nPrefixOffset);
            std::memcpy(pBuffer, m_strPrefix.data() + m_nPrefixOffset, nAvailable);
            m_nPrefixOffset += nAvailable;
            m_u64Served += nAvailable;
            return nAvailable;
        }
        if (m_fnApplyTimeout && !m_fnApplyTimeout()) {
            throw RequestTimeout();
        }
        const size_t nBytes = m_pTransport.read(pBuffer, nWanted);
        if (nBytes == 0) {
            throw std::runtime_error("请求体提前结束");
        }
        m_u64Served += nBytes;
        return nBytes;
    }

    uint64_t remaining() const override { return m_u64Total - m_u64Served; }
    uint64_t consumed() const { return m_u64Served; }

    // 显式移交前缀中未消费的尾部，即下一条流水线请求的起始字节。
    //
    // - 不能靠析构丢掉：这些字节属于另一条请求，吞掉即造成该请求丢失。
    std::string takeLeftover() {
        if (m_nPrefixOffset >= m_strPrefix.size()) {
            return std::string();
        }
        return m_strPrefix.substr(m_nPrefixOffset);
    }

private:
    Transport &m_pTransport;
    std::string m_strPrefix;
    size_t m_nPrefixOffset = 0;
    uint64_t m_u64Total;
    uint64_t m_u64Served = 0;
    TimeoutHook m_fnApplyTimeout;
};

// 并发许可 RAII：析构时调用 releasePermit。
//
// - 声明在请求循环体作用域内，许可覆盖到响应正文发送完毕或连接异常退出。
// - 下载许可必须覆盖整个文件传输过程，因此不能提前释放。
class PermitGuard {
public:
    PermitGuard(RequestPipeline &pPipeline, RequestContext &ctxRequest)
        : m_pPipeline(pPipeline), m_pRequest(ctxRequest) {}
    ~PermitGuard() { m_pPipeline.releasePermit(m_pRequest); }
    PermitGuard(const PermitGuard &) = delete;
    PermitGuard &operator=(const PermitGuard &) = delete;

private:
    RequestPipeline &m_pPipeline;
    RequestContext &m_pRequest;
};

}  // namespace

Server::Server(const Config &pConfig, Router router, RequestPipeline &pPipeline, BlobStore *pStore)
    : m_config(pConfig), m_router(std::move(router)), m_pPipeline(pPipeline), m_pStore(pStore) {
    if (!m_config.m_strTlsCert.empty()) {
        m_upTls = std::make_unique<TlsContext>(m_config.m_strTlsCert, m_config.m_strTlsKey);
    }
}

Server::~Server() {
    stop();
    // run() 正常路径已在连接线程 join 后调用过；此处兜底 start 失败/未 run 的情况。
    closeListenAndWake();
}

void Server::start() {
    // HTTP 溢写孤儿清理：持有实例锁（由 main 保证）、监听接入之前执行，此时没有
    // 进程内写入者。只清自己管理目录内符合严格命名的普通文件（§2.4）。
    if (m_pStore != nullptr) {
        m_pStore->cleanupHttpOrphans();
    }
    // 关停唤醒管道：stop() 写、accept 轮询读。
    // 非阻塞加 CLOEXEC；写端满时忽略 EAGAIN，连接线程会周期性检查停止状态，
    // 不会永久滞留。
    if (::pipe2(m_arrWakeFd, O_NONBLOCK | O_CLOEXEC) != 0) {
        throw std::system_error(errno, std::generic_category(), "创建关停唤醒管道失败");
    }

    const in_port_t nPort = htons(static_cast<uint16_t>(m_config.m_nPort));
    struct sockaddr_in addressV4 {};
    addressV4.sin_family = AF_INET;
    addressV4.sin_port = nPort;
    const bool bIpv4 = ::inet_pton(AF_INET, m_config.m_strListenAddress.c_str(),
                                   &addressV4.sin_addr) == 1;
    struct sockaddr_in6 addressV6 {};
    addressV6.sin6_family = AF_INET6;
    addressV6.sin6_port = nPort;
    if (!bIpv4 && ::inet_pton(AF_INET6, m_config.m_strListenAddress.c_str(),
                              &addressV6.sin6_addr) != 1) {
        throw std::runtime_error("监听地址不是合法 IPv4/IPv6 地址: " +
                                 m_config.m_strListenAddress);
    }

    const int hListen = ::socket(bIpv4 ? AF_INET : AF_INET6,
                                 SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (hListen < 0) {
        throw std::system_error(errno, std::generic_category(), "创建监听套接字失败");
    }
    int nReuse = 1;
    ::setsockopt(hListen, SOL_SOCKET, SO_REUSEADDR, &nReuse, sizeof(nReuse));

    if (bIpv4) {
        if (::bind(hListen, reinterpret_cast<struct sockaddr *>(&addressV4), sizeof(addressV4)) !=
            0) {
            const int nErrno = errno;
            ::close(hListen);
            throw std::system_error(nErrno, std::generic_category(), "绑定 IPv4 监听地址失败");
        }
    } else {
        int nV6Only = 1;
        ::setsockopt(hListen, IPPROTO_IPV6, IPV6_V6ONLY, &nV6Only, sizeof(nV6Only));
        if (::bind(hListen, reinterpret_cast<struct sockaddr *>(&addressV6), sizeof(addressV6)) !=
            0) {
            const int nErrno = errno;
            ::close(hListen);
            throw std::system_error(nErrno, std::generic_category(), "绑定 IPv6 监听地址失败");
        }
    }
    if (::listen(hListen, 128) != 0) {
        const int nErrno = errno;
        ::close(hListen);
        throw std::system_error(nErrno, std::generic_category(), "监听失败");
    }
    m_hListenFd.store(hListen);
    // 监听 fd 在启动后固定：start() 之后由 run() 在所有连接线程退出后关闭，
    // stop() 绝不 close（避免关停线程关掉仍被 accept 使用的 fd 造成 ABA）。
    logInfo("http.listen",
            {{"address", m_config.m_strListenAddress},
             {"port", m_config.m_nPort},
             {"tls", !m_config.m_strTlsCert.empty()},
             {"connection_limit", m_config.m_nConnectionLimit},
             {"max_connections_per_ip", m_config.m_nMaxConnectionsPerIp},
             {"header_timeout_seconds", m_config.m_nHeaderTimeoutSeconds}});
}

// 启动连接线程并阻塞到全部退出，之后才关闭监听与唤醒 fd。
void Server::run() {
    for (int nIndex = 0; nIndex < m_config.m_nConnectionLimit; ++nIndex) {
        m_vThreads.emplace_back([this] { connectionLoop(); });
    }
    for (auto &pThread : m_vThreads) {
        pThread.join();
    }
    m_vThreads.clear();
    // 全部连接线程 join 后才由所有者关闭监听/唤醒 fd。
    closeListenAndWake();
}

// 关闭监听 fd 与唤醒管道；重复调用安全。
void Server::closeListenAndWake() {
    const int hListen = m_hListenFd.exchange(-1);
    if (hListen >= 0) {
        ::close(hListen);
    }
    if (m_arrWakeFd[0] >= 0) {
        ::close(m_arrWakeFd[0]);
        m_arrWakeFd[0] = -1;
    }
    if (m_arrWakeFd[1] >= 0) {
        ::close(m_arrWakeFd[1]);
        m_arrWakeFd[1] = -1;
    }
}

// 给每个连接线程各写 1 字节，让阻塞在 poll 上的 accept 循环返回。
void Server::wakeAcceptLoops() {
    if (m_arrWakeFd[1] < 0) {
        return;
    }
    // 每个连接线程写 1 字节：poll 返回后各线程读 1 字节并检查停止状态。
    const char cByte = 1;
    for (int nIndex = 0; nIndex < m_config.m_nConnectionLimit; ++nIndex) {
        const ssize_t nResult = ::write(m_arrWakeFd[1], &cByte, 1);
        if (nResult < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            break;
        }
    }
}

// 发布停止：先唤醒接受循环，宽限期内等已开始的请求完成，到期后强制 shutdown。
//
// - 幂等：重复调用只发布一次并唤醒一次。
// - 幂等判断在 m_bStopping 上做，宽限计时用单调时钟。
void Server::stop() {
    // 幂等：重复 stop 只发布一次并唤醒一次。
    if (m_bStopping.exchange(true)) {
        return;
    }
    wakeAcceptLoops();
    // 空闲连接立即 shutdown（不 close，close 仍归 Transport 所有）。
    shutdownIdleConnections();
    // 已开始的请求允许在宽限内完成；宽限用单调时钟。
    const auto tpDeadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(m_config.m_nShutdownGraceSeconds);
    for (;;) {
        if (m_i64ActiveConnections.load() <= 0) {
            break;
        }
        if (std::chrono::steady_clock::now() >= tpDeadline) {
            break;
        }
        shutdownIdleConnections();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // 宽限到期：shutdown 全部活动 socket，阻塞 I/O 因而唤醒。
    forceShutdownConnections();
}

bool Server::isTrustedProxyPeer(const std::string &strPeerIp) const {
    return std::any_of(m_config.m_vTrustedProxies.begin(), m_config.m_vTrustedProxies.end(),
                       [&strPeerIp](const std::string &strCidr) {
                           return ipInCidr(strPeerIp, strCidr);
                       });
}

// 为单个来源桶登记一个连接名额，超限返回 false。
//
// - 桶键由调用方决定，这里不判断对端是否可信代理。
// - 非代理对端在 accept 阶段直接用对端 IP 占桶：超限的连接立即关闭，不计入活动连接。
// - 可信代理对端的 TCP 来源是代理本身，accept 阶段看不到真实客户端，改由
//   serveConnection 在解析出首个请求的客户端 IP 后按该 IP 占桶。
bool Server::acquireIpSlot(const std::string &strBucketKey) {
    if (m_config.m_nMaxConnectionsPerIp <= 0) {
        return true;
    }
    std::lock_guard<std::mutex> lkGuard(m_mtxIpConnections);
    const auto iterCount = m_mapIpConnections.find(strBucketKey);
    if (iterCount == m_mapIpConnections.end()) {
        m_mapIpConnections.emplace(strBucketKey, 1);
        return true;
    }
    // 达到上限时不修改映射：被拒的连接绝不建条目，否则拒绝风暴会让条目无限增长。
    if (iterCount->second >= m_config.m_nMaxConnectionsPerIp) {
        return false;
    }
    ++iterCount->second;
    return true;
}

// 释放单个来源桶的连接名额，计数归零时删除条目。
void Server::releaseIpSlot(const std::string &strBucketKey) {
    if (m_config.m_nMaxConnectionsPerIp <= 0) {
        return;
    }
    std::lock_guard<std::mutex> lkGuard(m_mtxIpConnections);
    const auto iterCount = m_mapIpConnections.find(strBucketKey);
    if (iterCount == m_mapIpConnections.end()) {
        return;
    }
    if (--iterCount->second <= 0) {
        m_mapIpConnections.erase(iterCount);
    }
}

// 把 fd 登记为活动连接；已发布停止或重复登记时返回 false。
bool Server::registerConnection(int hFd, Transport *pTransport) {
    std::lock_guard<std::mutex> lkGuard(m_mtxConns);
    // 注册与停止检查同锁：停止已发布时拒绝新连接，不再进入服务流程。
    if (m_bStopping.load()) {
        return false;
    }
    if (m_mapConns.contains(hFd)) {
        return false;
    }
    m_mapConns.emplace(hFd, ActiveConnection{pTransport, false});
    return true;
}

// 标记连接是否正在处理请求，关停时据此只 shutdown 空闲连接。
void Server::setConnectionBusy(int hFd, bool bBusy) {
    std::lock_guard<std::mutex> lkGuard(m_mtxConns);
    const auto iterConn = m_mapConns.find(hFd);
    if (iterConn != m_mapConns.end()) {
        iterConn->second.m_bBusy = bBusy;
    }
}

void Server::unregisterConnectionAndClose(int hFd, Transport *pTransport) {
    {
        // 先从注册表移除：此后关停线程（只遍历注册表）不会再 shutdown 这个 fd 号，
        // 因此下面的收尾通知可以安全地放到锁外执行。
        std::lock_guard<std::mutex> lkGuard(m_mtxConns);
        m_mapConns.erase(hFd);
    }
    // 正常收尾：TLS 发 close_notify、明文半关写（FIN）。
    //
    // - 必须在仍持有 fd 且尚未 close 时完成。先 releaseFd 再 close 会留下 m_hFd 为
    //   -1，Transport 析构里的 SSL_shutdown 不再执行，close_notify 从未发出，对端
    //   只能按截断处理。
    // - 放锁外执行：TLS close_notify 在对端不读时最长等 kGracefulShutdownTimeoutMs，
    //   在锁内做会让 stop() 与 shutdownIdleConnections() 的等待随连接数线性累加。
    // - 不引入 ABA：条目已移除（不会被 shutdown 到），fd 仍未 close（编号不会被复用）。
    if (pTransport != nullptr) {
        try {
            pTransport->gracefulShutdown(kGracefulShutdownTimeoutMs);
        } catch (const std::exception &pError) {
            // 收尾失败不影响关闭：fd 随即 close，对端至多看到截断。
            // 限频：对端不读时每条连接都会走到这里（close_notify 的 WANT_WRITE 到期），
            // 一条一 warn 会让日志被单个客户端刷满；error 字段保留以便定位。
            RateLimitedLog::warn("http.graceful_shutdown_failed", {{"error", pError.what()}});
        }
    }
    // 回到同一把锁内 close：保留"移除与 close 同锁"的防 ABA 约束。关停线程只
    // shutdown、从不 close，因此这里的 close 不会与它们的 shutdown 落到同一个 fd 号。
    // Transport 交还 fd 所有权（内部置 -1），随后析构不再 close，避免二次 close。
    std::lock_guard<std::mutex> lkGuardClose(m_mtxConns);
    const int hReleased = pTransport != nullptr ? pTransport->releaseFd() : hFd;
    if (hReleased >= 0) {
        ::close(hReleased);
    }
}

// 对空闲连接执行 shutdown，让阻塞在 poll/read 的线程立即返回；不 close。
void Server::shutdownIdleConnections() {
    std::lock_guard<std::mutex> lkGuard(m_mtxConns);
    for (const auto &[hFd, conn] : m_mapConns) {
        if (!conn.m_bBusy) {
            ::shutdown(hFd, SHUT_RDWR);
        }
    }
}

// 对所有活动连接执行 shutdown，唤醒阻塞中的读写；不 close。
void Server::forceShutdownConnections() {
    std::lock_guard<std::mutex> lkGuard(m_mtxConns);
    for (const auto &[hFd, conn] : m_mapConns) {
        (void)conn;
        // 只 shutdown，不接管 close：fd 仍由 Transport 析构关闭，避免 ABA。
        ::shutdown(hFd, SHUT_RDWR);
    }
}

void Server::serveConnectionForTest(int hFd, const std::string &strPeer,
                                    const std::string &strPeerIp) {
    serveConnection(hFd, strPeer, strPeerIp);
}

std::unique_ptr<Transport> Server::makeConnectionTransport(int hFd) {
    // 配置了证书才走 TLS；握手在 TlsTransport 构造函数内完成，超时受
    // HANDSHAKE_TIMEOUT_SECONDS 限制。
    if (m_upTls != nullptr && m_upTls->enabled()) {
        return makeTlsTransport(hFd, m_upTls->get(), m_config.m_nHandshakeTimeoutSeconds);
    }
    return makePlainTransport(hFd);
}

void Server::connectionLoop() {
    for (;;) {
        if (m_bStopping.load()) {
            return;
        }
        const int hListen = m_hListenFd.load();
        if (hListen < 0) {
            return;
        }
        struct pollfd arrPoll[2] = {};
        arrPoll[0].fd = hListen;
        arrPoll[0].events = POLLIN;
        arrPoll[1].fd = m_arrWakeFd[0];
        arrPoll[1].events = POLLIN;
        const int nReady = ::poll(arrPoll, 2, -1);
        if (nReady < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (m_bStopping.load() || errno == EBADF || errno == EINVAL) {
                return;
            }
            RateLimitedLog::warn("http.poll_failed", {{"error", std::strerror(errno)}});
            continue;
        }
        if (m_bStopping.load()) {
            return;
        }
        // 关停唤醒：读掉 1 字节后回到循环顶部检查停止状态。
        if (arrPoll[1].revents != 0) {
            char arrDrain[8];
            const ssize_t nDrained = ::read(m_arrWakeFd[0], arrDrain, sizeof(arrDrain));
            (void)nDrained;
            continue;
        }
        if ((arrPoll[0].revents & (POLLIN | POLLERR | POLLHUP)) == 0) {
            continue;
        }

        struct sockaddr_storage address {};
        socklen_t nLength = sizeof(address);
        const int hFd = ::accept(hListen, reinterpret_cast<struct sockaddr *>(&address), &nLength);
        if (hFd < 0) {
            if (errno == EINTR) {
                continue;
            }
            // 非阻塞 accept 无待处理连接：返回 poll，不视为错误。
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            if (m_bStopping.load() || errno == EBADF || errno == EINVAL) {
                return;
            }
            if (isAcceptResourceExhaustion(errno)) {
                // 可中断退避：最多等唤醒 fd 100ms，停止可立即打断。否则 64 个线程
                // 会无退避空转，日志洪泛还会把数据盘写到 MIN_FREE_RATIO 以下。
                struct pollfd resWake {};
                resWake.fd = m_arrWakeFd[0];
                resWake.events = POLLIN;
                ::poll(&resWake, 1, kAcceptBackoffMs);
                RateLimitedLog::warn("http.accept_failed", {{"error", std::strerror(errno)}});
                continue;
            }
            RateLimitedLog::warn("http.accept_failed", {{"error", std::strerror(errno)}});
            continue;
        }
        const std::string strPeer = peerAddress(address);
        const std::string strPeerIp = peerIp(address);
        // 可信反向代理对端的 TCP 来源是代理本身，accept 阶段拿不到真实客户端。
        //
        // - 这类连接的单 IP 桶推迟到 serveConnection 解析出首个请求的客户端 IP 后
        //   建立；在此之前只受全局 CONNECTION_LIMIT 约束。
        // - 非代理对端在 accept 阶段占桶，超限立即关闭且不计入活动连接。
        // - 占桶与放桶必须同一口径（都用这里的 bProxyPeer），否则桶计数会单向泄漏。
        const bool bProxyPeer = isTrustedProxyPeer(strPeerIp);
        if (!bProxyPeer && !acquireIpSlot(strPeerIp)) {
            logWarn("http.ip_connection_limit",
                    {{"peer", strPeer}, {"limit", m_config.m_nMaxConnectionsPerIp}});
            Metrics::instance().increment("sp_connections_rejected_ip_total");
            ::close(hFd);
            continue;
        }
        const int64_t i64Active = m_i64ActiveConnections.fetch_add(1) + 1;
        Metrics::instance().setGauge("sp_active_connections", i64Active);
        try {
            serveConnection(hFd, strPeer, strPeerIp);
        } catch (const std::exception &pError) {
            // fd 归 Transport 所有（析构时关闭），此处不得再 close：二次 close 会
            // 关掉复用同一 fd 号的他人资源。
            logWarn("http.connection_error", {{"peer", strPeer}, {"error", pError.what()}});
        }
        const int64_t i64Remaining = m_i64ActiveConnections.fetch_sub(1) - 1;
        Metrics::instance().setGauge("sp_active_connections", i64Remaining);
        if (!bProxyPeer) {
            releaseIpSlot(strPeerIp);
        }
    }
}

// 服务一条连接：读请求头、派发路由、写响应，必要时排空后关闭。
//
// - 异常不逃出本函数；连接级错误只记日志，fd 由 Transport 或 ConnGuard 关闭。
// - 停止已发布时不再接受本连接上的下一条请求。
void Server::serveConnection(int hFd, const std::string &strPeer, const std::string &strPeerIp) {
    int nOne = 1;
    ::setsockopt(hFd, IPPROTO_TCP, TCP_NODELAY, &nOne, sizeof(nOne));
    setSocketTimeout(hFd, m_config.m_nIdleTimeoutSeconds);
    std::unique_ptr<Transport> upTransport;
    try {
        upTransport = makeConnectionTransport(hFd);
    } catch (const std::exception &pError) {
        // upTransport 仍为空，fd 归本函数所有，必须手动 close；否则连接泄漏。
        logWarn("http.tls_handshake_failed", {{"peer", strPeer}, {"error", pError.what()}});
        ::close(hFd);
        return;
    }

    // 可信代理对端的延迟单 IP 桶名额。
    //
    // - accept 阶段还没有真实客户端（TCP 对端是代理），因此改为解析出首个请求的
    //   客户端 IP 后占桶（见下方的 429 分支）。
    // - 归还用 RAII：占桶之后本函数有多个 return（早拒答、停止、异常），漏掉任何
    //   一条都会让该客户端的桶计数只增不减，最终把自己永久限流。
    // - guard 声明在 ConnGuard 之前，析构顺序相反，因此放桶发生在 fd 关闭之后，与
    //   非代理路径（connectionLoop 在 serveConnection 返回后放桶）口径一致：关闭
    //   过程中（含 TLS 收尾等待）不提前放出名额，避免多放行一条同源连接。
    struct IpSlotGuard {
        Server *m_pServer = nullptr;
        std::string m_strKey;
        bool m_bHeld = false;
        ~IpSlotGuard() {
            if (m_bHeld) {
                m_pServer->releaseIpSlot(m_strKey);
            }
        }
    };
    IpSlotGuard guardIpSlot;
    guardIpSlot.m_pServer = this;
    const bool bProxyPeer = isTrustedProxyPeer(strPeerIp);

    // 注册活动连接；已发布停止或重复注册则拒绝，Transport 析构仍会关闭 fd。
    if (!registerConnection(hFd, upTransport.get())) {
        return;
    }
    // 连接结束时移除注册条目并在同锁内 close fd（防 ABA）。
    // guard 在 upTransport 之后声明，析构先于它执行：releaseFd 置 -1 后 Transport
    // 析构不再 close。
    struct ConnGuard {
        Server *m_pServer;
        int m_hFd;
        Transport *m_pTransport;
        ~ConnGuard() { m_pServer->unregisterConnectionAndClose(m_hFd, m_pTransport); }
    } guardConn{this, hFd, upTransport.get()};
    (void)guardConn;

    // 兜底：循环内任何逃逸的 std::exception 都在此终止，绝不逃出 serveConnection。
    try {
        // 连接级待消费缓冲：跨请求保留。头部解析只消费头部长度；正文消费后把
        // 超出正文的尾部（下一条流水线请求）留在缓冲里，不丢失。
        std::string strBuf;
        for (;;) {
            // keep-alive/pipeline 的下一轮：停止已发布时不再取下一条请求。
            setConnectionBusy(hFd, false);
            if (m_bStopping.load()) {
                return;
            }

            const auto tpRequestDeadline =
                std::chrono::steady_clock::now() +
                std::chrono::seconds(m_config.m_nReceiveTimeoutSeconds);
            auto tpHeaderDeadline = tpRequestDeadline;
            bool bHaveFirstByte = !strBuf.empty();
            if (bHaveFirstByte) {
                const auto tpHeadLimit = std::chrono::steady_clock::now() +
                                         std::chrono::seconds(m_config.m_nHeaderTimeoutSeconds);
                tpHeaderDeadline = tpHeadLimit < tpRequestDeadline ? tpHeadLimit : tpRequestDeadline;
            }
            int nTimeoutSeconds = std::min(m_config.m_nIdleTimeoutSeconds,
                                           m_config.m_nHeaderTimeoutSeconds);
            if (const int nLeft = remainingSecondsTo(tpRequestDeadline);
                nLeft > 0 && nLeft < nTimeoutSeconds) {
                nTimeoutSeconds = nLeft;
            }
            setSocketTimeout(hFd, nTimeoutSeconds);

            // 读取请求头：只在尚无完整头时读取；kMaxHeadBytes 只计本请求的头。
            bool bComplete = false;
            while (!bComplete) {
                // 先判上限、再判完成，并且每次 append 之后立即重判（循环顶部即是）。
                //
                // - 顺序反过来会漏判：单次读取可达 16 KiB，若只在完成判定之后比上限，
                //   32 KiB 的上限最坏要放到约 48 KiB 才拒绝。
                // - 上限按本请求的头部字节数计，终结符在预算之内才算完成。缓冲里已有
                //   终结符时（流水线顺带读进来的下一条请求），后面的正文不计入本请求
                //   的头部预算。
                const size_t nHeadEnd = strBuf.find("\r\n\r\n");
                const size_t nHeadBytes =
                    nHeadEnd == std::string::npos ? strBuf.size() : nHeadEnd + 4;
                if (nHeadBytes > kMaxHeadBytes) {
                    const std::string strBody =
                        R"({"error":{"code":"request_too_large","message":"请求头过大"}})";
                    const std::string strResponse =
                        "HTTP/1.1 431 Request Header Fields Too Large\r\n"
                        "Content-Type: application/json; charset=utf-8\r\n"
                        "Content-Length: " +
                        std::to_string(strBody.size()) +
                        "\r\nConnection: close\r\n\r\n" + strBody;
                    const auto tpDirect = std::chrono::steady_clock::now() +
                                          std::chrono::seconds(std::min(
                                              m_config.m_nResponseTimeoutSeconds,
                                              m_config.m_nHeaderTimeoutSeconds));
                    try {
                        upTransport->writeAll(strResponse.data(), strResponse.size(), tpDirect);
                    } catch (const std::exception &) {
                    }
                    // 头部阶段早退：请求头没读完，接收队列里必然还有对端未送完的字节，
                    // 直接 close 会把刚写出的 431 变成 RST 丢掉。这里无条件排空，
                    // 取舍见 drainBeforeEarlyClose 的说明。
                    drainBeforeEarlyClose(*upTransport);
                    return;
                }
                if (nHeadEnd != std::string::npos) {
                    bComplete = true;
                    break;
                }
                const int nLeft = remainingSecondsTo(tpHeaderDeadline);
                if (nLeft <= 0) {
                    logWarn("http.request_timeout", {{"peer", strPeer}, {"phase", "head"}});
                    return;
                }
                if (nLeft < nTimeoutSeconds) {
                    nTimeoutSeconds = nLeft;
                    setSocketTimeout(hFd, nTimeoutSeconds);
                }
                std::array<char, 16 * 1024> arrChunk{};
                size_t nBytes = 0;
                // 单次读取封顶到"剩余预算 + 1"字节。
                //
                // - 保证一次 append 最多把缓冲推过上限 1 字节（而不是 16 KiB），上限
                //   判定不会被大块读取绕过。
                // - 头部未完时缓冲里只有本请求的头部字节，因此按 strBuf.size() 计算
                //   剩余预算成立。
                const size_t nRoom = kMaxHeadBytes + 1 - strBuf.size();
                const size_t nWant = std::min(arrChunk.size(), nRoom);
                try {
                    nBytes = upTransport->read(arrChunk.data(), nWant);
                } catch (const std::exception &) {
                    return;
                }
                if (nBytes == 0) {
                    return;
                }
                if (!bHaveFirstByte) {
                    bHaveFirstByte = true;
                    const auto tpHeadLimit =
                        std::chrono::steady_clock::now() +
                        std::chrono::seconds(m_config.m_nHeaderTimeoutSeconds);
                    tpHeaderDeadline =
                        tpHeadLimit < tpRequestDeadline ? tpHeadLimit : tpRequestDeadline;
                }
                strBuf.append(arrChunk.data(), nBytes);
            }

            RequestContext ctxRequest;
            PermitGuard guardPermit(m_pPipeline, ctxRequest);
            const ParseOutcome resOutcome = parseRequestHead(strBuf, ctxRequest.m_request);
            // 每个请求（含 keep-alive 后续）的开始视为"忙"：宽限期内允许其完成。
            setConnectionBusy(hFd, true);
            if (!resOutcome.m_bComplete) {
                const std::string strBody =
                    R"({"error":{"code":"invalid_request","message":"请求格式错误"}})";
                const std::string strResponse =
                    "HTTP/1.1 " + std::to_string(resOutcome.m_nStatus) + " " +
                    reasonPhrase(resOutcome.m_nStatus) +
                    "\r\nContent-Type: application/json; charset=utf-8\r\n"
                    "Content-Length: " +
                    std::to_string(strBody.size()) +
                    "\r\nConnection: close\r\n\r\n" + strBody;
                const auto tpDirect = std::chrono::steady_clock::now() +
                                      std::chrono::seconds(std::min(
                                          m_config.m_nResponseTimeoutSeconds,
                                          m_config.m_nHeaderTimeoutSeconds));
                try {
                    upTransport->writeAll(strResponse.data(), strResponse.size(), tpDirect);
                } catch (const std::exception &) {
                }
                // 头解析失败的早退（请求行或头语法错误、Content-Length 非法、414 等）。
                // 理由同 431：已写出的 4xx 不能被 RST 吞掉，这里无条件排空，
                // 上界由常量兜住。
                drainBeforeEarlyClose(*upTransport);
                return;
            }

            // 头部解析只消费头部长度：其余字节是正文与/或下一条请求。
            const size_t nHeadSize = resOutcome.m_nConsumed;
            strBuf.erase(0, nHeadSize);

            // 客户端来源在预检分支之前解析：可信代理对端的单 IP 桶键就取自它。
            // 预检请求同样要计入该桶，否则代理后可以用无正文的 OPTIONS 绕开并发上限。
            ctxRequest.m_strClientAddress = strPeer;
            ctxRequest.m_strPeerIp = strPeerIp;
            const std::optional<std::string> optForwardedFor =
                ctxRequest.m_request.joinedHeader("x-forwarded-for");
            ctxRequest.m_strClientIp = resolveClientIp(
                strPeerIp, optForwardedFor.has_value() ? *optForwardedFor : std::string(),
                m_config.m_vTrustedProxies);
            if (bProxyPeer && !guardIpSlot.m_bHeld) {
                // 可信代理对端在 accept 阶段不占桶（那时只看到代理），此刻按解析后的
                // 客户端 IP 建立并占用该连接的桶。
                //
                // - 没有 XFF 时 resolveClientIp 已回退为对端 IP；仍为空（对端不是合法
                //   IP 字面量）时用对端地址兜底。
                // - 每条连接只占一次：keep-alive 的后续请求复用同一键，不换桶，否则
                //   同一连接会在两轮之间反复占/放，并发上限退化成按请求计数。
                const std::string strBucketKey =
                    ctxRequest.m_strClientIp.empty() ? strPeerIp : ctxRequest.m_strClientIp;
                if (!acquireIpSlot(strBucketKey)) {
                    // 超限在这里只能回 429 再关：连接已经建立、请求头已读，无法像
                    // 非代理路径那样 accept 即关闭。429 concurrency_limit 与请求级并发
                    // 许可同一语义，这是来源并发上限，不是请求内容错误。
                    RateLimitedLog::warn("http.client_ip_connection_limit",
                                         {{"client_ip", strBucketKey},
                                          {"limit", m_config.m_nMaxConnectionsPerIp}});
                    Metrics::instance().increment("sp_connections_rejected_ip_total");
                    const std::string strBody =
                        R"({"error":{"code":"concurrency_limit","message":"来源并发连接数超过上限"}})";
                    const std::string strResponse =
                        "HTTP/1.1 429 Too Many Requests\r\n"
                        "Content-Type: application/json; charset=utf-8\r\n"
                        "Retry-After: 1\r\n"
                        "Content-Length: " +
                        std::to_string(strBody.size()) + "\r\nConnection: close\r\n\r\n" + strBody;
                    const auto tpDirect = std::chrono::steady_clock::now() +
                                          std::chrono::seconds(std::min(
                                              m_config.m_nResponseTimeoutSeconds,
                                              m_config.m_nHeaderTimeoutSeconds));
                    try {
                        upTransport->writeAll(strResponse.data(), strResponse.size(), tpDirect);
                    } catch (const std::exception &) {
                    }
                    drainBeforeEarlyClose(*upTransport);
                    return;
                }
                guardIpSlot.m_strKey = strBucketKey;
                guardIpSlot.m_bHeld = true;
            }

            const std::string *pOrigin = ctxRequest.m_request.findHeader("origin");
            if (ctxRequest.m_request.m_strMethod == "OPTIONS" && pOrigin != nullptr &&
                ctxRequest.m_request.findHeader("access-control-request-method") != nullptr) {
                Response resPreflight;
                resPreflight.m_nStatus = 204;
                if (corsOriginAllowed(*pOrigin, m_config.m_strCorsAllowedOrigin)) {
                    setCorsHeaders(resPreflight, *pOrigin);
                    resPreflight.setHeader("Access-Control-Allow-Methods",
                                           "GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS");
                    resPreflight.setHeader("Access-Control-Allow-Headers",
                                           "Authorization, Content-Type, Idempotency-Key, "
                                           "X-Content-SHA256, X-Request-ID, X-CSRF-Token, "
                                           "Range, If-Range, X-Project-ID, X-User-ID");
                    resPreflight.setHeader("Access-Control-Allow-Credentials", "true");
                    resPreflight.setHeader("Access-Control-Max-Age", "600");
                } else {
                    resPreflight.setHeader("Vary", "Origin");
                }
                resPreflight.setHeader("Connection", "close");
                setSecurityHeaders(resPreflight, m_config);
                std::string strPreflight = "HTTP/1.1 204 No Content\r\n";
                for (const auto &[strName, strValue] : resPreflight.m_vHeaders) {
                    strPreflight += strName + ": " + strValue + "\r\n";
                }
                strPreflight += "\r\n";
                const auto tpDirect = std::chrono::steady_clock::now() +
                                      std::chrono::seconds(std::min(
                                          m_config.m_nResponseTimeoutSeconds,
                                          m_config.m_nHeaderTimeoutSeconds));
                try {
                    upTransport->writeAll(strPreflight.data(), strPreflight.size(), tpDirect);
                } catch (const std::exception &) {
                }
                return;
            }

            const std::string *pRequestedId = ctxRequest.m_request.findHeader("x-request-id");
            ctxRequest.m_strRequestId = (pRequestedId != nullptr && isValidRequestId(*pRequestedId))
                                            ? *pRequestedId
                                            : randomId();
            bool bMethodMismatch = false;
            ctxRequest.m_pRoute = m_router.match(ctxRequest.m_request.m_strMethod,
                                                 ctxRequest.m_request.m_strPath,
                                                 ctxRequest.m_mapPathParams, bMethodMismatch);
            ctxRequest.m_strRouteName =
                ctxRequest.m_pRoute != nullptr ? ctxRequest.m_pRoute->m_strName : "unmatched";

            // 溢写容量预约：只在真正溢写时取得（RAII 覆盖成功/拒绝/取消/断连），
            // 计费的是 HTTP 临时文件这一份实体占用；不与上传块预约重复计费。
            std::optional<BlobStore::WriteReserve> optSpillReserve;

            const auto tpStarted = std::chrono::steady_clock::now();
            bool bKeepAlive = ctxRequest.m_request.m_bKeepAlive;
            try {
                if (ctxRequest.m_pRoute == nullptr) {
                    if (bMethodMismatch) {
                        ctxRequest.m_resResponse = Response::json(
                            405, {{"error", {{"code", "invalid_request"},
                                             {"message", "方法不被支持"},
                                             {"request_id", ctxRequest.m_strRequestId}}}});
                        const auto vMethods =
                            m_router.allowedMethods(ctxRequest.m_request.m_strPath);
                        std::string strAllow;
                        for (const auto &strMethod : vMethods) {
                            strAllow += (strAllow.empty() ? "" : ", ") + strMethod;
                        }
                        ctxRequest.m_resResponse.setHeader("Allow", strAllow);
                    } else {
                        ctxRequest.m_resResponse = Response::json(
                            404, {{"error", {{"code", "not_found"},
                                             {"message", "对象不存在"},
                                             {"request_id", ctxRequest.m_strRequestId}}}});
                    }
                } else {
                    if (ctxRequest.m_pRoute->m_eBodyMode == BodyMode::kNone &&
                        ctxRequest.m_request.m_bHasBody) {
                        throw err::invalidRequest("该接口不接受请求体");
                    }
                    const bool bBufferedRouteLimit =
                        ctxRequest.m_pRoute->m_eBodyMode == BodyMode::kBuffered &&
                        ctxRequest.m_pRoute->m_u64MaxBody > 0;
                    const uint64_t u64Limit =
                        ctxRequest.m_pRoute->m_eBodyMode == BodyMode::kStreamed
                            ? ctxRequest.m_pRoute->m_u64MaxBody
                            : (ctxRequest.m_pRoute->m_eBodyMode == BodyMode::kBuffered
                                   ? (bBufferedRouteLimit
                                          ? ctxRequest.m_pRoute->m_u64MaxBody
                                          : m_config.m_nMaxJsonBytes)
                                   : 0);
                    if (ctxRequest.m_request.m_u64ContentLength > u64Limit) {
                        if (bBufferedRouteLimit) {
                            throw err::invalidRequest("请求体超过该路由上限");
                        }
                        throw err::requestTooLarge("请求体超过上限");
                    }
                    if (ctxRequest.m_pRoute->m_eBodyMode != BodyMode::kNone &&
                        !ctxRequest.m_request.m_bHasBody) {
                        throw err::invalidRequest("请求体不能为空");
                    }

                    const bool bReadBodyBeforeAuth =
                        ctxRequest.m_pRoute->m_bReadBodyBeforeAuth &&
                        ctxRequest.m_pRoute->m_eBodyMode == BodyMode::kBuffered;

                    auto fnApplyBodyTimeout = [hFd, tpRequestDeadline]() {
                        const int nLeft = remainingSecondsTo(tpRequestDeadline);
                        if (nLeft <= 0) {
                            return false;
                        }
                        setSocketTimeout(hFd, nLeft);
                        return true;
                    };

                    auto fnPrepareBodyRead = [&]() {
                        if (ctxRequest.m_pRoute->m_eBodyMode != BodyMode::kNone) {
                            const std::string *pExpect =
                                ctxRequest.m_request.findHeader("expect");
                            if (pExpect != nullptr && is100ContinueExpect(*pExpect)) {
                                const std::string strContinue =
                                    "HTTP/1.1 100 Continue\r\n\r\n";
                                const auto tpDirect =
                                    std::chrono::steady_clock::now() +
                                    std::chrono::seconds(std::min(
                                        m_config.m_nResponseTimeoutSeconds,
                                        m_config.m_nHeaderTimeoutSeconds));
                                upTransport->writeAll(strContinue.data(), strContinue.size(),
                                                      tpDirect);
                            }
                        }
                        setSocketTimeout(hFd,
                                         remainingSecondsTo(tpRequestDeadline) > 0
                                             ? remainingSecondsTo(tpRequestDeadline)
                                             : 1);
                    };

                    auto fnReadBufferedBody = [&]() {
                        // BodyStream 接管当前缓冲（正文 + 可能的后续请求字节）。
                        BodyStream stream(*upTransport, std::move(strBuf),
                                          ctxRequest.m_request.m_u64ContentLength,
                                          fnApplyBodyTimeout);
                        strBuf.clear();
                        const bool bRouteBounded =
                            ctxRequest.m_pRoute->m_bReadBodyBeforeAuth;
                        const uint64_t u64ReadLimit =
                            bRouteBounded ? ctxRequest.m_pRoute->m_u64MaxBody
                                          : m_config.m_nMaxJsonBytes;
                        const size_t nMemLimit =
                            bRouteBounded ? static_cast<size_t>(u64ReadLimit)
                                          : m_config.m_nBodyMemoryLimit;
                        ctxRequest.m_strBody.reserve(
                            static_cast<size_t>(std::min<uint64_t>(
                                ctxRequest.m_request.m_u64ContentLength, nMemLimit)));
                        int hSpill = -1;
                        auto fnCloseSpill = [&hSpill]() {
                            if (hSpill >= 0) {
                                ::close(hSpill);
                                hSpill = -1;
                            }
                        };
                        std::array<char, kStreamChunk> arrChunk{};
                        uint64_t u64TotalRead = 0;
                        try {
                            while (true) {
                                const size_t nBytes = stream.read(arrChunk.data(), arrChunk.size());
                                if (nBytes == 0) {
                                    break;
                                }
                                u64TotalRead += nBytes;
                                if (u64TotalRead > u64ReadLimit) {
                                    if (bRouteBounded) {
                                        throw err::invalidRequest("请求体超过该路由上限");
                                    }
                                    throw err::requestTooLarge("请求体超过上限");
                                }
                                if (!ctxRequest.m_bBodySpilled &&
                                    ctxRequest.m_strBody.size() + nBytes <= nMemLimit) {
                                    ctxRequest.m_strBody.append(arrChunk.data(), nBytes);
                                    continue;
                                }
                                if (!ctxRequest.m_bBodySpilled) {
                                    // 首次溢出：先取容量预约，再写文件。ENOSPC/EDQUOT
                                    // 或预约失败映射 507，不伪装 500。
                                    if (m_pStore != nullptr) {
                                        optSpillReserve.emplace(
                                            m_pStore->reserveForWrite(
                                                ctxRequest.m_request.m_u64ContentLength));
                                    }
                                    const fs::path pathSpillDir = m_config.m_pathRoot / "http";
                                    std::error_code resMkEc;
                                    fs::create_directories(pathSpillDir, resMkEc);
                                    if (resMkEc) {
                                        if (resMkEc.value() == ENOSPC ||
                                            resMkEc.value() == EDQUOT) {
                                            throw err::insufficientStorage(
                                                "创建请求体溢写目录失败：空间不足");
                                        }
                                        throw err::internal("创建请求体溢写目录失败");
                                    }
                                    const fs::path pathSpill =
                                        pathSpillDir / ("body-" + randomId() + ".tmp");
                                    hSpill = ::open(pathSpill.c_str(),
                                                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                                                    0600);
                                    if (hSpill < 0) {
                                        throwFsError(errno, "创建请求体溢写文件失败");
                                    }
                                    writeAllFd(hSpill, ctxRequest.m_strBody.data(),
                                               ctxRequest.m_strBody.size());
                                    ctxRequest.m_strBody.clear();
                                    ctxRequest.m_strBody.shrink_to_fit();
                                    ctxRequest.m_bBodySpilled = true;
                                    ctxRequest.m_pathBodySpill = pathSpill;
                                }
                                writeAllFd(hSpill, arrChunk.data(), nBytes);
                            }
                        } catch (...) {
                            fnCloseSpill();
                            ctxRequest.discardBodySpill();
                            throw;
                        }
                        fnCloseSpill();
                        // 正文消费完毕：把前缀中未消费的尾部交回，作为下一条请求。
                        strBuf = stream.takeLeftover();
                        ctxRequest.m_bBodyConsumed = true;
                        Metrics::instance().increment(
                            "sp_bytes_received_total",
                            static_cast<int64_t>(u64TotalRead));
                    };

                    if (bReadBodyBeforeAuth) {
                        fnPrepareBodyRead();
                        fnReadBufferedBody();
                    }

                    if (ctxRequest.m_pRoute->m_bRequireAuth) {
                        m_pPipeline.authenticate(ctxRequest);
                    }
                    m_pPipeline.acquirePermit(ctxRequest);

                    if (ctxRequest.m_pRoute->m_eBodyMode != BodyMode::kNone &&
                        !bReadBodyBeforeAuth) {
                        fnPrepareBodyRead();
                    }

                    if (ctxRequest.m_pRoute->m_eBodyMode == BodyMode::kBuffered) {
                        if (!bReadBodyBeforeAuth) {
                            fnReadBufferedBody();
                        }
                    } else if (ctxRequest.m_pRoute->m_eBodyMode == BodyMode::kStreamed) {
                        BodyStream stream(*upTransport, std::move(strBuf),
                                          ctxRequest.m_request.m_u64ContentLength,
                                          fnApplyBodyTimeout);
                        strBuf.clear();
                        // m_pBodyReader 的生命周期必须由 RAII 管住：handle() 抛异常时
                        // 直接跳到外层 catch（finish 与审计仍会读 ctxRequest），若只在
                        // 正常路径清空，指针会悬垂到已析构的 BodyStream 上，读取即 UAF。
                        // guard 在 stream 之后声明，析构先于 stream，因此清空总在销毁之前。
                        struct BodyReaderGuard {
                            RequestContext &m_ctxRequest;
                            ~BodyReaderGuard() { m_ctxRequest.m_pBodyReader = nullptr; }
                        } guardBodyReader{ctxRequest};
                        ctxRequest.m_pBodyReader = &stream;
                        m_pPipeline.handle(ctxRequest);
                        ctxRequest.m_bBodyConsumed =
                            stream.consumed() == ctxRequest.m_request.m_u64ContentLength;
                        // 完整消费才把尾部交回；未读完则连接即将关闭，不保留。
                        if (ctxRequest.m_bBodyConsumed) {
                            strBuf = stream.takeLeftover();
                        }
                    } else {
                        ctxRequest.m_bBodyConsumed = true;
                    }

                    if (ctxRequest.m_pRoute->m_eBodyMode != BodyMode::kStreamed) {
                        m_pPipeline.handle(ctxRequest);
                    }
                }
            } catch (const RequestTimeout &) {
                logWarn("http.request_timeout", {{"request_id", ctxRequest.m_strRequestId},
                                                 {"route", ctxRequest.m_strRouteName}});
                ctxRequest.m_resResponse = Response::json(
                    408, {{"error", {{"code", "request_timeout"},
                                     {"message", "请求处理超过总时长上限"},
                                     {"request_id", ctxRequest.m_strRequestId}}}});
                bKeepAlive = false;
            } catch (const Error &pError) {
                ctxRequest.m_resResponse = Response::json(
                    pError.m_nStatus, {{"error", {{"code", pError.m_strCode},
                                                  {"message", pError.what()},
                                                  {"request_id", ctxRequest.m_strRequestId}}}});
                if (pError.m_optHeader.has_value()) {
                    ctxRequest.m_resResponse.setHeader(pError.m_optHeader->first,
                                                       pError.m_optHeader->second);
                }
                if (pError.m_nStatus == 507) {
                    Metrics::instance().increment("sp_write_rejected_capacity_total");
                } else if (pError.m_strCode == "database_unavailable") {
                    Metrics::instance().increment("sp_db_unavailable_total");
                }
                if (pError.m_nStatus >= 500) {
                    logWarn("http.request_failed", {{"request_id", ctxRequest.m_strRequestId},
                                                    {"route", ctxRequest.m_strRouteName},
                                                    {"code", pError.m_strCode},
                                                    {"message", pError.what()}});
                }
            } catch (const std::exception &pError) {
                logError("http.unhandled_error", {{"request_id", ctxRequest.m_strRequestId},
                                                  {"route", ctxRequest.m_strRouteName},
                                                  {"error", pError.what()}});
                ctxRequest.m_resResponse = Response::json(
                    500, {{"error", {{"code", "internal_error"},
                                     {"message", "内部错误"},
                                     {"request_id", ctxRequest.m_strRequestId}}}});
            }
            ctxRequest.discardBodySpill();
            optSpillReserve.reset();

            const int nStatus = ctxRequest.m_resResponse.m_nStatus;
            if (!ctxRequest.m_bBodyConsumed && ctxRequest.m_request.m_u64ContentLength > 0) {
                bKeepAlive = false;
            }
            if (pOrigin != nullptr &&
                corsOriginAllowed(*pOrigin, m_config.m_strCorsAllowedOrigin)) {
                setCorsHeaders(ctxRequest.m_resResponse, *pOrigin);
            }
            ctxRequest.m_resResponse.setHeader("X-Request-ID", ctxRequest.m_strRequestId);
            setSecurityHeaders(ctxRequest.m_resResponse, m_config);
            // 停止已发布：本轮响应后关闭连接，不再接下一条 keep-alive/pipeline 请求。
            if (m_bStopping.load()) {
                bKeepAlive = false;
            }
            ctxRequest.m_resResponse.setHeader("Connection", bKeepAlive ? "keep-alive" : "close");
            if (ctxRequest.m_resResponse.headerOr("Date").empty()) {
                // Date 用 IMF-fixdate（RFC 9110 §10.2.2），不依赖进程 locale。
                ctxRequest.m_resResponse.setHeader("Date", formatImfFixdate(nowUtc()));
            }

            // 最终响应整理：认证结果带来的附加响应头在这里统一附着。
            // 此前的错误分支会整体替换 Response，认证阶段写的头已被覆盖；必须在发送
            // 之前完成，也不能挪到发送后的 finish 审计回调里。
            try {
                m_pPipeline.finalizeResponse(ctxRequest);
            } catch (const std::exception &pError) {
                logWarn("http.finalize_failed", {{"error", pError.what()}});
            }

            // 发送最终响应：从写响应头前取一次绝对截止，涵盖响应头与全部正文，
            // 部分进展不重置。
            uint64_t u64BytesSent = 0;
            const auto tpResponseDeadline =
                std::chrono::steady_clock::now() +
                std::chrono::seconds(m_config.m_nResponseTimeoutSeconds);
            auto fnWrite = [&](const char *szData, size_t nSize) {
                upTransport->writeAll(szData, nSize, tpResponseDeadline);
                u64BytesSent += nSize;
            };
            try {
                std::string strHead = "HTTP/1.1 " + std::to_string(nStatus) + " " +
                                      reasonPhrase(nStatus) + "\r\n";
                for (const auto &[strName, strValue] : ctxRequest.m_resResponse.m_vHeaders) {
                    strHead += strName + ": " + strValue + "\r\n";
                }
                uint64_t u64ContentLength = ctxRequest.m_resResponse.m_strBody.size();
                if (ctxRequest.m_resResponse.m_spFile != nullptr) {
                    u64ContentLength = ctxRequest.m_resResponse.m_spFile->m_u64Length;
                } else if (ctxRequest.m_resResponse.m_optChunkedLength.has_value()) {
                    u64ContentLength = *ctxRequest.m_resResponse.m_optChunkedLength;
                }
                const bool bHead = ctxRequest.m_request.m_strMethod == "HEAD";
                const bool bNoBodyStatus = nStatus == 304 || nStatus == 204;
                if (!bNoBodyStatus) {
                    strHead += "Content-Length: " + std::to_string(u64ContentLength) + "\r\n";
                }
                strHead += "\r\n";
                fnWrite(strHead.data(), strHead.size());
                if (!bNoBodyStatus && !bHead && !ctxRequest.m_resResponse.m_bHeadOnly) {
                    if (ctxRequest.m_resResponse.m_spFile != nullptr) {
                        std::array<char, kFileChunk> arrBuffer{};
                        uint64_t u64Offset = ctxRequest.m_resResponse.m_spFile->m_u64Offset;
                        uint64_t u64Remaining = ctxRequest.m_resResponse.m_spFile->m_u64Length;
                        while (u64Remaining > 0) {
                            const size_t nWanted = static_cast<size_t>(
                                std::min<uint64_t>(u64Remaining, arrBuffer.size()));
                            ctxRequest.m_resResponse.m_spFile->m_handle.preadExact(
                                arrBuffer.data(), nWanted, u64Offset);
                            fnWrite(arrBuffer.data(), nWanted);
                            u64Offset += nWanted;
                            u64Remaining -= nWanted;
                            Metrics::instance().increment("sp_bytes_sent_total",
                                                          static_cast<int64_t>(nWanted));
                        }
                    } else if (ctxRequest.m_resResponse.m_spChunked != nullptr) {
                        uint64_t u64Offset = 0;
                        uint64_t u64Remaining = u64ContentLength;
                        while (u64Remaining > 0) {
                            const uint64_t u64Wanted = std::min<uint64_t>(u64Remaining, kFileChunk);
                            std::string strBlock;
                            if (!ctxRequest.m_resResponse.m_spChunked->readRange(
                                    u64Offset, u64Wanted, strBlock)) {
                                throw std::runtime_error("分块正文读取失败");
                            }
                            fnWrite(strBlock.data(), strBlock.size());
                            u64Offset += strBlock.size();
                            u64Remaining -= strBlock.size();
                            Metrics::instance().increment("sp_bytes_sent_total",
                                                          static_cast<int64_t>(strBlock.size()));
                        }
                    } else if (!ctxRequest.m_resResponse.m_strBody.empty()) {
                        fnWrite(ctxRequest.m_resResponse.m_strBody.data(),
                                ctxRequest.m_resResponse.m_strBody.size());
                        Metrics::instance().increment(
                            "sp_bytes_sent_total",
                            static_cast<int64_t>(ctxRequest.m_resResponse.m_strBody.size()));
                    }
                }
            } catch (const std::exception &pError) {
                // 响应已开始发送（或发送截止到期）：终止连接并告警，不再发送第二个
                // JSON 错误。记录超时类别、请求 ID 与已发字节，不记录敏感正文。
                logWarn("http.response_failed", {{"request_id", ctxRequest.m_strRequestId},
                                                 {"route", ctxRequest.m_strRouteName},
                                                 {"category", "send_deadline_or_io"},
                                                 {"bytes_sent", u64BytesSent},
                                                 {"error", pError.what()}});
                bKeepAlive = false;
            }

            const double dSeconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - tpStarted).count();
            Metrics::instance().recordRequest(ctxRequest.m_strRouteName, nStatus, dSeconds);
            try {
                m_pPipeline.finish(ctxRequest, dSeconds, nStatus);
            } catch (const std::exception &pError) {
                logWarn("http.finish_failed", {{"error", pError.what()}});
            }
            if (!bKeepAlive) {
                // 早拒答路径：正文没读完就拒绝（401/403/413/429 等）。
                //
                // - 直接 close 时接收队列仍有未读数据，内核会向对端发 RST，把客户端
                //   尚未读走的响应（哪怕是刚写出的 401）一起丢掉。
                // - 关闭前先半关写并在有界预算内排空，让对端把正在写的正文送完后再
                //   收到 FIN。
                // - 正文已读完的连接（HTTP/1.0 或 Connection: close 且正文已消费）
                //   不排空，避免无谓等待。
                if (!ctxRequest.m_bBodyConsumed &&
                    ctxRequest.m_request.m_u64ContentLength > 0) {
                    drainBeforeEarlyClose(*upTransport);
                }
                return;
            }
        }
    } catch (const std::exception &pError) {
        logWarn("http.connection_unhandled",
                {{"peer", strPeer}, {"error", pError.what()}});
    }
}

}  // namespace sp
