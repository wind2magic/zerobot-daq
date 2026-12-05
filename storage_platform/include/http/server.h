#pragma once

/**
 * @file server.h
 * @brief HTTP 接入层：监听、连接线程、请求管线与关停。
 *
 * 约束：
 *   - 接入层只负责 HTTP 机制与资源边界，业务状态判断全部在领域层完成。
 *   - fd 的移除与 close 同锁进行，避免关停线程作用到已复用编号的 fd（ABA）。
 *   - 连接线程是固定池；未认证来源的并发占用由按 IP 的连接上限约束。
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/blobstore.h"
#include "common/config.h"
#include "http/router.h"
#include "http/tls.h"

namespace sp {

/**
 * @brief 请求处理管线，由 API 层实现。
 * @note 接入层只负责 HTTP 机制与资源边界，业务状态判断全部在领域层完成。
 */
class RequestPipeline {
public:
    virtual ~RequestPipeline() = default;
    /** @brief 校验令牌并填充 ctx 的项目信息；失败抛 Error(401/403)。 */
    virtual void authenticate(RequestContext &ctxRequest) = 0;
    /** @brief 取得上传/下载并发许可；超出上限抛 Error(429)。 */
    virtual void acquirePermit(RequestContext &ctxRequest) = 0;
    virtual void releasePermit(RequestContext &ctxRequest) = 0;
    /** @brief 业务处理；异常由接入层统一映射为错误响应。 */
    virtual void handle(RequestContext &ctxRequest) = 0;
    /**
     * @brief 最终响应整理，在响应头开始写出之前调用。
     *
     * 认证结果带来的附加响应头（如 shadow 窗口的 Deprecation/Sunset）必须在这里附着：
     * 业务处理报错会替换整个 Response，在认证阶段写头会被覆盖；而发送之后的 finish 是
     * 审计回调，不能再改响应。
     */
    virtual void finalizeResponse(RequestContext &ctxRequest) { (void)ctxRequest; }
    /** @brief 请求结束：审计与指标。 */
    virtual void finish(const RequestContext &ctxRequest, double dSeconds, int nStatus) = 0;
};

/** @brief 接入层服务器，持有监听 fd、连接线程与连接注册表。 */
class Server {
public:
    /**
     * @brief 构造服务器。
     * @param pStore 用于请求体溢写的容量预约与启动期孤儿清理；可空（纯逻辑测试）。
     */
    Server(const Config &pConfig, Router router, RequestPipeline &pPipeline,
           BlobStore *pStore = nullptr);
    ~Server();
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    /** @brief 创建监听套接字（非阻塞）与关停唤醒管道；失败抛异常。 */
    void start();
    /**
     * @brief 启动连接线程并阻塞运行，直到 stop() 被调用。
     * @note 全部线程 join 后由本函数关闭监听/唤醒 fd（所有者语义，避免关停线程关掉仍
     *       被 accept 使用的 fd 造成 ABA）。
     */
    void run();
    /**
     * @brief 幂等停止：发布停止状态并唤醒 accept 循环。
     *
     * - 空闲连接立即 shutdown；已开始的请求在 SHUTDOWN_GRACE_SECONDS 内完成，到期强制
     *   shutdown 全部活动 socket。
     * - 不在此关闭监听 fd，由 run() 在所有连接线程退出后关闭。
     */
    void stop();

private:
    void connectionLoop();
    void serveConnection(int hFd, const std::string &strPeer, const std::string &strPeerIp);

protected:
    /** @brief 测试缝：单测可替换 Transport 工厂；生产路径仍走真实 socket/TLS。 */
    virtual std::unique_ptr<Transport> makeConnectionTransport(int hFd);
    /** @brief 测试缝：在已建立的 fd 上跑一次连接处理，不启动 accept 循环。 */
    void serveConnectionForTest(int hFd, const std::string &strPeer,
                                const std::string &strPeerIp);

private:
    /**
     * @brief 对端是否落在 TRUSTED_PROXIES 内。
     * @note 这类对端的 TCP 来源是代理本身，真实客户端只能从已校验的 X-Forwarded-For
     *       解析。
     */
    bool isTrustedProxyPeer(const std::string &strPeerIp) const;
    /**
     * @brief 按 strBucketKey 占用一个单 IP 并发连接名额。
     *
     * - 不含代理判断，桶键由调用方决定。
     * - 取得失败表示该键已达 MAX_CONNECTIONS_PER_IP，调用方必须拒绝：非代理在 accept
     *   阶段即关闭连接且不计入 m_i64ActiveConnections；可信代理对端在解析出首个请求的
     *   客户端 IP 后回 429 并关闭。
     * - 被拒的连接不建条目。
     */
    bool acquireIpSlot(const std::string &strBucketKey);
    void releaseIpSlot(const std::string &strBucketKey);

