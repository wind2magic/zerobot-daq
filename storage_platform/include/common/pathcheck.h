#pragma once

/**
 * @file pathcheck.h
 * @brief 外部输入的 ID、摘要、manifest 路径与文本字段的格式校验。
 *
 * 约束：
 *   - 路径按 UTF-8、大小写敏感的 POSIX 相对路径处理，拒绝越界与不安全字符。
 *   - 集合校验不依赖排序后的相邻关系，见 validateManifestPathSet。
 *   - 校验结论只由字符串内容决定，不访问文件系统。
 */

#include <cstdint>
#include <string>
#include <vector>

namespace sp {

/** @brief 校验 32 位小写十六进制 ID。 */
void validateId(const std::string &strValue);
/** @brief 校验 64 位小写十六进制 SHA-256。 */
void validateHash(const std::string &strValue);
/** @brief 校验 manifest 内的相对路径：UTF-8、大小写敏感、拒绝越界与不安全字符。 */
void validateManifestPath(const std::string &strPath);
/**
 * @brief 校验路径集合：完全重复与文件/目录前缀冲突。
 *
 * - 先查完全重复，再把每条路径的祖先目录与完整文件路径集合求交。
 * - 不依赖排序后相邻，{"a","a-b","a/c"} 这类被隔开的前缀冲突也会被检出。
 */
void validateManifestPathSet(const std::vector<std::string> &vPaths);
/** @brief 校验幂等键：1–128 个可打印 ASCII 字符。 */
void validateIdempotencyKey(const std::string &strKey);
/** @brief 请求 ID 是否合法；非法值由调用方重新生成。 */
bool isValidRequestId(const std::string &strValue);
/**
 * @brief 是否为 HTTP 请求体溢写文件名。
 *
 * - 形如 `body-[0-9a-f]{32}.tmp`，与 randomId() 的 32 位小写十六进制一致。
 * - 启动期孤儿清理据此只删自己管理的文件，不误删其它类型。
 */
bool isHttpSpillFileName(std::string_view vName);
/**
 * @brief 校验文本字段为合法 UTF-8 且不超过 nMaxBytes 字节。
 * @param nMaxBytes 上限按 UTF-8 字节计。
 * @param strWhat   错误信息中的字段名。
 */
void validateText(const std::string &strValue, size_t nMaxBytes, const std::string &strWhat);
/** @brief 是否为合法 UTF-8。 */
bool isValidUtf8(std::string_view vText);

/**
 * @brief 解析非负十进制整数。
 * @return 解析失败抛 invalid_request。
 */
uint64_t parseUint64(const std::string &strText, const std::string &strWhat);
/** @brief 解析正整数（版本号等）；0 与非法输入均报错。 */
uint64_t parsePositiveUint64(const std::string &strText, const std::string &strWhat);

}  // namespace sp