/**
 * @file tls.cpp
 * @brief 明文与 TLS 两种传输实现：读写、有界收尾与排空。
 *
 * 约束：
 *   - 写路径与收尾等待用绝对截止加 poll；读侧依赖接入层设置的 SO_RCVTIMEO。
 *   - 写路径临时把 fd 切非阻塞，析构时恢复；O_NONBLOCK 不得泄漏到后续阻塞读。
 *   - 排空是有界尽力而为：响应已写出，出错只记日志，不抛给调用方。
 *   - fd 由接入层在注册表锁内关闭；传输对象不 close，也不向可能复用的 fd 写数据。
 */

#include "http/tls.h"

#include <fcntl.h>
#include <poll.h>
#include <openssl/err.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <system_error>

#include "common/log.h"

namespace sp {
namespace {

// 取 OpenSSL 错误队列中的第一条错误文本；队列为空时返回固定文案。
std::string opensslError() {
    char arrBuffer[256];
    const unsigned long u64Code = ERR_get_error();
    if (u64Code == 0) {
        return "未知 TLS 错误";
    }
    ERR_error_string_n(u64Code, arrBuffer, sizeof(arrBuffer));
    return arrBuffer;
}

// 距绝对截止的剩余毫秒；已到期返回 0。
int remainingMs(std::chrono::steady_clock::time_point tpDeadline) {
    const auto nMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                         tpDeadline - std::chrono::steady_clock::now())
                         .count();
    return nMs <= 0 ? 0 : static_cast<int>(nMs);
}

// 在非阻塞 fd 上等待可读写事件，直到绝对截止。
//
// - 到期抛 ETIMEDOUT，其他 poll 错误抛对应 errno 的 system_error。
// - EINTR 只重试，不重新计算预算。
void waitReadyOrThrow(int hFd, short sEvents, std::chrono::steady_clock::time_point tpDeadline,
                      const char *szWhat) {
    for (;;) {
        const int nMs = remainingMs(tpDeadline);
        if (nMs <= 0) {
            throw std::system_error(ETIMEDOUT, std::generic_category(), szWhat);
        }
        struct pollfd resPoll {};
        resPoll.fd = hFd;
        resPoll.events = sEvents;
        const int nReady = ::poll(&resPoll, 1, nMs);
        if (nReady > 0) {
            return;
        }
        if (nReady == 0) {
            throw std::system_error(ETIMEDOUT, std::generic_category(), szWhat);
        }
        if (errno == EINTR) {
            continue;
        }
        throw std::system_error(errno, std::generic_category(), szWhat);
    }
}

// 写出期间把 fd 切到非阻塞（由 poll 驱动），析构时恢复原模式。
//
// - 读侧仍用阻塞加 SO_RCVTIMEO 的预算；O_NONBLOCK 泄漏到后续阻塞读会让 EAGAIN
//   被误当成 EOF。
class NonBlockGuard {
public:
    explicit NonBlockGuard(int hFd) : m_hFd(hFd) {
        m_nPrevFlags = ::fcntl(m_hFd, F_GETFL, 0);
        if (m_nPrevFlags >= 0) {
            ::fcntl(m_hFd, F_SETFL, m_nPrevFlags | O_NONBLOCK);
        }
    }
    ~NonBlockGuard() {
        if (m_nPrevFlags >= 0) {
            ::fcntl(m_hFd, F_SETFL, m_nPrevFlags);
        }
    }
    NonBlockGuard(const NonBlockGuard &) = delete;
    NonBlockGuard &operator=(const NonBlockGuard &) = delete;

private:
    int m_hFd;
    int m_nPrevFlags = -1;
};

class PlainTransport : public Transport {
public:
    explicit PlainTransport(int hFd) : m_hFd(hFd) {}
    ~PlainTransport() override {
        if (m_hFd >= 0) {
            ::close(m_hFd);
        }
    }

