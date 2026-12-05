#pragma once

/**
 * @file range.h
 * @brief Range 头解析与条件请求响应计划。
 *
 * 约束：
 *   - 涉及 Range/If-Range 判定时，所有后端必须给出相同的响应计划。
 *   - 单区间才接受；多区间与不可满足的区间一律 416，不回退成完整响应。
 */

#include <cstdint>
#include <string>

namespace sp {

/** @brief 要发送的字节区间。 */
struct ByteRange {
    uint64_t m_u64Start = 0;    // 起始偏移（字节）
    uint64_t m_u64Length = 0;   // 长度（字节）
    bool m_bPartial = false;    // 是否只取部分范围
};

/**
 * @brief 解析单区间 Range 头。
 * @param strHeader Range 头原文；空值表示完整范围。
 * @return 区间与是否为部分范围。
 * @throws err::rangeNotSatisfiable（416）：语法错误、区间不可满足或请求了多区间。
 * @note 支持 bytes=start-end、bytes=start-、bytes=-suffix 三种形式；end 超出文件长度
 *       时截到最后一字节，只有 start 越界才算不可满足。
 */
ByteRange parseRange(const std::string &strHeader, uint64_t u64Size);

// ---- 条件请求判定（If-None-Match / Range / If-Range）----
//
// - 判定放在 common 而非 http/ 或某个后端内：两个实现必须给出完全相同的响应计划，否则
//   同一客户端换后端就会看到 304/206/200 的差异（docs/store-design.md §7 兼容层）。
// - 接入层只负责把 HttpRequest 的对应头取出来传进来。

/** @brief 条件请求的判定结果：整体、304 未修改或区间。 */
enum class ConditionalResult { kFull, kNotModified, kPartial };

/** @brief 一次响应要发送的内容：整体、304 或区间。 */
struct BlobResponsePlan {
    ConditionalResult m_eResult = ConditionalResult::kFull;
    uint64_t m_u64Offset = 0;
    uint64_t m_u64Length = 0;
};

/** @brief 比较 If-None-Match 与当前 ETag，支持 "*"、逗号分隔列表与弱校验前缀 W/。 */
bool etagMatches(const std::string &strIfNoneMatch, const std::string &strEtag);

// Range 不可满足时抛 416（err::rangeNotSatisfiable），响应带 Content-Range: bytes */<size>。
/**
 * @brief 依据 If-None-Match、Range、If-Range 计算响应计划。
 * @param bIgnoreRange HEAD 使用：条件头判断与 GET 相同，但忽略 Range 且始终无正文。
 */
BlobResponsePlan planBlobResponse(const std::string &strIfNoneMatch,
                                  const std::string &strRangeHeader,
                                  const std::string &strIfRange, uint64_t u64Size,
                                  const std::string &strEtag, bool bIgnoreRange);

}  // namespace sp