    /** @brief 活动连接注册表条目；注册与停止检查同锁。 */
    struct ActiveConnection {
        Transport *m_pTransport = nullptr;
        bool m_bBusy = false;  // 正在处理请求（含响应发送）；false = 空闲
    };
    bool registerConnection(int hFd, Transport *pTransport);
    /**
     * @brief 移除注册条目、发出收尾通知，再在同一把锁内 close fd。
     *
     * - fd 号的移除与 close 同锁，避免关停线程 shutdown 到已被复用编号的 fd（ABA）；
     *   close 后 Transport 的析构对 -1 为空操作。
     * - 收尾通知分两段：先在锁内移除条目（关停线程此后不会再 shutdown 该 fd），再放锁
     *   调用 Transport::gracefulShutdown（有界，最长 kGracefulShutdownTimeoutMs），最后
     *   重新持锁 releaseFd + close。
     * - 这样既保证调用时仍持有 fd（TLS 需要 SSL 对象与有效 fd），又不会把最长 1 s 的
     *   等待压进关停路径的锁内；中途 fd 未 close，其编号不会被复用，因此不引入 ABA。
     */
    void unregisterConnectionAndClose(int hFd, Transport *pTransport);
    void setConnectionBusy(int hFd, bool bBusy);
    void shutdownIdleConnections();
    void forceShutdownConnections();
    void wakeAcceptLoops();
    void closeListenAndWake();

    Config m_config;
    Router m_router;
    RequestPipeline &m_pPipeline;
    BlobStore *m_pStore = nullptr;
    std::unique_ptr<TlsContext> m_upTls;
    // 监听 fd 只由所有者（start/run）写，连接线程读；用原子避免无同步读写。
    std::atomic<int> m_hListenFd{-1};
    std::atomic<bool> m_bStopping{false};
    std::atomic<int64_t> m_i64ActiveConnections{0};
    // 关停唤醒管道：stop() 写一字节，poll 监听它与监听 fd 的连接线程立即返回。
    int m_arrWakeFd[2] = {-1, -1};
    /**
     * @brief 按桶键统计的并发连接数。
     *
     * - 两种建桶时机：非代理对端在 accept 阶段按对端 IP 占用；可信反向代理对端在解析出
     *   首个请求的客户端 IP 后按该客户端 IP 占用，一条连接只占一次、直到关闭。
     * - 因此代理后不同客户端各占一个桶，不再共用代理那一个桶。
     * - 代理对端在首个请求头到达之前不占桶，只受 CONNECTION_LIMIT 约束（代价见
     *   docs/distributed-operations.md）。
     * - 条目数受全局连接数约束（只有被计数的连接才建条目，拒绝的连接不建），不会随伪造
     *   源地址扫描增长。
     */
    std::mutex m_mtxIpConnections;
    std::map<std::string, int> m_mapIpConnections;
    // 活动连接注册表（见上）。
    std::mutex m_mtxConns;
    std::map<int, ActiveConnection> m_mapConns;
    std::vector<std::thread> m_vThreads;
};

}  // namespace sp