    size_t read(char *pBuffer, size_t nSize) override {
        for (;;) {
            const ssize_t nBytes = ::recv(m_hFd, pBuffer, nSize, 0);
            if (nBytes > 0) {
                return static_cast<size_t>(nBytes);
            }
            if (nBytes == 0) {
                return 0;
            }
            if (errno == EINTR) {
                continue;
            }
            throw std::system_error(errno, std::generic_category(), "读取连接失败");
        }
    }

    void writeAll(const char *szData, size_t nSize,
                  std::chrono::steady_clock::time_point tpDeadline) override {
        NonBlockGuard guardNonblock(m_hFd);

        
        size_t nWritten = 0;
        while (nWritten < nSize) {
            if (remainingMs(tpDeadline) <= 0) {
                throw std::system_error(ETIMEDOUT, std::generic_category(), "写入连接超时");
            }
            const ssize_t nBytes =
                ::send(m_hFd, szData + nWritten, nSize - nWritten, MSG_NOSIGNAL);
            if (nBytes > 0) {
                nWritten += static_cast<size_t>(nBytes);
                continue;
            }
            if (nBytes < 0 && errno == EINTR) {
                continue;
            }
            if (nBytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                waitReadyOrThrow(m_hFd, POLLOUT, tpDeadline, "写入连接超时");
                continue;
            }
            throw std::system_error(errno, std::generic_category(), "写入连接失败");
        }
    }

    // 明文收尾只发 FIN：shutdown(SHUT_WR) 不阻塞，内核立刻排队，因此忽略时长预算。
    // 之后的 close 由接入层在注册表锁内完成，这里绝不 close，避免破坏防 ABA 规则。
    void gracefulShutdown(int nTimeoutMs) override {
        (void)nTimeoutMs;
        shutdownWrite();
    }

    // 明文连接的排空：先半关写（发 FIN），再在字节与时间预算内丢弃对端仍在写的正文。
    //
    // - FIN 先发是有意的：正常客户端收全响应后会停止上传，多数连接只排空少量字节
    //   就等到 EOF。
    // - 预算用于兜住"客户端不看响应、继续灌数据"的情况。
    void drainBeforeClose(std::chrono::steady_clock::time_point tpDeadline,
                          uint64_t u64MaxBytes) override {
        if (m_hFd < 0) {
            return;
        }
        shutdownWrite();
        // 用非阻塞 fd 加 poll，不用 SO_RCVTIMEO：预算可能是亚秒级，而套接字的
        // SO_RCVTIMEO 由接入层按请求绝对截止设置，不能被这里改写。
        NonBlockGuard guardNonblock(m_hFd);
        std::array<char, 16 * 1024> arrBuffer{};
        uint64_t u64Drained = 0;
        while (u64Drained < u64MaxBytes) {
            const int nMs = remainingMs(tpDeadline);
            if (nMs <= 0) {
                return;
            }
            struct pollfd resPoll {};
            resPoll.fd = m_hFd;
            resPoll.events = POLLIN;
            const int nReady = ::poll(&resPoll, 1, nMs);
            if (nReady < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return;
            }
            if (nReady == 0) {
                return;
            }
            const size_t nWanted = static_cast<size_t>(
                std::min<uint64_t>(u64MaxBytes - u64Drained, arrBuffer.size()));
            const ssize_t nBytes = ::recv(m_hFd, arrBuffer.data(), nWanted, MSG_DONTWAIT);
            if (nBytes > 0) {
                u64Drained += static_cast<uint64_t>(nBytes);
                continue;
            }
            if (nBytes == 0) {
                return;  // 对端 FIN：正文已结束
            }
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return;  // RST 或其它读错：已无可排空的内容
        }
    }

    int releaseFd() override {
        const int hFd = m_hFd;
        m_hFd = -1;
        return hFd;
    }

