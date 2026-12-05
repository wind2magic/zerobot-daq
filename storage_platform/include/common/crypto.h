#pragma once

/**
 * @file crypto.h
 * @brief 摘要、随机令牌、口令哈希与编解码工具。
 *
 * 约束：
 *   - 口令以 Argon2id 的 PHC 串保存；缺少 Argon2 库时相关函数抛异常，不降级到
 *     MD5/SHA-1/低成本 bcrypt。
 *   - 会话令牌明文只在响应中出现一次，数据库只保存其 SHA-256 摘要。
 *   - 摘要接口为流式，不把完整内容放进内存。
 */

#include <cstdint>
#include <string>
#include <string_view>

namespace sp {

/** @brief 流式 SHA-256，用于分片、整文件与 manifest 摘要。 */
class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256 &) = delete;
    Sha256 &operator=(const Sha256 &) = delete;
    Sha256(Sha256 &&other) noexcept;
    Sha256 &operator=(Sha256 &&other) noexcept;

    void update(std::string_view vData);
    void update(const char *szData, size_t nSize);
    /** @brief 取摘要并复位，可继续复用于下一段计算。 */
    std::string hex();

private:
    void *m_pCtx;
};

/** @brief 一次性计算内存数据的 SHA-256 十六进制摘要。 */
std::string sha256Hex(std::string_view vData);
/** @brief 流式计算文件的 SHA-256 十六进制摘要。 */
std::string sha256FileHex(const std::string &strPath);

/** @brief 128 位随机 ID，32 位小写十六进制。 */
std::string randomId();
/** @brief 高熵令牌明文：32 字节随机数的 64 位十六进制表示。 */
std::string randomToken();
/**
 * @brief 会话令牌明文：64 字节随机数的 128 位小写十六进制（§3.4）。
 * @note 数据库只保存其 SHA-256 摘要；明文只在响应中出现一次。
 */
std::string randomSessionToken();
/** @brief CSRF Token 明文：32 字节随机数的 64 位小写十六进制。 */
std::string randomCsrfToken();
/** @brief 令牌摘要：数据库只保存该值。 */
std::string tokenDigest(std::string_view vPlaintext);
/** @brief 不可逆短标识，仅用于审计日志关联，不能反推令牌。 */
std::string shortFingerprint(std::string_view vDigest);

/**
 * @brief 审计用的用户名指纹：规范化用户名的 SHA-256 截断为 8 位小写十六进制。
 *
 * - 输入必须是 normalizeUsername 的结果，否则同一账号可能得到不同指纹。
 * - 只取用户名前 8 个字符而不哈希时，8 字符以内的用户名会原样落入 auth.login /
 *   auth.locked / auth.rate_limited 审计，违反"令牌/口令不得出现在日志"。
 * - 结果不可逆，只用于审计关联。
 *
 * @note 已知残余风险：仓库没有可用于此用途的通用服务端密钥（TLS_KEY/NODE_KEY 这类
 *       私钥不应外借），因此这里是裸 SHA-256 而非 HMAC，极短的常见用户名仍可能被字典
 *       反推。引入服务端密钥后应改为 HMAC-SHA256 截断，调用点无需改动。
 */
std::string usernameFingerprint(std::string_view vNormalizedUsername);

// ---- 密码哈希（Argon2id，docs/ui-username-password-auth-design.md §3.3）----
//
// - 推荐参数：内存 64 MiB、迭代 3、并行度 1、输出 32 字节；参数写入 PHC 字符串，便于
//   后续升级。
// - 编译期缺少 Argon2 库时（SP_HAVE_ARGON2 未定义）本组函数抛出异常，绝不降级为
//   MD5/SHA-1/低成本 bcrypt。
// - 部署必须安装 libargon2。
bool argon2Available();
/** @brief 生成 PHC 编码的密码哈希；失败返回空字符串。 */
std::string passwordHash(const std::string &strPassword);
/**
 * @brief 确定性口令哈希：盐由 strSaltMaterial 派生（SHA-256 前 16 字节）。
 *
 * - 同一口令 + 同一材料得到逐字节相同的 PHC 串。在线管理端点签发用户时必须用它：
 *   幂等指纹对整个命令体取摘要，随机盐会让"同键同请求重试"算出不同指纹而被误判成
 *   409 idempotency_conflict。
 * - 材料取 admin_op_id（由作用域 + 幂等键确定性派生、每次操作唯一），因此盐不跨操作
 *   复用，不削弱口令哈希在预计算攻击下的强度。
 */
std::string passwordHashDeterministic(const std::string &strPassword,
                                      const std::string &strSaltMaterial);
/**
 * @brief 校验密码。
 * @return true 表示匹配；strHash 非 PHC 或库不可用时返回 false。
 */
bool passwordVerify(const std::string &strHash, const std::string &strPassword);
/** @brief 哈希参数是否低于当前策略，需要升级重哈希。 */
bool passwordNeedsRehash(const std::string &strHash);

/** @brief 十六进制编码。 */
std::string hexEncode(const unsigned char *pData, size_t nSize);
/**
 * @brief 是否为 64 位小写十六进制字符串（内容寻址的 chunk_id / SHA-256 摘要）。
 * @note 用于在任何外部输入（RPC、请求头）进入路径拼接或本地索引前做格式校验，拒绝
 *       ".." 等路径穿越与大小写歧义。
 */
bool isHexSha256(std::string_view vText);
/** @brief base64url 编码。 */
std::string base64UrlEncode(std::string_view vRaw);
/**
 * @brief base64url 解码。
 * @return 失败返回 false，不抛异常，供游标等外部输入使用。
 */
bool base64UrlDecode(std::string_view vText, std::string &strOut);

}  // namespace sp