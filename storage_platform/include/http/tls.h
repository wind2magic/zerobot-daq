#pragma once

/**
 * @file tls.h
 * @brief TLS 上下文、连接读写传输与建连/收尾的时限约束。
 *
 * 约束：
 *   - 只配置证书时启用 TLS；非回环监听必须启用。
 *   - 写出与收尾只有带绝对截止的入口，不提供无截止重载。
 *   - fd 所有权在接入层与 Transport 之间显式交接，见 releaseFd。
 */

#include <openssl/ssl.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace sp {

/** @brief TLS 上下文。仅当配置了证书时启用；非回环监听必须启用。 */
class TlsContext {
public:
    TlsContext(const std::string &strCertPath, const std::string &strKeyPath);
    ~TlsContext();
    TlsContext(const TlsContext &) = delete;
    TlsContext &operator=(const TlsContext &) = delete;

    bool enabled() const { return m_hContext != nullptr; }
    SSL_CTX *get() const { return m_hContext; }

private:
    SSL_CTX *m_hContext = nullptr;
};

/** @brief 连接读写抽象：明文或 TLS。 */
class Transport {
public:
    virtual ~Transport() = default;
    /**
     * @brief 读取至多 nSize 字节。
     * @return 读取字节数；0 表示对端关闭。
     * @note 读取出错抛异常。
     */
    virtual size_t read(char *pBuffer, size_t nSize) = 0;
    /**
     * @brief 带绝对截止的完整写出，涵盖最终响应头与全部正文。
     * @param tpDeadline 绝对截止时刻。
     *
     * - 内部循环在每次进展、EINTR、WANT_READ/WANT_WRITE 后按 tpDeadline 重算剩余时间，
     *   使用非阻塞 fd 与 poll。
     * - 过期抛 errno=ETIMEDOUT 的 system_error。
     * - 没有无截止重载，调用方无法绕过该预算：只在服务器每块之间检查不足以约束单次
     *   writeAll 内的部分写，因此截止必须落在 writeAll 内部。
     */
    virtual void writeAll(const char *szData, size_t nSize,
                          std::chrono::steady_clock::time_point tpDeadline) = 0;
    /**
     * @brief 正常收尾：发 close_notify 或 FIN，总时长受 nTimeoutMs 限制。
     *
     * - 接口不提供无界 shutdown：裸 SSL_shutdown 在非阻塞 fd 或慢对端上会因
     *   WANT_READ/WANT_WRITE 反复续做，能一直阻塞到 SO_RCVTIMEO（秒级），等于把一个
     *   连接线程交给对端。收尾只有本方法与 drainBeforeClose 两个入口。
     * - 在仍持有 fd 且尚未 close 时由接入层调用一次，用于把"连接正常结束"与"直接
     *   close"区分开：TLS 必须发出 close_notify（RFC 8446 §6.1：缺少 close_notify 的
     *   对端只能按截断处理），明文至少半关写（FIN），否则接收队列里对端尚未读走的字节
     *   会随 close 变成 RST。
     * - nTimeoutMs 是总时长预算（非阻塞 fd + poll 驱动），到期即返回或抛异常，由调用方
     *   logWarn 后继续 close；实现绝不在此 close fd。
     * - 调用时机由接入层保证：fd 已从连接注册表移除（关停线程不会再 shutdown 它），但
     *   仍未 close（fd 号不会被复用），因此这里可以安全地放锁外执行。
     */
    virtual void gracefulShutdown(int nTimeoutMs) = 0;
    /**
     * @brief 关闭连接前的有界排空（lingering close）。
     *
     * - 先半关写（发 FIN/close_notify）通知对端不必再送正文，再在 u64MaxBytes 字节与
     *   tpDeadline 时限内丢弃对端正在写的正文，之后才由调用方 close。
     * - 用于"读正文之前就拒绝"的连接：此时接收队列仍有未读数据，直接 close 会让内核向
     *   对端发 RST，把客户端尚未读走的响应段一起丢掉。
     * - 两个预算都是必须的：无界排空等于把一个连接线程交给对端（Slowloris）。
     * - 到期或预算耗尽即返回，调用方随即 close。
     * - 排空属于尽力而为：实现不得抛异常（TLS 侧失败只记日志），否则会把正常的早拒答
     *   收尾变成连接错误。
     * - 实现不得 close fd：fd 仍归接入层在注册表锁内关闭。
     */
    virtual void drainBeforeClose(std::chrono::steady_clock::time_point tpDeadline,
                                  uint64_t u64MaxBytes) = 0;
    /**
     * @brief 交出 fd 所有权，并把内部 fd 置为 -1（析构不再 close）。
     * @note 接入层的连接注册表在同一把锁内完成"移除条目 + close"，避免关停线程
     *       shutdown 到已被复用编号的 fd。
     */
    virtual int releaseFd() = 0;
    /** @brief 是否为 TLS 连接。 */
    virtual bool tls() const = 0;
};

/** @brief 接管 fd 的所有权，返回明文传输。 */
std::unique_ptr<Transport> makePlainTransport(int hFd);
/**
 * @brief 接管 fd 的所有权，返回 TLS 传输。
 * @param nHandshakeTimeoutSeconds 握手总时长上限。
 * @note 握手以非阻塞轮询完成，总时长受该上限限制，防止客户端建连后不发握手数据占用
 *       线程。
 */
std::unique_ptr<Transport> makeTlsTransport(int hFd, SSL_CTX *hContext,
                                            int nHandshakeTimeoutSeconds);

}  // namespace sp