    bool tls() const override { return false; }

private:
    // 明文半关写：只发 FIN，内核立刻排队且不阻塞，因此不需要时长预算。
    //
    // - 不是接口方法：Transport 不提供无界收尾入口（见 tls.h 的说明）。
    void shutdownWrite() {
        if (m_hFd >= 0) {
            ::shutdown(m_hFd, SHUT_WR);
        }
    }

    int m_hFd;
};

class TlsTransport : public Transport {
public:
    TlsTransport(int hFd, SSL_CTX *hContext, int nHandshakeTimeoutSeconds)
        : m_hFd(hFd) {
        m_hSsl = SSL_new(hContext);
        if (m_hSsl == nullptr) {
            throw std::runtime_error("SSL 对象创建失败");
        }
        if (SSL_set_fd(m_hSsl, hFd) != 1) {
            SSL_free(m_hSsl);
            m_hSsl = nullptr;
            throw std::runtime_error("SSL 绑定连接失败");
        }
        handshake(nHandshakeTimeoutSeconds);
    }

    ~TlsTransport() override {
        if (m_hSsl != nullptr) {
            // 正常收尾已由接入层在 close 之前完成（gracefulShutdown/drainBeforeClose
            // 发出 close_notify）。走到这里 m_hFd 仍 >= 0，只说明连接异常终止：
            // 补发一次尽力而为的 close_notify，失败也不影响 SSL_free。
            //
            // - releaseFd() 之后 m_hFd 为 -1，这里跳过：绝不向可能已被复用的 fd
            //   号发起 TLS 写（ABA）。
            // - SSL_SENT_SHUTDOWN 已置位时不得再调 SSL_shutdown：第二次关停会转去等
            //   对端的 close_notify，在阻塞 fd 上一直等到 SO_RCVTIMEO，把有界收尾
            //   变成等对端回包。
            if (m_hFd >= 0 && (SSL_get_shutdown(m_hSsl) & SSL_SENT_SHUTDOWN) == 0) {
                ERR_clear_error();
                SSL_shutdown(m_hSsl);
            }
            
            SSL_free(m_hSsl);
            m_hSsl = nullptr;
        }
        if (m_hFd >= 0) {
            ::close(m_hFd);
        }
    }

    size_t read(char *pBuffer, size_t nSize) override {
        // 每次调用前清空本线程的 OpenSSL 错误队列。
        //
        // - 错误队列是线程级的：上一次失败（握手探测、别的 SSL 对象）遗留的错误会让
        //   SSL_get_error 返回过期结果，把一次正常读取误判为失败。
        // - 清空必须紧跟失败的调用之前。
        ERR_clear_error();
        const int nBytes = SSL_read(m_hSsl, pBuffer, static_cast<int>(nSize));
        if (nBytes > 0) {
            return static_cast<size_t>(nBytes);
        }
        const int nError = SSL_get_error(m_hSsl, nBytes);
        if (nError == SSL_ERROR_ZERO_RETURN) {
            return 0;
        }
        if (nError == SSL_ERROR_SYSCALL && errno == EINTR) {
            return read(pBuffer, nSize);
        }
        if (nError == SSL_ERROR_WANT_READ || nError == SSL_ERROR_WANT_WRITE) {
            throw std::system_error(EAGAIN, std::generic_category(), "TLS 读取超时");
        }
        throw std::runtime_error("TLS 读取失败: " + opensslError());
    }

