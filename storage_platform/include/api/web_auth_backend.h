#pragma once

/**
 * @file web_auth_backend.h
 * @brief Web 会话后端抽象，API 层只依赖本接口。
 *
 * 约束：
 *   - 实现为 EngineGateway（引擎的 web* 方法），API 层不感知后端差异。
 *   - 各实现必须返回相同的 JSON 字段、状态码与边界语义
 *     （docs/ui-username-password-auth-design.md §10.1）。
 *   - 接口定义见同一文档 §5.1/§5.2。
 */

#include <optional>
#include <string>

#include "common/auth_types.h"
#include "common/jsonutil.h"

namespace sp {

class WebAuthBackend {
public:
    virtual ~WebAuthBackend() = default;

    /**
     * @brief 校验账号口令并建立会话。
     * @param strClient browser 或 program，决定下发 Cookie 值还是程序会话令牌。
     * @return 公开 JSON 与一次性明文的会话令牌。
     * @throws err::invalidCredentials（401）、err::rateLimited（429）、
     *         err::serviceUnavailable（503）。
     */
    virtual WebAuthLogin login(const std::string &strUsername, const std::string &strPassword,
                               const std::string &strClient,
                               const std::string &strClientIp) = 0;
    /**
     * @brief 解析会话明文并还原会话视图。
     * @param strProjectId 非空时只形成当次授权视图，不修改浏览器会话的当前项目。
     * @return 无效或已撤销返回 nullopt；空闲或绝对过期抛 401 session_expired。
     */
    virtual std::optional<WebSessionInfo> resolveSession(const std::string &strSessionPlaintext,
                                                         const std::string &strProjectId = "",
                                                         bool bTouch = true) = 0;
    /** @brief 刷新会话最近活动时间。 */
    virtual void touchSession(const std::string &strSessionPlaintext) = 0;
    /**
     * @brief 重新签发 CSRF：以新的明文替换会话的 CSRF 摘要。
     * @note 每次调用都产生新值，见设计文档 §4.2/§4.3。
     */
    virtual void renewCsrf(const WebSessionInfo &session, const std::string &strNewCsrfPlain) = 0;
    /**
     * @brief 切换会话的当前项目。
     * @return {current_project_id, projects, can_write}。
     * @note 无该项目授权时统一返回 404。
     */
    virtual Json selectProject(const WebSessionInfo &session, const std::string &strProjectId) = 0;
    /** @brief 按会话摘要注销会话。 */
    virtual void logout(const std::string &strSessionDigest) = 0;
    /**
     * @brief 会话存储是否可用，用于就绪检查。
     * @param strDetail 不可用时写入原因。
     */
    virtual bool authReady(std::string &strDetail) = 0;
    /** @brief 会话可见的项目列表，供 session 查询复用。 */
    virtual Json projectsForSession(const WebSessionInfo &session) = 0;
};

}  // namespace sp
