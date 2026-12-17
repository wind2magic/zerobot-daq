#pragma once

/**
 * @file service.h
 * @brief 应用服务：接入层请求管线、路由表与后台维护循环的宿主。
 *
 * 约束：
 *   - 存储后端只有 distributed 一个实现，业务请求经 EngineGateway 翻译为
 *     StorageEngine 调用。
 *   - 接入层不持有领域服务：认证、并发许可、审计与指标在此收口，业务语义全在引擎内。
 *   - 并发许可超限立即失败（429 concurrency_limit），不排队。
 */

#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "api/gateway.h"
#include "api/web_auth_backend.h"
#include "common/blobstore.h"
#include "common/config.h"
#include "common/jsonutil.h"
#include "http/router.h"
#include "http/server.h"

namespace sp {

/**
 * @brief Linux /proc/stat 聚合 `cpu` 行的前 8 个累计计数器。
 * @note 顺序固定为 user/nice/system/idle/iowait/irq/softirq/steal。guest 与 guest_nice
 *       是 guest 时间的拆分，不重复计入本进程的 busy 口径。
 */
struct HostCpuCounters {
    std::array<uint64_t, 8> m_arrCounters{};
};

/**
 * @brief 从 /proc/stat 文本解析聚合 `cpu` 行。
 * @note 只接受名为 cpu 的聚合行（cpu0 等分核行忽略）。字段少于 8 个、含非十进制或
 *       负值、或整份文本缺少聚合行时返回 false，且不修改 out。
 */
bool parseHostCpuStat(const std::string &strStat, HostCpuCounters &out);

/**
 * @brief 由相邻两次累计样本计算区间 CPU busy 比例。
 * @return 0..1 的 busy 比例（idle 与 iowait 计入分母、不计入 busy）；任一计数器回退、
 *         总增量或 busy 增量溢出、总增量为 0 时返回 NaN（未知），绝不返回 0。
 */
double hostCpuBusyRatio(const HostCpuCounters &prev, const HostCpuCounters &cur);

/**
 * @brief 指标样本新鲜度：首次采样前或超过三倍刷新周期视为过期。
 * @note 与 /metrics 既有的临时指标口径一致；采样时刻晚于当前时刻时按 0 龄处理。
 */
bool metricsSampleFresh(int64_t i64NowMs, int64_t i64SampleMs, int nRefreshSeconds);

/** @brief 计数信号量：超过上限立即失败，不排队。 */
class Semaphore {
public:
    /** @brief 以并发上限构造。 */
    explicit Semaphore(int nLimit);

    /** @brief 尝试占用一个名额；已达上限返回 false。 */
    bool tryAcquire();
    /** @brief 释放一个名额。 */
    void release();
    /** @brief 当前占用数。 */
    int inUse() const;

private:
    mutable std::mutex m_mtxCount;
    int m_nLimit;
    int m_nInUse = 0;
};

/**
 * @brief 应用服务：实现接入层的请求管线。
 * @note 存储后端已收敛为单一 distributed 引擎；认证、并发许可、审计与指标在本层收口。
 */
class ApiService : public RequestPipeline {
public:
    /** @brief 以运行期配置构造。 */
    explicit ApiService(const Config &pConfig);

    /** @brief 构造路由表。 */
    Router buildRouter();

    /**
     * @brief 启动引擎。
     * @param strError 失败时写入原因。
     * @note 启动顺序由 main 控制：目录由引擎自建；实例锁照旧落在 STORAGE_ROOT 下。
     */
    bool startEngine(std::string &strError);
    /** @brief 数据根目录设施。 */
    BlobStore &store() { return m_store; }