    void writeAll(const char *szData, size_t nSize,
                  std::chrono::steady_clock::time_point tpDeadline) override {
        // SSL_write 返回可重试错误时按 WANT_WRITE/WANT_READ 轮询重试。
        //
        // - fd 切非阻塞，poll 用绝对截止，每次进展后重算剩余时间。
        // - 只在块间检查不够：一次 SSL_write 可能因对端不快读而持续 WANT_WRITE。
        NonBlockGuard guardNonblock(m_hFd);
        size_t nWritten = 0;
        while (nWritten < nSize) {
            if (remainingMs(tpDeadline) <= 0) {
                throw std::system_error(ETIMEDOUT, std::generic_category(), "TLS 写入超时");
            }
            ERR_clear_error();
            const int nBytes =
                SSL_write(m_hSsl, szData + nWritten, static_cast<int>(nSize - nWritten));
            if (nBytes > 0) {
                nWritten += static_cast<size_t>(nBytes);
                continue;
            }
            const int nError = SSL_get_error(m_hSsl, nBytes);
            if (nError == SSL_ERROR_WANT_WRITE || nError == SSL_ERROR_WANT_READ) {
                waitReadyOrThrow(m_hFd, nError == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN,
                                 tpDeadline, "TLS 写入超时");
                continue;
            }
            throw std::runtime_error("TLS 写入失败: " + opensslError());
        }
    }

    // TLS 正常收尾：在预算内发出 close_notify。
    //
    // - 非阻塞 fd 上 SSL_shutdown 可能返回 WANT_READ/WANT_WRITE：要写的
    //   close_notify 排在未发完的写之后，或要等对端的 close_notify。必须像
    //   writeAll 一样用绝对截止加 poll 续做，否则要么阻塞到超时，要么把"没发出去"
    //   当成成功。
    // - 返回 0 表示我方 close_notify 已发出、对端那条还没到，此时立即返回：对端不
    //   合作时等待只会白占连接线程。
    // - 到期或出错抛 system_error，由接入层 logWarn 后继续 close。
    void gracefulShutdown(int nTimeoutMs) override {
        if (m_hSsl == nullptr || m_hFd < 0) {
            return;
        }
        // close_notify 已发出就直接返回（排空路径可能刚发过）：本方法只保证我方
        // 发出通知，再调一次 SSL_shutdown 会转去等对端，在非阻塞 fd 上白等满
        // nTimeoutMs，让收尾预算被重复消耗。
        if ((SSL_get_shutdown(m_hSsl) & SSL_SENT_SHUTDOWN) != 0) {
            return;
        }
        const auto tpDeadline = std::chrono::steady_clock::now() +
                                std::chrono::milliseconds(std::max(nTimeoutMs, 0));
        NonBlockGuard guardNonblock(m_hFd);
        for (;;) {
            // 与 read/write 同理：错误队列是线程级的，上一次失败遗留的错误会让
            // SSL_get_error 返回过期结果，清空必须紧跟失败的调用之前。
            ERR_clear_error();
            const int nResult = SSL_shutdown(m_hSsl);
            if (nResult >= 0) {
                return;
            }
            const int nError = SSL_get_error(m_hSsl, nResult);
            if (nError == SSL_ERROR_SYSCALL && errno == EINTR) {
                continue;
            }
            if (nError != SSL_ERROR_WANT_READ && nError != SSL_ERROR_WANT_WRITE) {
                throw std::runtime_error("TLS 关闭失败: " + opensslError());
            }
            waitReadyOrThrow(m_hFd, nError == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN, tpDeadline,
                             "TLS 关闭超时");
        }
    }

