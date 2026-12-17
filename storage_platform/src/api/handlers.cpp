/**
 * @file handlers.cpp
 * @brief API 路由表，以及健康与指标端点的处理函数。
 *
 * 约束：
 *   - 路由按"具体段在前"的顺序注册：字面量段必须先于参数段，否则会被吞掉。
 *   - 业务路由一律委托 handleBusiness 翻译为引擎调用；路由元数据是共享契约
 *     （docs/api.md），改动需同步 SDK 与 UI。
 *   - /health/ 下的探针与 /metrics 不要求认证；/metrics 另由 METRICS_TOKEN 或回环来源限制。
 */

#include <arpa/inet.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <optional>
#include <stdexcept>

#include "api/service.h"
#include "common/error.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/netaddr.h"
#include "common/textutil.h"

namespace sp {
namespace {

// 判断对端是否回环来源，用于未配置 METRICS_TOKEN 时的来源限制。
//
// - 只接受 accept() 得到的原始 peer IP。对带端口的展示字符串做前缀判断会把 ::10
//   误认成 ::1，绕过限制。
bool isLoopbackClient(const std::string &strPeerIp) {
    return ipInCidr(strPeerIp, "127.0.0.0/8") || ipInCidr(strPeerIp, "::1/128") ||
           ipInCidr(strPeerIp, "::ffff:127.0.0.0/104");
}

}  // namespace

// 构造完整路由表；顺序即匹配优先级。
Router ApiService::buildRouter() {
    Router router;
    const uint64_t u64PartLimit = m_config.m_u64PartSize;

    // 账号登录会话路由（docs/ui-username-password-auth-design.md §5.3）：
    // 先注册字面量认证路由，再注册 /v1/*，且位于业务认证分支之前。
    router.add({"POST", "/v1/auth/login", {}, false, false, BodyMode::kBuffered, 0,
                "POST /v1/auth/login",
                [this](RequestContext &ctxRequest) { handleAuthLogin(ctxRequest); },
                AuthMode::kAuthLogin});
    router.add({"GET", "/v1/auth/session", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/auth/session",
                [this](RequestContext &ctxRequest) { handleAuthSession(ctxRequest); },
                AuthMode::kSession});
    router.add({"POST", "/v1/auth/project", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/auth/project",
                [this](RequestContext &ctxRequest) { handleAuthProject(ctxRequest); },
                AuthMode::kSessionCsrf});
    router.add({"POST", "/v1/auth/logout", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/auth/logout",
                [this](RequestContext &ctxRequest) { handleAuthLogout(ctxRequest); },
                AuthMode::kSessionCsrf});

    // 在线管理接口：路径前缀 /v1/admin/*，只接受有效管理员用户会话。
    //
    // - AuthMode::kAdminSession 不接受旧项目令牌；Cookie 写请求仍过 CSRF。
    // - 权限初判在认证阶段（非 admin 即 403、无会话即 401），最终裁决在 apply。
    // - 字面量段（tokens/revoke-all）先于 {digest} 注册，避免被参数段吞掉。
    router.add({"GET", "/v1/admin/projects", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/projects",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"POST", "/v1/admin/projects", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/projects",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"GET", "/v1/admin/tokens", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/tokens",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"POST", "/v1/admin/tokens/revoke-all", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/tokens/revoke-all",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"POST", "/v1/admin/tokens", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/tokens",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"DELETE", "/v1/admin/tokens/{digest}", {}, true, false, BodyMode::kNone, 0,
                "DELETE /v1/admin/tokens/{digest}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"GET", "/v1/admin/users", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/users",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"POST", "/v1/admin/users", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/users",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"PATCH", "/v1/admin/users/{id}", {}, true, false, BodyMode::kBuffered, 0,
                "PATCH /v1/admin/users/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"PUT", "/v1/admin/users/{id}/projects/{pid}", {}, true, false, BodyMode::kBuffered,
                0, "PUT /v1/admin/users/{id}/projects/{pid}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"DELETE", "/v1/admin/users/{id}/projects/{pid}", {}, true, false, BodyMode::kNone,
                0, "DELETE /v1/admin/users/{id}/projects/{pid}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"POST", "/v1/admin/users/{id}/revoke-sessions", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/admin/users/{id}/revoke-sessions",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // 复制功能标记（§4「已决」+ §5.3）：查询当前标记状态加三个启用动作。
    //
    // - 全部是字面量路径，无参数段。
    // - 写动作照 §5.9.4 强制 Idempotency-Key，并由 admin_op_id 去重。
    // - 只提供"启用"：撤销标记属回滚流程（§3.1 第 5 条）。
    router.add({"GET", "/v1/admin/features", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/features",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"POST", "/v1/admin/features/safe-blob-gc", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/features/safe-blob-gc",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"POST", "/v1/admin/features/chunkref-index", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/admin/features/chunkref-index",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"POST", "/v1/admin/features/conversion-cancel-resolution", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/admin/features/conversion-cancel-resolution",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // §9 第 8 条：admin_result_v1 复制边界的启用入口，建立"确定性失败也落盘首结果与
    // 审计"的边界。与其它功能标记写端点同构：强制 Idempotency-Key、管理会话鉴权。
    router.add({"POST", "/v1/admin/features/admin-result-v1", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/admin/features/admin-result-v1",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // §6.3：resumable_upload_assembly 复制边界（装配所有权、epoch、租约、总期限）的
    // 启用入口。与其它功能标记写端点同构：强制 Idempotency-Key、管理会话鉴权、只允许启用。
    router.add({"POST", "/v1/admin/features/resumable-upload-assembly", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/admin/features/resumable-upload-assembly",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // §7.1：credential_order_v1（撤销按 Raft 顺序裁决）复制边界的启用入口。与其它
    // 功能标记写端点同构：管理会话鉴权、强制 Idempotency-Key、只允许启用。
    router.add({"POST", "/v1/admin/features/credential-order-v1", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/admin/features/credential-order-v1",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // OpenAI 官方端点配置：管理会话只读/写入。PUT 强制 Idempotency-Key；密钥不进入
    // 请求白名单、命令、存储或查询。
    router.add({"GET", "/v1/admin/ai/openai-config", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/ai/openai-config",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"PUT", "/v1/admin/ai/openai-config", {}, true, false, BodyMode::kBuffered, 0,
                "PUT /v1/admin/ai/openai-config",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // 模型目录查询：请求体含一次性 API Key，必须走 kStreamed + 4 KiB 上限，避免
    // kBuffered 在 BODY_MEMORY_LIMIT 较小时把密钥溢写到临时文件。只读上游，不落盘。
    router.add({"POST", "/v1/admin/ai/openai-models", {}, true, false, BodyMode::kStreamed,
                4096, "POST /v1/admin/ai/openai-models",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // AI 能力开关与 Worker 登记（docs/ai-annotation-qc-design.md §2/§4.1）：
    // - 只接受有效管理员会话；写请求强制 Idempotency-Key。
    // - 字面量集合路由先于 {id} 参数路由注册。
    router.add({"GET", "/v1/admin/features/ai", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/features/ai",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"POST", "/v1/admin/features/ai", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/features/ai",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"GET", "/v1/admin/ai-workers", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/ai-workers",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"POST", "/v1/admin/ai-workers", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/ai-workers",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"GET", "/v1/admin/ai-workers/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/ai-workers/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"PUT", "/v1/admin/ai-workers/{id}", {}, true, false, BodyMode::kBuffered, 0,
                "PUT /v1/admin/ai-workers/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // 生产单项目 AI 激活与专用 Worker 凭据（cv33）。默认无记录=关闭；所有写请求要求
    // 管理员会话与 Idempotency-Key，明文凭据只在签发成功响应出现一次。
    router.add({"GET", "/v1/admin/projects/{id}/ai-activation", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/admin/projects/{id}/ai-activation",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"GET", "/v1/admin/projects/{id}/annotation-labels", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/admin/projects/{id}/annotation-labels",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"PUT", "/v1/admin/projects/{id}/ai-activation", {}, true, false,
                BodyMode::kBuffered, 0, "PUT /v1/admin/projects/{id}/ai-activation",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"POST", "/v1/admin/projects/{id}/ai-activation/disable", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/admin/projects/{id}/ai-activation/disable",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"GET", "/v1/admin/projects/{id}/ai-qc-activation", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/admin/projects/{id}/ai-qc-activation",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"PUT", "/v1/admin/projects/{id}/ai-qc-activation", {}, true, false,
                BodyMode::kBuffered, 0, "PUT /v1/admin/projects/{id}/ai-qc-activation",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"POST", "/v1/admin/projects/{id}/ai-qc-activation/disable", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/admin/projects/{id}/ai-qc-activation/disable",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"GET", "/v1/admin/projects/{id}/qc-worker-readiness", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/admin/projects/{id}/qc-worker-readiness",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"PUT", "/v1/admin/projects/{id}/qc-worker-readiness", {}, true, true,
                BodyMode::kBuffered, 0, "PUT /v1/admin/projects/{id}/qc-worker-readiness",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // 标注工作区换绑不可变 VFR 预览 v2（仅管理端）：与 PUT ai-qc-activation 同一
    // 管理会话语义——只接受有效管理员用户会话、不要求当前项目；Cookie 写请求过 CSRF。
    // 正文是封闭字段集，旧绑定（版本 + 索引 blob）作为 CAS 条件，因此不另设
    // Idempotency-Key：旧绑定一变，重复提交自然得到 409。目标预览只能由服务端按
    // package/version 解析，不接受客户端自选 URL 或任意路由。
    router.add({"POST", "/v1/admin/projects/{id}/annotation-preview-rebind", {}, true, false,
                BodyMode::kBuffered, 0,
                "POST /v1/admin/projects/{id}/annotation-preview-rebind",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"POST", "/v1/admin/ai-workers/{id}/credential", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/admin/ai-workers/{id}/credential",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"POST", "/v1/admin/ai-workers/{id}/credential/revoke", {}, true, false,
                BodyMode::kBuffered, 0,
                "POST /v1/admin/ai-workers/{id}/credential/revoke",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});

    // 主动学习反馈只读检查（docs/active-learning-feedback-intake-contract.md）：
    // - kSession 只接受用户会话；项目取会话当前项目，不接受请求参数覆盖。
    // - 纯 GET：不要求 CSRF/Idempotency-Key，权限初判声明 data.read，引擎只读。
    router.add({"GET", "/v1/active-learning/capability", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/active-learning/capability",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/active-learning/feedback/inspect", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/active-learning/feedback/inspect",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});

    // 主动学习人工工作流（docs/active-learning-workflow-contract.md）：
    // - 写操作：kSession + 写权限 + data.manage；Cookie 会话在接入层过 CSRF，
    //   Idempotency-Key 由网关校验；项目/操作者/时间只取会话，正文不得覆盖。
    // - 读操作：kSession + data.read，无请求体；草稿可见性由引擎按会话身份裁决。
    // - 字面量集合路径先于含参路径注册；plan 路径参数统一命名 plan_id。
    router.add({"POST", "/v1/active-learning/feedback", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/active-learning/feedback",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"GET", "/v1/active-learning/feedback", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/active-learning/feedback",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/active-learning/inventories", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/active-learning/inventories",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"GET", "/v1/active-learning/inventories", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/active-learning/inventories",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/active-learning/recollection-preview", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/active-learning/recollection-preview",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/active-learning/plans", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/active-learning/plans",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"GET", "/v1/active-learning/plans", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/active-learning/plans",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    // 导出是字面量后缀，先于 /plans/{plan_id} 注册（与 lineage 导出同一约定）。
    router.add({"GET", "/v1/active-learning/plans/{plan_id}/export", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/active-learning/plans/{plan_id}/export",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/active-learning/plans/{plan_id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/active-learning/plans/{plan_id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/active-learning/plans/{plan_id}/revisions", {}, true, true,
                BodyMode::kBuffered, 0, "POST /v1/active-learning/plans/{plan_id}/revisions",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/active-learning/plans/{plan_id}/confirm", {}, true, true,
                BodyMode::kBuffered, 0, "POST /v1/active-learning/plans/{plan_id}/confirm",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/active-learning/plans/{plan_id}/cancel", {}, true, true,
                BodyMode::kBuffered, 0, "POST /v1/active-learning/plans/{plan_id}/cancel",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/active-learning/plans/{plan_id}/records", {}, true, true,
                BodyMode::kBuffered, 0, "POST /v1/active-learning/plans/{plan_id}/records",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});

    // 采集任务：读写均要求已选择项目的用户会话；字面量 capability 先于 {id}。
    const auto fnCollection = [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); };
    router.add({"GET", "/v1/collection-tasks/capability", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/collection-tasks/capability", fnCollection, AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/collection-tasks", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/collection-tasks", fnCollection, AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/collection-tasks/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/collection-tasks/{id}", fnCollection, AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/collection-tasks/{id}/revisions", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/collection-tasks/{id}/revisions",
                fnCollection, AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/collection-tasks/{id}/closures/{closure_id}/export", {}, true,
                false, BodyMode::kNone, 0,
                "GET /v1/collection-tasks/{id}/closures/{closure_id}/export",
                fnCollection, AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/collection-tasks/{id}/observation/export", {}, true,
                false, BodyMode::kNone, 0,
                "GET /v1/collection-tasks/{id}/observation/export",
                fnCollection, AuthMode::kSession, "data.read"});
    router.add({"GET",
                "/v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback/template",
                {}, true, false, BodyMode::kNone, 0,
                "GET /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback/template",
                fnCollection, AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback",
                {}, true, false, BodyMode::kNone, 0,
                "GET /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback",
                fnCollection, AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback",
                {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"GET", "/v1/collection-tasks/{id}/assignment-differences", {}, true,
                false, BodyMode::kNone, 0,
                "GET /v1/collection-tasks/{id}/assignment-differences",
                fnCollection, AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/collection-tasks/{id}/assignment-differences", {}, true,
                true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/assignment-differences",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/attribution-corrections", {}, true,
                true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/attribution-corrections",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks", fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/confirm", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/confirm", fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/orders", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/orders", fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"GET", "/v1/collection-tasks/{id}/orders/{order_id}/revisions", {}, true, false,
                BodyMode::kNone, 0,
                "GET /v1/collection-tasks/{id}/orders/{order_id}/revisions",
                fnCollection, AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/collection-tasks/{id}/orders/{order_id}/revisions", {}, true, true,
                BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/orders/{order_id}/revisions",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/orders/{order_id}/cancel-request", {}, true,
                true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/orders/{order_id}/cancel-request",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/orders/{order_id}/cancel-confirm", {}, true,
                true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/orders/{order_id}/cancel-confirm",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/episodes", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/episodes", fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/refresh", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/refresh", fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/dispositions", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/dispositions", fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/close", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/close", fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/reopen", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/reopen", fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/pending-acceptance", {}, true, true,
                BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/pending-acceptance",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/resume", {}, true, true,
                BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/resume",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/cancel", {}, true, true,
                BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/cancel",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/revisions", {}, true, true,
                BodyMode::kBuffered, 0, "POST /v1/collection-tasks/{id}/revisions",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/revisions/{revision}/activate", {}, true,
                true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/revisions/{revision}/activate",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/collection-tasks/{id}/revisions/{revision}/discard", {}, true,
                true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/revisions/{revision}/discard",
                fnCollection, AuthMode::kSession, "data.manage"});
    router.add({"GET", "/v1/collection-tasks/{id}/handovers", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/collection-tasks/{id}/handovers",
                fnCollection, AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/collection-tasks/{id}/returns", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/collection-tasks/{id}/returns",
                fnCollection, AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/collection-tasks/{id}/handovers/{transfer_id}", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/collection-tasks/{id}/handovers/{transfer_id}",
                fnCollection, AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/collection-tasks/{id}/handovers", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/handovers", fnCollection,
                AuthMode::kSession, "data.manage"});
    router.add({"GET", "/v1/collection-tasks/{id}/returns/{transfer_id}", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/collection-tasks/{id}/returns/{transfer_id}",
                fnCollection, AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/collection-tasks/{id}/returns", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/collection-tasks/{id}/returns", fnCollection,
                AuthMode::kSession, "data.manage"});

    // 数据血缘 HTTP 契约（docs/data-lineage-design.md §11.1）。
    //
    // - 全部要求用户会话；读端点只读，管理动作要求 data.manage，开关/重建用管理员会话
    //   （kAdminSession 不接受旧项目令牌，Cookie 写请求仍过 CSRF）。
    // - trace/impact 是 POST 但只要求读权限；§9.3 另要求 Idempotency-Key。
    // - 字面量段（parsers/imports/trace/impact/conflicts/backfills）先于参数段注册。
    router.add({"GET", "/v1/lineage/capability", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/capability",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/lineage/parsers", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/parsers",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    // 采集任务只读追溯：沿用 lineage 只读权限，但由采集任务引擎读取/校验。
    router.add({"GET", "/v1/lineage/collection-trace", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/collection-trace",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/lineage/imports", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/lineage/imports",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"GET", "/v1/lineage/imports", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/imports",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/lineage/imports/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/imports/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/lineage/imports/{id}/items", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/imports/{id}/items",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/lineage/imports/{id}/cancel", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/lineage/imports/{id}/cancel",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/lineage/imports/{id}/retry", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/lineage/imports/{id}/retry",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/lineage/trace", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/lineage/trace",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/lineage/impact", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/lineage/impact",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    // 导出是字面量后缀，先于 /queries/{id} 注册。
    router.add({"GET", "/v1/lineage/queries/{id}/export", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/queries/{id}/export",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/lineage/queries/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/queries/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/lineage/queries/{id}/purge", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/lineage/queries/{id}/purge",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"GET", "/v1/lineage/evidence/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/evidence/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/lineage/conflicts", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/conflicts",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"GET", "/v1/lineage/conflicts/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/conflicts/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    router.add({"POST", "/v1/lineage/conflicts/{id}/resolve", {}, true, true,
                BodyMode::kBuffered, 0, "POST /v1/lineage/conflicts/{id}/resolve",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"POST", "/v1/lineage/backfills", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/lineage/backfills",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"GET", "/v1/lineage/backfills/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/lineage/backfills/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    // 管理端开关与索引重建（§11.1）：kAdminSession 只接受有效管理员会话；Cookie 写请求
    // 仍过 CSRF，最终权限裁决在 apply。
    router.add({"POST", "/v1/admin/features/lineage", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/features/lineage",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // CV47 Phase A：固定 report Blob gate 激活；管理员会话 + Idempotency-Key，最终 CAS/
    // 幂等/审计在 apply 内完成。没有通用功能名或 forward 字段。
    router.add({"POST", "/v1/admin/lineage/report-blob-gate/enable", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/admin/lineage/report-blob-gate/enable",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // CV47 Phase B：独立 report Blob retire gate；同 AdminSession/CSRF/Idempotency-Key，
    // 最终 gate/CAS/幂等/审计在 apply 内完成。固定路径，不接受通用功能名/forward。
    router.add({"POST", "/v1/admin/lineage/report-blob-retire-gate/enable", {}, true, false,
                BodyMode::kBuffered, 0,
                "POST /v1/admin/lineage/report-blob-retire-gate/enable",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"POST", "/v1/admin/lineage/rebuilds", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/lineage/rebuilds",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"GET", "/v1/admin/lineage/rebuilds/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/lineage/rebuilds/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // AI 能力仅报告任务执行未启用；不是 readiness/probe，也不暴露配置或密钥。
    router.add({"GET", "/v1/ai/capability", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/ai/capability",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    // AI 专用执行身份：领取与单次 begin-call；生产默认因无登记/闸门关闭而 501。
    router.add({"POST", "/v1/ai-tasks/{id}/claim", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/ai-tasks/{id}/claim",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "engine"});
    router.add({"POST", "/v1/ai-tasks/{id}/windows/{window}/begin-call", {}, true, true,
                BodyMode::kBuffered, 0,
                "POST /v1/ai-tasks/{id}/windows/{window}/begin-call",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "engine"});
    router.add({"POST", "/v1/ai-tasks/{id}/windows/{window}/result", {}, true, true,
                BodyMode::kBuffered, 0,
                "POST /v1/ai-tasks/{id}/windows/{window}/result",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "engine"});
    // 字面量优先于 /{id}：专用 Worker 只取经过项目/激活校验的下一项任务 ID。
    router.add({"GET", "/v1/ai-tasks/next-qc", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/ai-tasks/next-qc",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "engine"});
    // AI 任务读取：项目内只读摘要，不返回 digest/secret；跨项目与不存在统一 404。
    router.add({"GET", "/v1/ai-tasks/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/ai-tasks/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    // AI 成功结果：项目内只读规范化结果与稳定投影；不返回原始请求/模型正文。
    router.add({"GET", "/v1/ai-tasks/{id}/result", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/ai-tasks/{id}/result",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.read"});
    // 外部创建仍 fail-closed：媒体/证据准入与运行时批准未完成前不开放写入。
    router.add({"POST", "/v1/ai-tasks", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/ai-tasks",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "engine"});
    router.add({"GET", "/v1/quality/capability", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/quality/capability", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession});
    router.add({"POST", "/v1/quality/worker-heartbeat", {}, true, true,
                BodyMode::kBuffered, kQcWorkerHeartbeatMaxBodyBytes,
                "POST /v1/quality/worker-heartbeat",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "engine", true});
    router.add({"GET", "/v1/quality/episodes", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/quality/episodes", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession});
    router.add({"GET", "/v1/quality/packages/{id}/episodes/{episode}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/quality/packages/{id}/episodes/{episode}", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession});
    router.add({"GET", "/v1/quality/packages/{id}/episodes/{episode}/history", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/quality/packages/{id}/episodes/{episode}/history", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession});
    router.add({"GET", "/v1/quality/packages/{id}/episodes/{episode}/issues", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/quality/packages/{id}/episodes/{episode}/issues", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession});
    router.add({"POST", "/v1/quality/packages/{id}/episodes/{episode}/actions/{action}", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/quality/packages/{id}/episodes/{episode}/actions/{action}", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "engine"});
    router.add({"GET", "/v1/training/episodes", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/training/episodes", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession});
    router.add({"GET", "/v1/training/snapshots", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/training/snapshots", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession});
    router.add({"POST", "/v1/training/snapshots", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/training/snapshots", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "engine"});
    router.add({"GET", "/v1/training/snapshots/{id}/export", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/training/snapshots/{id}/export", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kSession});
    router.add({"GET", "/v1/training/snapshots/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/training/snapshots/{id}", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession});
    router.add({"POST", "/v1/training/snapshots/{id}/{action}", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/training/snapshots/{id}/{action}", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "engine"});
    router.add({"GET", "/v1/admin/users/{id}/projects", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/users/{id}/projects", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"POST", "/v1/admin/features/quality-workflow", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/features/quality-workflow", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"POST", "/v1/admin/quality/backfill", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/quality/backfill", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"POST", "/v1/admin/quality/config", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/quality/config", [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    // 不可变项目质量配置与项目激活（§4.1）：字面量路径先于参数段注册。
    //
    // - 写操作强制 Idempotency-Key；读操作只要求管理员会话与当前项目上下文。
    // - GET /project-configs 是列表字面量，必须先于 /project-configs/{config_id} 注册。
    router.add({"POST", "/v1/admin/quality/project-configs", {}, true, false,
                BodyMode::kBuffered, 0, "POST /v1/admin/quality/project-configs",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"GET", "/v1/admin/quality/project-configs", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/quality/project-configs",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"GET", "/v1/admin/quality/project-configs/{config_id}", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/admin/quality/project-configs/{config_id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});
    router.add({"POST", "/v1/admin/quality/activation", {}, true, false, BodyMode::kBuffered, 0,
                "POST /v1/admin/quality/activation",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession, "admin"});
    router.add({"GET", "/v1/admin/quality/activation", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/admin/quality/activation",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kAdminSession});

    // 业务路由：路径、参数、body 模式与鉴权元数据是共享契约（docs/api.md）；
    // 处理全部委托给 handleBusiness（翻译为引擎调用，见 service.cpp）。
    router.add({"POST", "/v1/uploads", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/uploads",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"GET", "/v1/uploads/options", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/uploads/options",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    // 列表是字面量路径，必须先于 /v1/uploads/{id} 注册；段数不同本不冲突，顺序仍按
    // "具体在前"的约定。
    router.add({"GET", "/v1/uploads", {}, true, true, BodyMode::kNone, 0,
                "GET /v1/uploads",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"DELETE", "/v1/uploads/{id}", {}, true, true, BodyMode::kNone, 0,
                "DELETE /v1/uploads/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"GET", "/v1/uploads/{id}", {}, true, true, BodyMode::kNone, 0,
                "GET /v1/uploads/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"PUT", "/v1/uploads/{id}/parts/{number}", {}, true, true, BodyMode::kStreamed,
                u64PartLimit, "PUT /v1/uploads/{id}/parts/{number}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"POST", "/v1/uploads/{id}/complete", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/uploads/{id}/complete",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});

    router.add({"HEAD", "/v1/blobs/{id}", {}, true, false, BodyMode::kNone, 0,
                "HEAD /v1/blobs/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"GET", "/v1/blobs/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/blobs/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});

    router.add({"POST", "/v1/packages", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/packages",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"POST", "/v1/packages/{id}/versions", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/packages/{id}/versions",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"PUT", "/v1/packages/{id}/versions/{version}/manifest", {}, true, true,
                BodyMode::kBuffered, 0, "PUT /v1/packages/{id}/versions/{version}/manifest",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"POST", "/v1/packages/{id}/versions/{version}/publish", {}, true, true,
                BodyMode::kBuffered, 0, "POST /v1/packages/{id}/versions/{version}/publish",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    // 线上反馈 FULL raw 的复制预留/旧包接管（cv=25）。业务写权限沿用 data.manage，
    // 与上传/发布一致；服务端在 apply 内裁决索引与包/版本，不信任请求里的状态提示。
    router.add({"POST", "/v1/feedback/episodes/reserve", {}, true, true,
                BodyMode::kBuffered, 0, "POST /v1/feedback/episodes/reserve",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); },
                AuthMode::kSession, "data.manage"});
    router.add({"GET", "/v1/packages", {}, true, false, BodyMode::kNone, 0, "GET /v1/packages",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"GET", "/v1/summary", {}, true, false, BodyMode::kNone, 0, "GET /v1/summary",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"GET", "/v1/packages/{id}/versions", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/packages/{id}/versions",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"GET", "/v1/packages/{id}/versions/{version}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/packages/{id}/versions/{version}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"DELETE", "/v1/packages/{id}/versions/{version}", {}, true, true, BodyMode::kNone,
                0, "DELETE /v1/packages/{id}/versions/{version}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});

    // 转换任务（SP-CLIENT-ARCH-001 §4.2）。claim 是字面量段，必须先于 {id} 注册。
    router.add({"POST", "/v1/conversions/claim", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/conversions/claim",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "data.convert"});
    router.add({"POST", "/v1/conversions", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/conversions",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "data.convert"});
    router.add({"GET", "/v1/conversions", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/conversions",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"GET", "/v1/conversions/{id}", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/conversions/{id}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"POST", "/v1/conversions/{id}/cancel", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/conversions/{id}/cancel",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "data.convert"});
    router.add({"POST", "/v1/conversions/{id}/heartbeat", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/conversions/{id}/heartbeat",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "data.convert"});
    router.add({"POST", "/v1/conversions/{id}/complete", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/conversions/{id}/complete",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "data.convert"});
    router.add({"POST", "/v1/conversions/{id}/fail", {}, true, true, BodyMode::kBuffered, 0,
                "POST /v1/conversions/{id}/fail",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "data.convert"});
    router.add({"GET", "/v1/packages/{id}/versions/{version}/annotation", {}, true, false,
                BodyMode::kNone, 0, "GET /v1/packages/{id}/versions/{version}/annotation",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    // 时间标注（docs/lerobot-annotation-design.md §5）。字面量标签路径先于 {id} 注册。
    router.add({"GET", "/v1/packages/{id}/versions/{version}/annotation/preview", {},
                true, false, BodyMode::kNone, 0,
                "GET /v1/packages/{id}/versions/{version}/annotation/preview",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"GET",
                "/v1/packages/{id}/versions/{version}/annotation/episodes/{episode}/preview",
                {}, true, false, BodyMode::kNone, 0,
                "GET /v1/packages/{id}/versions/{version}/annotation/episodes/{episode}/preview",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"GET", "/v1/annotation-labels", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/annotation-labels",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"PUT", "/v1/annotation-labels", {}, true, true, BodyMode::kBuffered, 0,
                "PUT /v1/annotation-labels",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "annotation.edit"});
    router.add({"POST", "/v1/packages/{id}/versions/{version}/annotation/prepare", {}, true, true,
                BodyMode::kBuffered, 0,
                "POST /v1/packages/{id}/versions/{version}/annotation/prepare",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "annotation.edit"});
    router.add({"GET", "/v1/packages/{id}/versions/{version}/annotation/episodes/{episode}", {},
                true, false, BodyMode::kNone, 0,
                "GET /v1/packages/{id}/versions/{version}/annotation/episodes/{episode}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"POST", "/v1/packages/{id}/annotation/episodes/{episode}/claim", {}, true, true,
                BodyMode::kBuffered, 0,
                "POST /v1/packages/{id}/annotation/episodes/{episode}/claim",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "annotation.edit"});
    router.add({"POST", "/v1/packages/{id}/annotation/episodes/{episode}/claim/renew", {}, true,
                true, BodyMode::kBuffered, 0,
                "POST /v1/packages/{id}/annotation/episodes/{episode}/claim/renew",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "annotation.lease"});
    router.add({"DELETE", "/v1/packages/{id}/annotation/episodes/{episode}/claim", {}, true, true,
                BodyMode::kBuffered, 0,
                "DELETE /v1/packages/{id}/annotation/episodes/{episode}/claim",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "annotation.lease"});
    router.add({"PUT", "/v1/packages/{id}/annotation/episodes/{episode}/draft", {}, true, true,
                BodyMode::kBuffered, 0,
                "PUT /v1/packages/{id}/annotation/episodes/{episode}/draft",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "annotation.edit"});
    router.add({"POST", "/v1/packages/{id}/annotation/episodes/{episode}/ai-import", {}, true,
                true, BodyMode::kBuffered, 0,
                "POST /v1/packages/{id}/annotation/episodes/{episode}/ai-import",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "annotation.edit"});
    router.add({"POST", "/v1/packages/{id}/annotation/episodes/{episode}/submit", {}, true, true,
                BodyMode::kBuffered, 0,
                "POST /v1/packages/{id}/annotation/episodes/{episode}/submit",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "annotation.edit"});
    router.add({"POST", "/v1/packages/{id}/annotation/episodes/{episode}/reviews", {}, true, true,
                BodyMode::kBuffered, 0,
                "POST /v1/packages/{id}/annotation/episodes/{episode}/reviews",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }, AuthMode::kLegacyOrSession, "quality.review"});
    router.add({"GET", "/v1/packages/{id}/annotation/episodes/{episode}/reviews", {}, true, false,
                BodyMode::kNone, 0,
                "GET /v1/packages/{id}/annotation/episodes/{episode}/reviews",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"GET", "/v1/packages/{id}/annotation/episodes", {}, true, false, BodyMode::kNone, 0,
                "GET /v1/packages/{id}/annotation/episodes",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    // 媒体接口（§5）：HEAD 与 GET 同路由，无正文参数。
    router.add({"HEAD", "/v1/annotation-previews/{preview}/versions/{version}/episodes/{episode}/cameras/{camera}",
                {}, true, false, BodyMode::kNone, 0,
                "HEAD /v1/annotation-previews/{preview}/versions/{version}/episodes/{episode}/cameras/{camera}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});
    router.add({"GET", "/v1/annotation-previews/{preview}/versions/{version}/episodes/{episode}/cameras/{camera}",
                {}, true, false, BodyMode::kNone, 0,
                "GET /v1/annotation-previews/{preview}/versions/{version}/episodes/{episode}/cameras/{camera}",
                [this](RequestContext &ctxRequest) { handleBusiness(ctxRequest); }});

    router.add({"GET", "/health/live", {}, false, false, BodyMode::kNone, 0, "GET /health/live",
                [this](RequestContext &ctxRequest) { handleHealthLive(ctxRequest); }});
    router.add({"GET", "/health/ready", {}, false, false, BodyMode::kNone, 0, "GET /health/ready",
                [this](RequestContext &ctxRequest) { handleHealthReady(ctxRequest); }});
    router.add({"GET", "/metrics", {}, false, false, BodyMode::kNone, 0, "GET /metrics",
                [this](RequestContext &ctxRequest) { handleMetrics(ctxRequest); }});
    return router;
}

void ApiService::handleHealthLive(RequestContext &ctxRequest) {
    // 存活探针：只要进程能处理请求即返回 200，不查引擎与磁盘。
    ctxRequest.m_resResponse = Response::json(200, {{"status", "ok"}});
}

// 就绪探针：引擎与存储判定都通过才返回 200，否则 503 并带明细。
//
// - disk_free_ratio 只是运维读数，采样失败记为 null，不影响就绪结论。
void ApiService::handleHealthReady(RequestContext &ctxRequest) {
    std::string strDatabase;
    std::string strStorage;
    const bool bReady = checkReady(strDatabase, strStorage);
    // 容量是运维读数的一部分；采样失败不能把整个 readiness 打成 503。
    Json jsDiskRatio = nullptr;
    try {
        jsDiskRatio = m_store.freeRatio();
    } catch (const std::exception &) {
        jsDiskRatio = nullptr;
    }
    ctxRequest.m_resResponse =
        Response::json(bReady ? 200 : 503,
                       {{"status", bReady ? "ok" : "unavailable"},
                        {"database", strDatabase == "ok"},
                        {"storage", strStorage == "ok"},
                        {"database_detail", strDatabase},
                        {"storage_detail", strStorage},
                        {"disk_free_ratio", jsDiskRatio}});
}

// 监控端点不走项目令牌权限：限运维网络访问，或使用独立 METRICS_TOKEN。
void ApiService::handleMetrics(RequestContext &ctxRequest) {
    if (!m_config.m_strMetricsToken.empty()) {
        const std::string strAuthorization =
            ctxRequest.m_request.headerOr("authorization", std::string());
        // 常量时间比较（与 CSRF 校验一致）：避免按字节短路比较泄露令牌前缀。
        if (!constantTimeEquals(strAuthorization, "Bearer " + m_config.m_strMetricsToken)) {
            throw err::unauthorized("监控端点需要运维令牌");
        }
    } else if (!isLoopbackClient(ctxRequest.m_strPeerIp)) {
        throw err::forbidden("监控端点仅允许回环来源访问");
    }

    // 采样在独立周期任务内进行；抓取线程只复制缓存，不扫描临时目录或数据库。
    {
        std::lock_guard<std::mutex> lkMetrics(m_mtxTemporaryMetrics);
        const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const int64_t i64Age = m_i64TemporarySampleMs == 0 ? -1 : std::max<int64_t>(0, i64Now - m_i64TemporarySampleMs);
        const bool bFresh = metricsSampleFresh(i64Now, m_i64TemporarySampleMs,
                                               m_config.m_nMetricsRefreshSeconds);
        Metrics::instance().setGaugeDouble("sp_disk_available_ratio",
            bFresh ? m_dDiskAvailableRatio : std::numeric_limits<double>::quiet_NaN());
        // 主机 CPU busy 比例：与临时指标同一新鲜度口径；未知/过期时渲染 NaN，绝不报 0。
        const bool bCpuFresh = metricsSampleFresh(i64Now, m_i64HostCpuSampleMs,
                                                  m_config.m_nMetricsRefreshSeconds);
        Metrics::instance().setGaugeDouble("sp_host_cpu_busy_ratio",
            bCpuFresh ? m_dHostCpuBusyRatio : std::numeric_limits<double>::quiet_NaN());
        if (bFresh && m_optTemporaryBytes.has_value()) {
            Metrics::instance().setGauge("sp_tmp_bytes", static_cast<int64_t>(*m_optTemporaryBytes));
        } else {
            Metrics::instance().setGaugeDouble("sp_tmp_bytes", std::numeric_limits<double>::quiet_NaN());
        }
        Metrics::instance().setGauge("sp_temporary_metrics_sample_age_ms", i64Age);
        Metrics::instance().setGauge("sp_temporary_metrics_sample_valid",
            bFresh && m_optTemporaryBytes.has_value() ? 1 : 0);
    }
    Metrics::instance().setGauge("sp_failpoints_enabled", failpointEnabled() ? 1 : 0);

    Response resOut;
    resOut.m_nStatus = 200;
    resOut.m_strBody = Metrics::instance().render();
    resOut.setHeader("Content-Type", "text/plain; version=0.0.4; charset=utf-8");
    ctxRequest.m_resResponse = std::move(resOut);
}

void ApiService::handleBusiness(RequestContext &ctxRequest) {
    // 唯一存储后端的业务路径：翻译为引擎调用并由网关写回响应。
    m_upGateway->handle(ctxRequest);
}

}  // namespace sp
