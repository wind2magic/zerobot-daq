#pragma once

/**
 * @file gateway.h
 * @brief 把 HTTP 请求翻译成 StorageEngine 调用，并把 EngineResult 映射回 Response。
 *
 * 约束：
 *   - 网关只做协议翻译：解析路径/查询/请求体、调用引擎、映射状态码与响应头。
 *   - 不读元数据表、不拼本地路径，这些都在引擎内。
 *   - 兼容层的对外契约见 docs/store-design.md §7。
 */

#include <memory>
#include <optional>
#include <string>

#include "api/web_auth_backend.h"
#include "common/config.h"
#include "engine/storage_engine.h"
#include "http/context.h"

namespace sp {

/**
 * @brief 管理端点权限初判：无副作用的纯判据，仅依赖已解析的请求上下文。
 *
 * - 没有有效用户会话（含旧项目令牌）→ 401 unauthorized。
 * - 会话已建立但不是管理员 → 403 forbidden。
 *
 * @note 这是初判。最终裁决在 Raft apply 的 verifyAdminOperator（复核当前管理员身份、
 *       未禁用与会话有效性），覆盖"检查后被禁用/撤销"的竞态。
 */
void requireAdminSession(const RequestContext &ctxRequest);

/**
 * @brief 引擎业务失败码：本节点已被移出集群投票集。
 *
 * 引擎在 ready()/commit() 上给出该码，各写方法包成 EngineResult 时的状态取决于调用
 * 位置；对外契约必须统一为 HTTP 503 与下面的固定正文（docs/api.md「被移除节点」），
 * 客户端据此判定终态（重试无意义，需运维处理）。
 */
inline constexpr const char *kNodeNotMemberCode = "node_not_member";
inline constexpr const char *kNodeNotMemberMessage = "本节点已被移出集群成员，不再接受该请求";

/**
 * @brief 把 EngineResult 规范化为对外契约。
 *
 * - 错误体 code 为 node_not_member 时，状态改写为 503、正文改写为上面的固定形状。
 * - 其它错误（含 409/507/503 的其它码）原样返回，既有映射不随之改动。
 * - 网关的响应与异常两条出口都经过这里。
 */
engine::EngineResult normalizeEngineFailure(const engine::EngineResult &result);

/**
 * @brief 引擎网关，同时实现 WebAuthBackend。
 * @note distributed 后端的账号会话由引擎 web* 方法提供，网关把 EngineResult JSON 翻译为
 *       本接口的结构化结果，使 API 层对后端无差异
 *       （docs/ui-username-password-auth-design.md §5.2）。
 */
class EngineGateway : public WebAuthBackend {
public:
    explicit EngineGateway(const Config &pConfig);
    ~EngineGateway();

    bool start();
    void stop();
    /** @brief 就绪检查；不可用时 strDetail 给出原因。 */
    bool ready(std::string &strDetail);
    /**
     * @brief 引擎侧 staging 普通文件字节总量。
     * @return 采集失败或字段缺失返回 nullopt，调用方据此输出 NaN 而不是旧值或 0。
     * @note 只读引擎后台缓存；样本时间由运行时指标暴露。
     */
    std::optional<uint64_t> stagingBytes();

    /** @brief 路由分发：按 m_strRouteName 调用对应引擎方法并填充响应。 */
    void handle(RequestContext &ctxRequest);
    /**
     * @brief 鉴权：会话或旧令牌 → 审计上下文（项目、写权限、指纹）。
     * @param bRequireWrite 为 true 时要求写权限。
     */
    void authenticate(RequestContext &ctxRequest, bool bRequireWrite);
    /** @brief 本节点是否仍是集群投票成员；写请求的终态拒绝据此判定（见 authenticate）。 */
    bool isClusterVoter() const;

    // ---- WebAuthBackend ----
    WebAuthLogin login(const std::string &strUsername, const std::string &strPassword,
                       const std::string &strClient, const std::string &strClientIp) override;
    std::optional<WebSessionInfo> resolveSession(const std::string &strSessionPlaintext,
                                                  const std::string &strProjectId = "",
                                                  bool bTouch = true) override;
    void touchSession(const std::string &strSessionPlaintext) override;
    void renewCsrf(const WebSessionInfo &session, const std::string &strNewCsrfPlain) override;
    Json selectProject(const WebSessionInfo &session, const std::string &strProjectId) override;
    void logout(const std::string &strSessionDigest) override;
    bool authReady(std::string &strDetail) override;
    Json projectsForSession(const WebSessionInfo &session) override;

