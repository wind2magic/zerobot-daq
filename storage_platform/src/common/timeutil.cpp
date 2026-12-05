/**
 * @file timeutil.cpp
 * @brief RFC 3339 与 IMF-fixdate 的解析格式化，以及可注入的当前时间。
 *
 * 约束：
 *   - TimePoint 为纳秒精度、int64 计数，可表示区间约 1677-09-21 至 2262-04-11。
 *   - 输出的英文缩写固定，不随进程 locale 变化。
 *   - nowUtc 在互斥锁内读取时钟覆盖值；生产路径不得设置覆盖。
 */

#include "common/timeutil.h"

#include <cstdio>
#include <ctime>
#include <mutex>
#include <stdexcept>

namespace sp {
namespace {

std::mutex g_mtxClock;
std::optional<TimePoint> g_optClockOverride;

// 检查文本是否全为十进制数字；空串返回 false。
bool allDigits(std::string_view vText) {
    if (vText.empty()) {
        return false;
    }
    for (char cChar : vText) {
        if (cChar < '0' || cChar > '9') {
            return false;
        }
    }
    return true;
}

// 按十进制把纯数字文本转成 int，调用前必须已通过 allDigits 校验。
int toInt(std::string_view vText) {
    int nValue = 0;
    for (char cChar : vText) {
        nValue = nValue * 10 + (cChar - '0');
    }
    return nValue;
}

}  // namespace

// 解析 RFC 3339 时间戳，非法输入返回 nullopt。
//
// - 形如 2026-09-24T03:00:00Z 或 2026-09-24T03:00:00.123+08:00。
// - 偏移接受 Z/z 或 ±HH:MM；小数秒只校验格式，不进结果，精度落到秒。
// - 末尾多余字符一律拒绝，不做宽松解析。
std::optional<TimePoint> parseRfc3339(const std::string &strText) {
    if (strText.size() < 20) {
        return std::nullopt;
    }
    const std::string_view vView(strText);
    if (vView[4] != '-' || vView[7] != '-' || (vView[10] != 'T' && vView[10] != 't') ||
        vView[13] != ':' || vView[16] != ':') {
        return std::nullopt;
    }
    if (!allDigits(vView.substr(0, 4)) || !allDigits(vView.substr(5, 2)) ||
        !allDigits(vView.substr(8, 2)) || !allDigits(vView.substr(11, 2)) ||
        !allDigits(vView.substr(14, 2)) || !allDigits(vView.substr(17, 2))) {
        return std::nullopt;
    }
    const int nYear = toInt(vView.substr(0, 4));
    const unsigned uMonth = static_cast<unsigned>(toInt(vView.substr(5, 2)));
    const unsigned uDay = static_cast<unsigned>(toInt(vView.substr(8, 2)));
    const int nHour = toInt(vView.substr(11, 2));
    const int nMinute = toInt(vView.substr(14, 2));
    const int nSecond = toInt(vView.substr(17, 2));
    if (nHour > 23 || nMinute > 59 || nSecond > 60) {
        return std::nullopt;
    }
    size_t nIndex = 19;
    if (nIndex < vView.size() && vView[nIndex] == '.') {
        ++nIndex;
        const size_t nStart = nIndex;
        while (nIndex < vView.size() && vView[nIndex] >= '0' && vView[nIndex] <= '9') {
            ++nIndex;
        }
        if (nIndex == nStart) {
            return std::nullopt;
        }
    }
    if (nIndex >= vView.size()) {
        return std::nullopt;
    }
    int nOffsetSeconds = 0;
    if (vView[nIndex] == 'Z' || vView[nIndex] == 'z') {
        ++nIndex;
    } else if (vView[nIndex] == '+' || vView[nIndex] == '-') {
        const bool bNegative = vView[nIndex] == '-';
        ++nIndex;
        if (nIndex + 5 > vView.size() || vView[nIndex + 2] != ':') {
            return std::nullopt;
        }
        if (!allDigits(vView.substr(nIndex, 2)) || !allDigits(vView.substr(nIndex + 3, 2))) {
            return std::nullopt;
        }
        const int nOffsetHour = toInt(vView.substr(nIndex, 2));
        const int nOffsetMinute = toInt(vView.substr(nIndex + 3, 2));
        if (nOffsetHour > 23 || nOffsetMinute > 59) {
            return std::nullopt;
        }
        nOffsetSeconds = (nOffsetHour * 3600 + nOffsetMinute * 60) * (bNegative ? -1 : 1);
        nIndex += 5;
    } else {
        return std::nullopt;
    }
    if (nIndex != vView.size()) {
        return std::nullopt;
    }

    using namespace std::chrono;
    const year_month_day tpDate{std::chrono::year{nYear}, std::chrono::month{uMonth},
                                std::chrono::day{uDay}};
    if (!tpDate.ok()) {
        return std::nullopt;
    }
    const sys_days tpDays = tpDate;
    const seconds tpSinceEpoch =
        duration_cast<seconds>(tpDays.time_since_epoch()) + hours{nHour} + minutes{nMinute} +
        seconds{nSecond} - seconds{nOffsetSeconds};
    // 先在秒口径比较可表示范围，再构造 TimePoint。
    //
    // - 越界构造会静默回绕，把很远的未来变成过去，租约与任务截止被判为已过期。
    // - 回绕前的溢出本身是未定义行为，比较必须发生在构造之前。
    if (tpSinceEpoch < duration_cast<seconds>(TimePoint::min().time_since_epoch()) ||
        tpSinceEpoch > duration_cast<seconds>(TimePoint::max().time_since_epoch())) {
        return std::nullopt;
    }
    return TimePoint{tpSinceEpoch};
}

// 解析 IMF-fixdate（HTTP 日期），非法输入返回 nullopt。
//
// - 形如 "Wed, 14 Oct 2026 00:00:00 GMT"，固定 29 字节并逐位校验分隔符。
// - 星期缩写必须与日期一致，不匹配即拒绝。
// - 严格校验同时挡掉控制字符，结果可直接进响应头。
std::optional<TimePoint> parseImfFixdate(const std::string &strText) {
    if (strText.size() != 29 || strText[3] != ',' || strText[4] != ' ' ||
        strText[7] != ' ' || strText[11] != ' ' || strText[16] != ' ' ||
        strText[19] != ':' || strText[22] != ':' || strText[25] != ' ' ||
        strText.compare(26, 3, "GMT") != 0) {
        return std::nullopt;
    }
    const auto fnMonth = [](std::string_view vMonth) -> int {
        static constexpr std::string_view kVMonths[] = {
            "Jan", "Feb", "Mar", "Apr", "May", "Jun",
            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
        for (int nIndex = 0; nIndex < 12; ++nIndex) {
            if (vMonth == kVMonths[nIndex]) {
                return nIndex + 1;
            }
        }
        return 0;
    };
    if (!allDigits(std::string_view(strText).substr(5, 2)) ||
        !allDigits(std::string_view(strText).substr(12, 4)) ||
        !allDigits(std::string_view(strText).substr(17, 2)) ||
        !allDigits(std::string_view(strText).substr(20, 2)) ||
        !allDigits(std::string_view(strText).substr(23, 2))) {
        return std::nullopt;
    }
    const int nDay = toInt(std::string_view(strText).substr(5, 2));
    const int nYear = toInt(std::string_view(strText).substr(12, 4));
    const int nHour = toInt(std::string_view(strText).substr(17, 2));
    const int nMinute = toInt(std::string_view(strText).substr(20, 2));
    const int nSecond = toInt(std::string_view(strText).substr(23, 2));
    const int nMonth = fnMonth(std::string_view(strText).substr(8, 3));
    if (nMonth == 0 || nDay < 1 || nDay > 31 || nHour > 23 || nMinute > 59 ||
        nSecond > 59) {
        return std::nullopt;
    }
    const std::chrono::year_month_day tpDate{std::chrono::year{nYear},
                                             std::chrono::month{static_cast<unsigned>(nMonth)},
                                             std::chrono::day{static_cast<unsigned>(nDay)}};
    if (!tpDate.ok()) {
        return std::nullopt;
    }
    const std::chrono::sys_days tpDays = tpDate;
    static constexpr std::string_view kVWeekdays[] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    const unsigned uWeekday = std::chrono::weekday{tpDays}.c_encoding();
    if (uWeekday >= 7 || std::string_view(strText).substr(0, 3) != kVWeekdays[uWeekday]) {
        return std::nullopt;
    }
    return TimePoint{tpDays.time_since_epoch() + std::chrono::hours{nHour} +
                     std::chrono::minutes{nMinute} + std::chrono::seconds{nSecond}};
}

// 以 UTC 秒精度格式化为 RFC 3339 文本，失败抛 std::runtime_error。
std::string formatRfc3339(TimePoint tpValue) {
    const auto tpSeconds = std::chrono::time_point_cast<std::chrono::seconds>(tpValue);
    const std::time_t tpRaw = std::chrono::system_clock::to_time_t(tpSeconds);
    std::tm tpUtc{};
    if (::gmtime_r(&tpRaw, &tpUtc) == nullptr) {
        throw std::runtime_error("时间格式化失败");
    }
    char arrBuffer[32];
    const size_t nWritten = std::strftime(arrBuffer, sizeof(arrBuffer), "%Y-%m-%dT%H:%M:%SZ", &tpUtc);
    if (nWritten == 0) {
        throw std::runtime_error("时间格式化失败");
    }
    return std::string(arrBuffer, nWritten);
}

// 按 IMF-fixdate 输出 HTTP 日期，失败抛 std::runtime_error。
//
// - 周/月名用固定英文缩写：strftime 的 %a/%b 随 LC_TIME 变化，会写出非协议格式。
// - gmtime_r 的数值字段不依赖 locale。
std::string formatImfFixdate(TimePoint tpValue) {
    static const char *const arrWeekday[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const arrMonth[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                           "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const auto tpSeconds = std::chrono::time_point_cast<std::chrono::seconds>(tpValue);
    const std::time_t tpRaw = std::chrono::system_clock::to_time_t(tpSeconds);
    std::tm tpUtc{};
    if (::gmtime_r(&tpRaw, &tpUtc) == nullptr) {
        throw std::runtime_error("时间格式化失败");
    }
    const int nWeekday = tpUtc.tm_wday;
    const int nMonth = tpUtc.tm_mon;
    if (nWeekday < 0 || nWeekday > 6 || nMonth < 0 || nMonth > 11) {
        throw std::runtime_error("时间格式化失败");
    }
    char arrBuffer[32];
    const int nWritten = std::snprintf(
        arrBuffer, sizeof(arrBuffer), "%s, %02d %s %04d %02d:%02d:%02d GMT",
        arrWeekday[nWeekday], tpUtc.tm_mday, arrMonth[nMonth], tpUtc.tm_year + 1900,
        tpUtc.tm_hour, tpUtc.tm_min, tpUtc.tm_sec);
    if (nWritten <= 0 || static_cast<size_t>(nWritten) >= sizeof(arrBuffer)) {
        throw std::runtime_error("时间格式化失败");
    }
    return std::string(arrBuffer, static_cast<size_t>(nWritten));
}

TimePoint nowUtc() {
    std::lock_guard<std::mutex> lkGuard(g_mtxClock);
    if (g_optClockOverride.has_value()) {
        return *g_optClockOverride;
    }
    return std::chrono::time_point_cast<std::chrono::seconds>(
        std::chrono::system_clock::now());
}

std::string formatRfc3339Now() { return formatRfc3339(nowUtc()); }

void setClockOverride(std::optional<TimePoint> optFixed) {
    std::lock_guard<std::mutex> lkGuard(g_mtxClock);
    g_optClockOverride = optFixed;
}

}  // namespace sp