    void authenticate(RequestContext &ctxRequest) override;
    /**
     * @brief 取得登录并发许可（§8.4）。
     * @note 必须晚于正文完整读取、早于 Argon2 验证，因此不在 acquirePermit 中提前取得。
     * @throws err::concurrencyLimit（429 concurrency_limit）：超过上限。
     */
    void acquireLoginPermit(RequestContext &ctxRequest);
    void acquirePermit(RequestContext &ctxRequest) override;
    /**
     * @brief 最终响应整理（§3.3）。
     * @note 把认证阶段置位的旧 Token 弃用标记写成 Deprecation/Sunset。
     */
    void finalizeResponse(RequestContext &ctxRequest) override;
    void releasePermit(RequestContext &ctxRequest) override;
    void handle(RequestContext &ctxRequest) override;
    void finish(const RequestContext &ctxRequest, double dSeconds, int nStatus) override;
    /**
     * @brief 认证类审计（§8.5）。
     * @note 不受"必须有项目上下文"限制；只写指纹，不写用户名原文。
     */
    void auditAuth(const RequestContext &ctxRequest, const std::string &strEvent,
                   const std::string &strResult, const Json &jsExtra) const;

    /** @brief 后台维护：过期清理、回收、巡检、快照，由引擎内部完成。 */
    void runMaintenance();
    /** @brief 只执行指定域的维护。 */
    void runMaintenanceDomain(const std::string &strDomain);
    /**
     * @brief 运行时指标刷新，由独立轻量循环按 METRICS_REFRESH_SECONDS 调用。
     * @note 只读采集，与维护循环解耦；apply_lag 等告警依赖它的刷新频率。
     */
    void runMetricsRefresh();
    /** @brief 采样临时目录字节数与磁盘可用率。 */
    void sampleTemporaryMetrics();
    /**
     * @brief readiness 检查：引擎元数据可用性与存储目录。
     * @param strDatabase 元数据侧详情。
     * @param strStorage  存储侧详情。
     */
    bool checkReady(std::string &strDatabase, std::string &strStorage);

private:
    /** @brief 采样 /proc/stat 聚合 CPU 累计计数器，并计算与上次样本的 busy 比例。 */
    void sampleHostCpuMetrics();
    void handleHealthLive(RequestContext &ctxRequest);
    void handleHealthReady(RequestContext &ctxRequest);
    void handleMetrics(RequestContext &ctxRequest);
    /**
     * @brief 业务路由的统一入口：翻译为引擎调用。
     * @note 管线已把 /v1/ 下的业务路由转发给网关，该处理器仅作为路由表的兜底，使路径/参数/
     *       鉴权元数据保持完整。
     */
    void handleBusiness(RequestContext &ctxRequest);
    // ---- 账号登录会话端点（docs/ui-username-password-auth-design.md §4） ----
    void handleAuthLogin(RequestContext &ctxRequest);
    void handleAuthSession(RequestContext &ctxRequest);
    void handleAuthProject(RequestContext &ctxRequest);
    void handleAuthLogout(RequestContext &ctxRequest);

    /**
     * @brief Cookie 会话写请求的 CSRF 校验，常量时间比较。
     * @throws err::csrfFailed（403 csrf_failed）：缺失或不匹配。
     */
    void verifyCsrf(const RequestContext &ctxRequest, const WebSessionInfo &session) const;

    Config m_config;
    // 请求经网关转 StorageEngine；网关同时实现账号会话后端接口。
    std::unique_ptr<EngineGateway> m_upGateway;
    BlobStore m_store;
    std::mutex m_mtxTemporaryMetrics;
    std::optional<uint64_t> m_optTemporaryBytes;
    double m_dDiskAvailableRatio = 0;
    int64_t m_i64TemporarySampleMs = 0;
    // 主机 CPU 样本与 /metrics 缓存：采样在周期任务内完成，抓取只读缓存。
    // 没有相邻样本、样本损坏/回退/溢出或样本过期时，比例为 NaN（未知），不是 0。
    std::optional<HostCpuCounters> m_optPreviousHostCpu;
    double m_dHostCpuBusyRatio = std::numeric_limits<double>::quiet_NaN();
    int64_t m_i64HostCpuSampleMs = 0;
    // 账号会话后端指向网关（唯一实现）。
    WebAuthBackend *m_upWebAuth = nullptr;
    Semaphore m_semUploads;
    Semaphore m_semDownloads;
    // §8.4：登录并发上限（每次登录约占 64 MiB）。
    Semaphore m_semLogins;
};

}  // namespace sp