    /** @brief 运维维护，由后台维护线程调用。 */
    void runMaintenance();
    /** @brief 只执行指定域的维护。 */
    void runMaintenanceDomain(const std::string &strDomain);
    /**
     * @brief 刷新运行时指标，由独立轻量循环调用。
     *
     * - 只采 collectMetrics 并翻译成 gauge，不做任何写或清理动作。
     * - 与 300s 维护循环解耦：apply_lag/term 这类 gauge 的刷新频率必须远高于维护周期，
     *   否则告警的 for: 窗口没有意义。
     */
    void refreshRuntimeMetrics();

public:
    /**
     * @brief 注入已构造的引擎实例，便于可测性构造。
     *
     * - 不经工厂装配真实 DistributedEngine（后者会打开 RocksDB 并启动 Raft）。
     * - 公开构造的行为与 HTTP 契约完全不变，只是多一条注入路径，让单测能用 Fake 引擎
     *   驱动纯协议翻译逻辑（respond / authenticate / handle / WebAuthBackend），无需
     *   存储后端、网络或磁盘。
     */
    EngineGateway(const Config &pConfig, std::unique_ptr<engine::StorageEngine> upEngine);

private:
    void dispatch(RequestContext &ctxRequest);
    /**
     * @brief 管理端点分发（§5.9.3）。
     *
     * 路径前缀 /v1/admin/ 下：只做协议翻译，从受信入口构造操作者/会话/来源，再调用
     * StorageEngine 的 admin* 方法。
     * @return true 表示已处理。
     */
    bool handleAdmin(RequestContext &ctxRequest);
    bool handleQcWorkerReadiness(RequestContext &ctxRequest);
    /** @brief 按资源分组的协议翻译；返回 true 表示该组已处理（handle() 只做分派）。 */
    bool handleUploads(RequestContext &ctxRequest);
    bool handleBlobs(RequestContext &ctxRequest);
    bool handlePackages(RequestContext &ctxRequest);
    bool handleConversions(RequestContext &ctxRequest);
    bool handleAnnotations(RequestContext &ctxRequest);
    bool handleWorkflow(RequestContext &ctxRequest);
    /**
     * @brief 主动学习入口：只读能力/检查（docs/active-learning-feedback-intake-contract.md）
     *        与人工工作流（docs/active-learning-workflow-contract.md）。
     *
     * - 项目取认证上下文；会话必须带 data.read（读）或 data.manage + 写权限（写）；
     *   无当前项目返回 403 project_required。
     * - 检查端点严格校验查询参数白名单/缺失/重复，路径安全与格式复核交给引擎。
     * - 工作流写操作要求 Idempotency-Key、严格 JSON 对象正文，并把路径 plan_id 注入
     *   固定操作名对应的输入；查询串只允许该读操作声明的 limit/cursor/revision。
     * - 读端点不要求 CSRF/Idempotency-Key，不产生登记、修订或执行副作用。
     */
    bool handleActiveLearning(RequestContext &ctxRequest);
    bool handleCollectionTasks(RequestContext &ctxRequest);
    /**
     * @brief 血缘入口（§11.1）：能力/解析器、导入任务、trace/impact 报告、证据/矛盾、
     *        补登记，以及管理端的开关与索引重建。
     *
     * - 读端点只要求 data.read；管理动作由路由声明 data.manage；开关/重建用管理员会话。
     * - 项目一律取认证上下文，导入/查询请求体不接受 project_id（管理端 rebuild_create 例外）。
     */
    bool handleLineage(RequestContext &ctxRequest);
    bool handleAi(RequestContext &ctxRequest);
    /**
     * @brief 在线管理信封的公共输入。
     *
     * 受信入口从已解析会话构造操作者与会话摘要，并按（作用域, 幂等键）确定性派生
     * admin_op_id。缺少 Idempotency-Key 抛 400。
     */
    struct AdminRequestContext {
        std::string m_strOperatorUserId;
        std::string m_strSessionDigest;
        std::string m_strAdminOpId;
        std::string m_strIdempotencyKey;
    };
    AdminRequestContext adminContext(const RequestContext &ctxRequest,
                                     const std::string &strResource) const;
    /** @brief EngineResult -> Response；错误响应包装为既有的错误 JSON 结构。 */
    void respond(RequestContext &ctxRequest, const engine::EngineResult &result);
    /** @brief 读取路径参数。 */
    std::string pathParam(const RequestContext &ctxRequest, const std::string &strKey) const;
    /** @brief 读取路径参数并转为 int。 */
    int pathInt(const RequestContext &ctxRequest, const std::string &strKey) const;
    /** @brief 解析路径中的非负整数（episode 序号等，允许 0）。 */
    uint64_t requireUint64Path(const RequestContext &ctxRequest, const std::string &strKey,
                               const std::string &strWhat) const;
    /** @brief 读取请求体原文。 */
    std::string bodyString(const RequestContext &ctxRequest) const;
    /** @brief EngineResult 非 200 时抛出对应 Error，供 WebAuthBackend 复用。 */
    static void throwIfError(const engine::EngineResult &result);

    Config m_config;
    std::unique_ptr<engine::StorageEngine> m_upEngine;
};

}  // namespace sp
