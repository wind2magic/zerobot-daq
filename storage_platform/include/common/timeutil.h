#pragma once

/**
 * @file timeutil.h
 * @brief RFC 3339 与 HTTP 日期的解析与格式化。
 *
 * 约束：
 *   - 采集时间使用含时区的 RFC 3339；数据库统一保存为 UTC。
 *   - 解析失败返回空值，由调用方决定报错方式。
 *   - 输出不依赖进程 locale（不调用 strftime），理由见 formatImfFixdate。
 */

#include <chrono>
#include <optional>
#include <string>

namespace sp {

using TimePoint = std::chrono::system_clock::time_point;

/**
 * @brief 解析含时区的 RFC 3339 时间文本。
 * @return 解析失败返回 nullopt，由调用方决定报错方式。
 */
std::optional<TimePoint> parseRfc3339(const std::string &strText);

/**
 * @brief 解析 HTTP IMF-fixdate（RFC 9110）。
 * @return 只接受严格 29 字节 ASCII 且时区为 GMT 的输入，其余返回 nullopt。
 */
std::optional<TimePoint> parseImfFixdate(const std::string &strText);

/**
 * @brief 输出 UTC 的 RFC 3339 文本。
 * @note 秒精度，固定带 `Z` 后缀。
 */
std::string formatRfc3339(TimePoint tpValue);
/** @brief 以当前时间输出 UTC 的 RFC 3339 文本。 */
std::string formatRfc3339Now();

/**
 * @brief 输出 HTTP `Date` 头使用的 IMF-fixdate（RFC 9110 §10.2.2）。
 * @return 形如 `Wed, 14 Oct 2026 00:00:00 GMT` 的 29 字节文本。
 * @note 周/月名固定为英文常量并一律 UTC，不调用 strftime：%a/%b 随进程 LC_TIME
 *       变化，非 C locale 下会产出解析器不认的 `Date`。
 */
std::string formatImfFixdate(TimePoint tpValue);

/**
 * @brief 当前 UTC 时间，截断到秒。
 * @note 截断避免同一时刻出现不同小数位表示。
 */
TimePoint nowUtc();

/** @brief 注入固定时间，仅供测试使用。 */
void setClockOverride(std::optional<TimePoint> optFixed);

}  // namespace sp
