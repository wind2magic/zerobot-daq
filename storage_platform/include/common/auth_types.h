#pragma once

/**
 * @file auth_types.h
 * @brief 账号会话的共享数据类型。
 *
 * 约束：
 *   - 放在 common/ 是为了让 http 层（RequestContext）、api 层（WebAuthBackend）与
 *     领域/引擎层共用同一结构，且不引入反向依赖。
 *   - 结构定义见 docs/ui-username-password-auth-design.md §4。
 */

#include <string>

#include "common/jsonutil.h"

namespace sp {

/**
 * @brief 已解析的会话视图。
 * @note 认证阶段填充 RequestContext，业务处理器据此判断身份与范围，不再读会话表。
 */
struct WebSessionInfo {
    std::string m_strUserId;
    std::string m_strUsername;
    std::string m_strDisplayName;
    std::string m_strProjectId;  // 空表示未选择项目
    bool m_bCanWrite = false;
    Json m_jsPermissions = Json::array();
    std::string m_strDigest;        // 会话令牌摘要（64 hex），用于定位/更新会话行
    std::string m_strFingerprint;   // 摘要短标识，仅审计
    std::string m_strCsrfDigest;    // CSRF 摘要（常量时间比较）
    std::string m_strScope;         // metadata,transfer,...
    std::string m_strExpiresAt;
    std::string m_strKind;          // browser / program
    // 管理员角色：管理端点据此做权限初判（非 admin → 403）。
    // 最终裁决在 apply：verifyAdminOperator 读命令携带的操作者与会话。
    bool m_bAdmin = false;
    // 用户可见项目列表，登录解析时一并取得；/v1/auth/session 复用，不再回引擎查询。
    Json m_jsProjects = Json::array();
};

/**
 * @brief 登录或换取会话的结果：公开 JSON 与一次性下发的私有令牌。
 */
struct WebAuthLogin {
    Json m_jsPublic;                // {user, projects, current_project_id, csrf_token, expires_at}
    std::string m_strSessionPlain;  // Cookie 值或程序会话令牌（仅此一次）
};

}  // namespace sp