    // TLS 连接的排空，与明文同语义，但必须是两段状态机。
    //
    // - 第一段发 close_notify（TLS 的半关写）：非阻塞 fd 上 SSL_shutdown 可能返回
    //   WANT_READ/WANT_WRITE，必须用绝对截止加 poll 续做，到期即放弃。
    // - 第二段在 SSL_SENT_SHUTDOWN 之后继续 SSL_read 丢弃对端仍在写的应用数据。
    //   接收队列里留着未读记录时直接 close，内核会向对端发 RST，客户端随即丢掉尚未
    //   读走的响应。读侧必须走 SSL_read 而不是裸 recv：密文要由 OpenSSL 解帧丢弃，
    //   裸读会留下半条记录。
    // - 两个预算（tpDeadline、u64MaxBytes）都必须有界：无界排空等于把一个连接线程
    //   交给对端（Slowloris）。
    // - 响应已经写出，排空只是降低 RST 概率的尽力而为；任何错误只记日志后退出，绝不
    //   抛给调用方，否则正常的早拒答收尾会变成连接错误。
    // - 不 close fd：由接入层在注册表锁内关闭，此处仍在 releaseFd 之前，fd 号不会被复用。
    void drainBeforeClose(std::chrono::steady_clock::time_point tpDeadline,
                          uint64_t u64MaxBytes) override {
        if (m_hSsl == nullptr || m_hFd < 0) {
            return;
        }
        // 整个排空期间 fd 非阻塞、由本方法的截止驱动；退出时恢复原模式，
        // 避免 O_NONBLOCK 泄漏给后续阻塞读（EAGAIN 会被误当 EOF）。
        NonBlockGuard guardNonblock(m_hFd);
        if (!sendCloseNotify(tpDeadline)) {
            // close_notify 发不出去的两种情形：对端已不可写，或预算先用完。
            // 此时对端要么不再收包、要么不再观察响应，继续读侧排空没有收益。
            return;
        }
        discardPeerData(tpDeadline, u64MaxBytes);
    }

    int releaseFd() override {
        const int hFd = m_hFd;
        m_hFd = -1;
        return hFd;
    }

    bool tls() const override { return true; }

private:
    // 非阻塞等待 fd 就绪，直到绝对截止；到期或出错返回 false。
    //
    // - 排空是尽力而为，调用方据此结束，不抛异常：响应已写出，不能被收尾错误波及。
    // - EINTR 只重试，不重新计算预算；与 waitReadyOrThrow 的区别就是"不抛"。
    bool waitFor(int nEvents, std::chrono::steady_clock::time_point tpDeadline) {
        for (;;) {
            const int nMs = remainingMs(tpDeadline);
            if (nMs <= 0) {
                return false;
            }
            struct pollfd resPoll {};
            resPoll.fd = m_hFd;
            resPoll.events = static_cast<short>(nEvents);
            const int nReady = ::poll(&resPoll, 1, nMs);
            if (nReady > 0) {
                return true;
            }
            if (nReady == 0) {
                return false;
            }
            if (errno != EINTR) {
                return false;
            }
        }
    }

    // 第一段：发出 close_notify，返回 SSL_SENT_SHUTDOWN 是否已置位。
    //
    // - 只有已置位才值得继续读侧排空。
    // - 已置位时不再调用 SSL_shutdown：再调一次会转去等对端的 close_notify
    //   （WANT_READ），既不是失败，也不该占用排空预算。
    bool sendCloseNotify(std::chrono::steady_clock::time_point tpDeadline) {
        for (;;) {
            if ((SSL_get_shutdown(m_hSsl) & SSL_SENT_SHUTDOWN) != 0) {
                return true;
            }
            if (remainingMs(tpDeadline) <= 0) {
                return false;
            }
            // 错误队列是线程级的：上一次失败遗留的错误会让 SSL_get_error 返回
            // 过期结果，清空必须紧跟调用之前。
            ERR_clear_error();
            const int nResult = SSL_shutdown(m_hSsl);
            if (nResult >= 0) {
                // 0 = 我方 close_notify 已发出、对端的那条还没到；1 = 双向都完成。
                return (SSL_get_shutdown(m_hSsl) & SSL_SENT_SHUTDOWN) != 0;
            }
            const int nError = SSL_get_error(m_hSsl, nResult);
            if (nError == SSL_ERROR_SYSCALL && errno == EINTR) {
                continue;
            }
            if (nError != SSL_ERROR_WANT_READ && nError != SSL_ERROR_WANT_WRITE) {
                // 对端已 RST/FIN 或协议错误：close_notify 发不出去。记录后结束（不抛）。
                logWarn("http.tls_drain_shutdown_failed",
                        {{"error", opensslError()}, {"ssl_error", nError}, {"errno", errno}});
                return false;
            }
            if (!waitFor(nError == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN, tpDeadline)) {
                return (SSL_get_shutdown(m_hSsl) & SSL_SENT_SHUTDOWN) != 0;
            }
        }
    }

