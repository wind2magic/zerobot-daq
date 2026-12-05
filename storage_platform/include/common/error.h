#pragma once

/**
 * @file error.h
 * @brief 接口错误类型、稳定错误码与错误工厂。
 *
 * 约束：
 *   - code 与 HTTP 状态按设计文档 §5.1 固定；message 只用于定位，客户端必须依据 code
 *     与状态判断重试。
 *   - 调用方按码分类，绝不得匹配 message 文本。
 *   - m_vAudit 只进审计，绝不出现在响应体里。
 */

#include <optional>
#include <vector>
#include <stdexcept>
#include <string>
#include <utility>

namespace sp {

/** @brief 可映射为 HTTP 响应的错误。 */
struct Error : std::runtime_error {
    int m_nStatus;
    std::string m_strCode;
    // 少数错误需要附加响应头，如 416 的 Content-Range: bytes */<size>。
    std::optional<std::pair<std::string, std::string>> m_optHeader;
    // 只给审计用的上下文（§8.5）：绝不出现在响应体里。引擎把原因码/维度放在错误
    // JSON 的 audit 字段，网关取出后填这里。
    std::vector<std::pair<std::string, std::string>> m_vAudit;

    /**
     * @brief 构造错误。
     * @param nHttpStatus  对应的 HTTP 状态码。
     * @param strErrorCode 稳定错误码。
     * @param strMessage   只用于定位的说明文本。
     */
    Error(int nHttpStatus, std::string strErrorCode, const std::string &strMessage)
        : std::runtime_error(strMessage), m_nStatus(nHttpStatus),
          m_strCode(std::move(strErrorCode)) {}
};

/**
 * @brief 稳定错误码字面量。
 * @note 调用方按码分类（如"容量不足 → 507"），绝不得匹配 message 文本：文案会随措辞/
 *       本地化漂移，也会把含"空间/容量"字样的普通 IO 故障误判。
 */
namespace errcode {
inline constexpr const char *kInsufficientStorage = "insufficient_storage";
}  // namespace errcode

/** @brief 错误工厂：函数名决定错误码，行尾注释给出对应 HTTP 状态与触发条件。 */
namespace err {
Error invalidRequest(const std::string &strMessage);
Error invalidPath(const std::string &strMessage);
Error unauthorized(const std::string &strMessage);
Error forbidden(const std::string &strMessage);
Error notFound(const std::string &strMessage);
Error partConflict(const std::string &strMessage);
Error versionConflict(const std::string &strMessage);
Error idempotencyConflict(const std::string &strMessage);
Error invalidState(const std::string &strMessage);
Error uploadExpired(const std::string &strMessage);
Error versionDeleted(const std::string &strMessage);
Error blobDeleted(const std::string &strMessage);
Error requestTooLarge(const std::string &strMessage);
Error rangeNotSatisfiable(const std::string &strMessage);
Error checksumMismatch(const std::string &strMessage);
Error invalidManifest(const std::string &strMessage);
Error concurrencyLimit(const std::string &strMessage);
Error databaseUnavailable(const std::string &strMessage);
Error blobUnavailable(const std::string &strMessage);
Error queueFull(const std::string &strMessage);
Error insufficientStorage(const std::string &strMessage);
Error internal(const std::string &strMessage);

// ---- Web 用户会话与账号登录（docs/ui-username-password-auth-design.md §8.1）----
Error invalidCredentials(const std::string &strMessage);   // 401 用户不存在/密码错/禁用/锁定
Error sessionExpired(const std::string &strMessage);       // 401 空闲或绝对过期
Error authAmbiguous(const std::string &strMessage);        // 401 Cookie 与程序会话身份不一致
Error legacyTokenDisabled(const std::string &strMessage);  // 401 切换完成后旧项目 Token
Error projectRequired(const std::string &strMessage);      // 403 会话没有当前项目
Error csrfFailed(const std::string &strMessage);           // 403 CSRF 缺失或错误
Error usernameExists(const std::string &strMessage);       // 409 规范化用户名已存在
Error rateLimited(const std::string &strMessage);          // 429 登录限流
Error serviceUnavailable(const std::string &strMessage);   // 503 distributed 无 Leader

// ---- 时间标注（docs/lerobot-annotation-design.md §5）----
Error invalidAnnotation(const std::string &strMessage);  // 422 非法事件/标签
Error labelConflict(const std::string &strMessage);      // 409 标签修订号冲突或标签已停用
Error leaseConflict(const std::string &strMessage);      // 409 无有效领取或被他人占用
Error draftConflict(const std::string &strMessage);      // 409 草稿修订号不一致
Error episodeConflict(const std::string &strMessage);    // 409 同 episode 发布版本已变化
}  // namespace err

/** @brief 非 HTTP 错误，供后台任务与运维工具使用。 */
struct DatabaseError : std::runtime_error {
    explicit DatabaseError(const std::string &strMessage) : std::runtime_error(strMessage) {}
};

}  // namespace sp