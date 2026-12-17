#pragma once

/**
 * @file router.h
 * @brief 路由表：方法/路径匹配、认证类别与写权限声明。
 *
 * 约束：
 *   - 认证类别与写权限由注册处显式声明，网关不按路径子串猜测。
 *   - 写路由的初判权限只是快路径，apply 侧仍复检。
 *   - 认证类别定义见 docs/ui-username-password-auth-design.md §5.3。
 */

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "http/context.h"

namespace sp {

using Handler = std::function<void(RequestContext &)>;

/**
 * @brief 路由的认证类别（docs/ui-username-password-auth-design.md §5.3）。
 *
 * - kNone：不认证，用于 health/metrics。
 * - kLegacyOrSession：既有业务路由，Cookie 会话或程序会话 Bearer；切换窗口内兼容旧
 *   项目 Token。
 * - kSession：Cookie 或程序会话，只读（session 查询）。
 * - kAuthLogin：登录路由，认证由处理器自身完成。
 * - kSessionCsrf：需要 Cookie + CSRF 或程序会话（project/logout）。
 * - kAdminSession：管理路由，只接受有效管理员用户会话（Cookie 或程序会话），不接受旧
 *   项目 Token，且不要求当前项目；Cookie 会话的写请求仍过 CSRF。
 */
enum class AuthMode {
    kNone,
    kLegacyOrSession,
    kSession,
    kAuthLogin,
    kSessionCsrf,
    kAdminSession,
};

/** @brief 一条路由：匹配条件、认证类别与处理器。 */
struct Route {
    std::string m_strMethod;
    std::string m_strPattern;  // 例如 /v1/uploads/{id}/parts/{number}
    std::vector<std::string> m_vSegments;
    bool m_bRequireAuth = true;
    bool m_bRequireWrite = false;
    BodyMode m_eBodyMode = BodyMode::kNone;
    uint64_t m_u64MaxBody = 0;  // kStreamed 路由的正文上限
    std::string m_strName;      // 指标与审计使用的操作名
    Handler m_fnHandler;
    // 认证类别：默认沿用既有业务语义（require_auth=false 时不认证）。
    AuthMode m_eAuthMode = AuthMode::kLegacyOrSession;
    /**
     * 写会话请求的初判权限，网关 request_authorization 使用；apply 侧仍复检。
     *
     * - 取值："data.manage"（缺省，未细分写路由的旧语义）、字面权限（admin/data.convert/
     *   annotation.edit/quality.review/annotation.lease）、"engine"（由引擎按操作判定）。
     * - 在 handlers.cpp 注册处显式声明，网关不再按路径子串猜测。
     * - api_gateway_unit 的路由表用例校验新路由不得漏配；漏配即回落缺省并被测试发现。
     */
    std::string m_strRequiredPermission = "data.manage";
    // CV48 only: read a small buffered body before auth so the pre-auth body
    // parse/size/whitelist can run. Default false preserves every other route.
    bool m_bReadBodyBeforeAuth = false;
};

/** @brief 路由表，注册完成后只读。 */
class Router {
public:
    /** @brief 注册一条路由，注册后表只读。 */
    void add(Route route);

    /**
     * @brief 按方法与路径匹配路由。
     * @param mapParams       匹配后填入路径参数。
     * @param bMethodMismatch 路径匹配但方法不支持时置 true。
     * @return 未匹配返回 nullptr。
     */
    const Route *match(const std::string &strMethod, const std::string &strPath,
                       std::map<std::string, std::string> &mapParams, bool &bMethodMismatch) const;

    /** @brief 该路径已注册的方法集合，用于 405 响应的 Allow 头。 */
    std::vector<std::string> allowedMethods(const std::string &strPath) const;

    /** @brief 全部已注册路由。 */
    const std::vector<Route> &routes() const { return m_vRoutes; }

private:
    std::vector<Route> m_vRoutes;
};

}  // namespace sp