    // 第二段：在 SSL_SENT_SHUTDOWN 之后丢弃对端仍在写的应用数据。
    //
    // - ZERO_RETURN（对端 close_notify）与预算用尽是正常结束。
    // - SSL 协议错误只记录后结束，不影响已写出的响应。
    void discardPeerData(std::chrono::steady_clock::time_point tpDeadline, uint64_t u64MaxBytes) {
        std::array<char, 16 * 1024> arrBuffer{};
        uint64_t u64Drained = 0;
        while (u64Drained < u64MaxBytes) {
            if (remainingMs(tpDeadline) <= 0) {
                return;
            }
            const size_t nWanted =
                static_cast<size_t>(std::min<uint64_t>(u64MaxBytes - u64Drained, arrBuffer.size()));
            ERR_clear_error();
            const int nBytes = SSL_read(m_hSsl, arrBuffer.data(), static_cast<int>(nWanted));
            if (nBytes > 0) {
                u64Drained += static_cast<uint64_t>(nBytes);
                continue;
            }
            const int nError = SSL_get_error(m_hSsl, nBytes);
            if (nError == SSL_ERROR_ZERO_RETURN) {
                return;  // 对端 close_notify：正文已结束
            }
            if (nError == SSL_ERROR_WANT_READ || nError == SSL_ERROR_WANT_WRITE) {
                if (!waitFor(nError == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN, tpDeadline)) {
                    return;  // 预算用尽
                }
                continue;
            }
            if (nError == SSL_ERROR_SYSCALL && errno == EINTR) {
                continue;
            }
            if (nError == SSL_ERROR_SYSCALL) {
                // 对端直接断 TCP 且未发 close_notify：客户端读完响应后立刻 close 就是
                // 这种形态，属于排空要处理的正常收尾，不是服务端异常。按 warn 记会让
                // 每次早拒答都刷一条告警，所以用 debug 并带上已排空字节数。
                logDebug("http.tls_drain_peer_closed",
                         {{"errno", errno}, {"drained_bytes", u64Drained}});
                return;
            }
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
            // OpenSSL 3.x 把同一个"未发 close_notify 直接断 TCP"报成 SSL_ERROR_SSL 加
            // SSL_R_UNEXPECTED_EOF_WHILE_READING（1.1.1 及更早走上面的 SYSCALL）。
            // 同属正常收尾形态，按 debug 记，避免每条早拒答刷一条 warn。
            if (nError == SSL_ERROR_SSL &&
                ERR_GET_REASON(ERR_peek_error()) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
                logDebug("http.tls_drain_peer_closed",
                         {{"errno", 0}, {"drained_bytes", u64Drained}});
                return;
            }
#endif
            // 其它 SSL 错误（记录损坏、协议错误等）：记录后退出，不影响已写出的响应。
            logWarn("http.tls_drain_read_failed", {{"error", opensslError()},
                                                  {"ssl_error", nError},
                                                  {"drained_bytes", u64Drained}});
            return;
        }
    }

