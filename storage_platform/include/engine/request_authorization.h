#pragma once

/**
 * @file request_authorization.h
 * @brief 请求级授权上下文，由适配层填入并带到 apply 阶段复核。
 *
 * 约束：
 *   - 身份由 HTTP 适配层给出，权限由其判定身份后填入，不取自请求参数。
 *   - commit 把该上下文复制进复制日志中的命令，apply 时再校验一次授权。
 *   - 上下文按线程存放，用 RequestAuthorizationScope 压栈、析构时恢复原值；
 *     跨线程不传递。
 */

#include <optional>
#include <string>
#include "common/jsonutil.h"

namespace sp::engine {
/**
 * @brief 一次请求的授权上下文。
 *
 * - `m_pEngine` 指向发起请求的引擎实例，用来拒绝其它实例残留的上下文。
 * - `m_strSessionDigest` 是会话摘要，用于按会话撤销与审计。
 * - `m_strPurpose` 取 `annotation` 或 `review`；适配层据此定出 `m_strPermission`。
 */
struct RequestAuthorization {
    const void *m_pEngine = nullptr;
    std::string m_strProject;
    std::string m_strUser;
    std::string m_strSessionDigest;
    std::string m_strPermission;
    std::string m_strPurpose;
};
/** @brief 当前线程的授权上下文；未设置时为空，读取方须按无授权处理。 */
inline thread_local std::optional<RequestAuthorization> s_optRequestAuthorization;
/**
 * @brief 在作用域内替换线程授权上下文，析构时恢复先前的值。
 *
 * 不可拷贝；同一线程嵌套使用时按栈顺序恢复。
 */
class RequestAuthorizationScope {
public:
    explicit RequestAuthorizationScope(std::optional<RequestAuthorization> optAuthorization)
        : m_optPrevious(s_optRequestAuthorization) { s_optRequestAuthorization = std::move(optAuthorization); }
    ~RequestAuthorizationScope() { s_optRequestAuthorization = std::move(m_optPrevious); }
    RequestAuthorizationScope(const RequestAuthorizationScope &) = delete;
    RequestAuthorizationScope &operator=(const RequestAuthorizationScope &) = delete;
private:
    std::optional<RequestAuthorization> m_optPrevious;
};
}  // namespace sp::engine
