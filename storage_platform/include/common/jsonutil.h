#pragma once

/**
 * @file jsonutil.h
 * @brief JSON 解析、序列化与字段访问的统一入口。
 *
 * 约束：
 *   - 解析一律严格：重复键、非法 UTF-8、尾部多余内容都视作请求错误。
 *   - 摘要与幂等指纹只对规范形式取 SHA-256，字段顺序不影响结果。
 *   - 字段校验不接受未知字段静默通过。
 */

#include <nlohmann/json.hpp>

#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sp {

using Json = nlohmann::json;

/**
 * @brief 严格解析 JSON 文本。
 * @param strWhat 错误信息中的请求体名称，默认 "请求体"。
 * @return 解析结果。
 * @note 拒绝重复键、非法 UTF-8 与尾部多余内容；失败抛 400。
 */
Json parseJsonStrict(std::string_view vBody, const std::string &strWhat = "请求体");
/**
 * @brief 以同样的严格规则从流解析。
 * @note 用于超过内存缓冲上限、已溢写到临时文件的请求体，避免为解析再复制整包内容。
 */
Json parseJsonStrictStream(std::istream &inStream, const std::string &strWhat = "请求体");

/** @brief 紧凑输出，用于响应体。 */
std::string dumpJson(const Json &jsValue);
/** @brief 规范形式：对象键升序、紧凑、无多余空白，用于摘要与幂等指纹。 */
std::string canonicalJson(const Json &jsValue);
/** @brief 规范形式的 SHA-256，即 manifest_digest。 */
std::string jsonDigest(const Json &jsValue);

/**
 * @brief 校验对象字段集合：未知字段与缺失必填字段都报错。
 * @param vAllowed  允许出现的字段名。
 * @param vRequired 必须出现的字段名。
 * @param strWhat   错误信息中的对象名称。
 */
void checkFields(const Json &jsObject, const std::vector<std::string> &vAllowed,
                 const std::vector<std::string> &vRequired, const std::string &strWhat);

/**
 * @brief 取必填字符串字段，并按 UTF-8 字节数校验上限。
 * @param nMaxBytes 长度上限（字节）。
 */
std::string requireString(const Json &jsObject, const std::string &strKey, size_t nMaxBytes,
                          const std::string &strWhat);
/** @brief 取可选字符串字段；缺失返回 nullopt，类型不符报错。 */
std::optional<std::string> optionalString(const Json &jsObject, const std::string &strKey,
                                          size_t nMaxBytes, const std::string &strWhat);
/** @brief 取可空字符串字段：缺失或 null 返回 nullopt，其他类型报错。 */
std::optional<std::string> nullableString(const Json &jsObject, const std::string &strKey,
                                          size_t nMaxBytes, const std::string &strWhat);
/** @brief 取必填对象字段。 */
Json requireObject(const Json &jsObject, const std::string &strKey, const std::string &strWhat);
/** @brief 取必填无符号整数字段。 */
uint64_t requireUint64(const Json &jsObject, const std::string &strKey, const std::string &strWhat);

}  // namespace sp