    // 非阻塞轮询握手，总时长受 nTimeoutSeconds 限制。
    //
    // - 客户端建立 TCP 后不发握手数据时，连接线程不会被无限期占用。
    // - 结束后恢复套接字原有的阻塞模式。
    void handshake(int nTimeoutSeconds) {
        const int nPrevFlags = ::fcntl(m_hFd, F_GETFL, 0);
        if (nPrevFlags >= 0) {
            ::fcntl(m_hFd, F_SETFL, nPrevFlags | O_NONBLOCK);
        }
        const auto tpDeadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(nTimeoutSeconds);
        int nResult = 0;
        while ((nResult = (ERR_clear_error(), SSL_accept(m_hSsl))) != 1) {
            const int nError = SSL_get_error(m_hSsl, nResult);
            if (nError == SSL_ERROR_SYSCALL && errno == EINTR) {
                continue;
            }
            if (nError != SSL_ERROR_WANT_READ && nError != SSL_ERROR_WANT_WRITE) {
                break;
            }
            const long nWaitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     tpDeadline - std::chrono::steady_clock::now())
                                     .count();
            if (nWaitMs <= 0) {
                fail("TLS 握手超时");
            }
            struct pollfd resPoll {};
            resPoll.fd = m_hFd;
            resPoll.events = nError == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT;
            const int nReady = ::poll(&resPoll, 1, static_cast<int>(nWaitMs));
            if (nReady < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fail(std::string("TLS 握手等待失败: ") + std::strerror(errno));
            }
            if (nReady == 0) {
                fail("TLS 握手超时");
            }
        }
        if (nResult != 1) {
            fail("TLS 握手失败: " + opensslError());
        }
        if (nPrevFlags >= 0) {
            ::fcntl(m_hFd, F_SETFL, nPrevFlags);
        }
    }

    // 握手失败的统一出口：释放 SSL 并置空，避免析构时二次释放。
    [[noreturn]] void fail(const std::string &strMessage) {
        SSL_free(m_hSsl);
        m_hSsl = nullptr;
        throw std::runtime_error(strMessage);
    }

    int m_hFd;
    SSL *m_hSsl = nullptr;
};

}  // namespace

// 加载证书链与私钥并校验二者匹配；两个路径都为空时构造空的明文上下文。
//
// - 最低协议版本为 TLS 1.2，关闭压缩与重协商。
// - 任一加载步骤失败即抛 runtime_error，进程不进入服务状态。
TlsContext::TlsContext(const std::string &strCertPath, const std::string &strKeyPath) {
    if (strCertPath.empty() && strKeyPath.empty()) {
        return;
    }
    SSL_CTX *hContext = SSL_CTX_new(TLS_server_method());
    if (hContext == nullptr) {
        throw std::runtime_error("TLS 上下文创建失败");
    }
    SSL_CTX_set_min_proto_version(hContext, TLS1_2_VERSION);
    // 禁止重协商：TLS 1.3 本身没有重协商，该选项挡住降级到 1.2 后客户端反复重协商
    // 消耗连接线程（CVE-2009-3555 一类攻击面）。不改动证书与最低协议版本策略。
    SSL_CTX_set_options(hContext, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
    if (SSL_CTX_use_certificate_chain_file(hContext, strCertPath.c_str()) != 1) {
        SSL_CTX_free(hContext);
        throw std::runtime_error("加载 TLS 证书失败: " + strCertPath + " (" + opensslError() + ")");
    }
    if (SSL_CTX_use_PrivateKey_file(hContext, strKeyPath.c_str(), SSL_FILETYPE_PEM) != 1) {
        SSL_CTX_free(hContext);
        throw std::runtime_error("加载 TLS 私钥失败: " + strKeyPath + " (" + opensslError() + ")");
    }
    if (SSL_CTX_check_private_key(hContext) != 1) {
        SSL_CTX_free(hContext);
        throw std::runtime_error("TLS 私钥与证书不匹配");
    }
    m_hContext = hContext;
}

TlsContext::~TlsContext() {
    if (m_hContext != nullptr) {
        SSL_CTX_free(m_hContext);
    }
}

// 构造明文传输，接管 fd 的所有权。
std::unique_ptr<Transport> makePlainTransport(int hFd) {
    return std::make_unique<PlainTransport>(hFd);
}

// 构造 TLS 传输并在构造函数内完成握手；握手失败即抛异常且不接管 fd。
std::unique_ptr<Transport> makeTlsTransport(int hFd, SSL_CTX *hContext,
                                            int nHandshakeTimeoutSeconds) {
    return std::make_unique<TlsTransport>(hFd, hContext, nHandshakeTimeoutSeconds);
}

}  // namespace sp