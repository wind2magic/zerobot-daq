#pragma once

/**
 * @file textutil.h
 * @brief UTF-8 校验、用户名规范化与常量时间比较。
 *
 * 约束：
 *   - 用户名长度与合法性按 Unicode 标量值计数，不能用字节长度替代：一个汉字 3 字节、
 *     一个 emoji 4 字节，按字节截断会把合法输入误判为超长，也会让不同编码的同名账号
 *     绕过唯一性约束。
 *   - 规范化后的 username_normalized 是唯一性比较的依据（Raft 状态记录以其为索引键），
 *     服务端、sp_admin 与 Python 实现必须得到完全相同的字符串。
 *   - 规范化只有一套语义（ICU 的完整 NFC 与大小写折叠）；ICU 是构建必需依赖。
 *   - 定义见 docs/ui-username-password-auth-design.md §3.2。
 */

#include <cstddef>
#include <string>

namespace sp {

/**
 * @brief 严格 UTF-8 校验。
 * @param strError 失败时填入原因，只用于日志与 400 消息，不含敏感数据。
 * @return 拒绝过长编码、代理区码点（U+D800..DFFF）与超出 U+10FFFF 的码点。
 */
bool validUtf8(const std::string &strText, std::string &strError);

/** @brief Unicode 标量值个数；调用前应已通过 validUtf8。 */
size_t utf8ScalarCount(const std::string &strText);

/** @brief 去除首尾 ASCII 空白（空格、\t、\n、\r、\f、\v）。 */
std::string asciiTrim(const std::string &strText);

/**
 * @brief 用户名规范化：ASCII 空白裁剪 -> Unicode NFC -> Unicode case-fold。
 * @note 只有这一套语义；与 sp_admin/Python 不一致时同一账号在两处判定不同。
 */
std::string normalizeUsername(const std::string &strText);

/**
 * @brief 创建账号时的用户名规范（§3.2）。
 * @param strError 返回 false 时给出原因。
 * @note bootstrap 与 HTTP 两条入口共用，与 sp_admin 的 python 校验同一套语义。
 */
bool validateCreateUsername(const std::string &strUsername, std::string &strError);
/**
 * @brief 创建账号时的口令规范（§3.3）。
 * @param strError 返回 false 时给出原因。
 * @note 与 validateCreateUsername 同一套入口约束。
 */
bool validateCreatePassword(const std::string &strPassword, std::string &strError);

/**
 * @brief 通用名称折叠（NFC + case-fold），不做首尾裁剪。
 * @note 用于"同项目内大小写折叠后唯一"的键，如标注标签名；与用户名共用同一套 ICU 语义，
 *       保证跨节点/跨后端一致。
 */
std::string casefoldName(const std::string &strText);

/**
 * @brief 用户名字符合法性校验。
 * @return 允许字母、数字、'.'、'_'、'-'、'@'；拒绝控制字符、空白与路径分隔符
 *         （'/'、'\\'）。非 ASCII 字符除控制字符与 Unicode 空白外放行。
 * @note 展示值保留用户输入，唯一性由规范化值承担，见 normalizeUsername。
 */
bool validUsernameChars(const std::string &strText);

/** @brief 密码字符校验：允许任意可打印 Unicode 与空格，拒绝控制字符。 */
bool validPasswordChars(const std::string &strText, std::string &strError);

/**
 * @brief 会话/CSRF 值格式校验：小写十六进制，长度 128（会话）或 64（CSRF）。
 * @param nLength 期望的字符数。
 */
bool isLowerHex(const std::string &strText, size_t nLength);

/** @brief 常量时间字符串比较，用于比较会话/CSRF，避免计时侧信道。 */
bool constantTimeEquals(const std::string &strLeft, const std::string &strRight);

}  // namespace sp
