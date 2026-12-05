/**
 * @file ratelimit.cpp
 * @brief 按字节速率取用的令牌桶，超出额度时阻塞等待。
 *
 * 约束：
 *   - 速率单位字节/秒；速率为 0 或取用 0 字节时立即返回，不睡眠。
 *   - 单次取用可超过一秒额度，内部按最多 1 秒一段睡眠并循环，便于调用方及时响应取消。
 *   - 锁只覆盖令牌计算，睡眠在锁外进行；同一限速器上的多个线程按互斥量轮转。
 */

#include "common/ratelimit.h"

#include <algorithm>
#include <chrono>
#include <thread>

namespace sp {

namespace {

// 单调时钟纳秒数：限速只关心间隔，不受系统时间调整影响。
int64_t monotonicNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
}  // namespace

RateLimiter::RateLimiter(uint64_t u64BytesPerSec) : m_u64BytesPerSec(u64BytesPerSec) {
    // 起始给满一秒额度：允许一次突发，避免首个请求被无谓延迟。
    m_dTokens = static_cast<double>(m_u64BytesPerSec);
    m_i64LastRefillNs = monotonicNs();
}

uint64_t RateLimiter::take(uint64_t u64Bytes) {
    if (m_u64BytesPerSec == 0 || u64Bytes == 0) {
        return 0;
    }
    uint64_t u64WaitedMs = 0;
    // 单次请求可能超过桶容量（如一整块 256 MiB 大于一秒额度），按段取用：
    // 每轮最多等一秒，避免一次长眠期间无法响应取消。
    uint64_t u64Remaining = u64Bytes;
    while (u64Remaining > 0) {
        int64_t i64SleepNs = 0;
        {
            std::lock_guard<std::mutex> lkGuard(m_mtx);
            const int64_t i64Now = monotonicNs();
            const double dElapsedSec =
                static_cast<double>(i64Now - m_i64LastRefillNs) / 1e9;
            // 填充量与速率统一转 double：隐式转换触发 -Wconversion，
            // 而 docs/coding-style.md 把警告视为缺陷。
            m_dTokens = std::min<double>(
                m_dTokens + dElapsedSec * static_cast<double>(m_u64BytesPerSec),
                static_cast<double>(m_u64BytesPerSec));
            m_i64LastRefillNs = i64Now;

            if (m_dTokens >= static_cast<double>(u64Remaining)) {
                m_dTokens -= static_cast<double>(u64Remaining);
                u64Remaining = 0;
                break;
            }
            // 先用掉现有额度，剩余部分按缺口除以速率等待。
            const double dNeeded = static_cast<double>(u64Remaining) - m_dTokens;
            u64Remaining -= static_cast<uint64_t>(m_dTokens);
            m_dTokens = 0.0;
            // 等待上限一秒：长块分段限速，保证可中断。
            i64SleepNs = static_cast<int64_t>(
                std::min<double>(dNeeded / static_cast<double>(m_u64BytesPerSec), 1.0) * 1e9);
        }
        if (i64SleepNs > 0) {
            std::this_thread::sleep_for(std::chrono::nanoseconds(i64SleepNs));
            u64WaitedMs += static_cast<uint64_t>(i64SleepNs / 1000000);
        }
    }
    // 返回累计睡眠毫秒数：纳秒部分截断，调用方只用于统计。
    return u64WaitedMs;
}

}  // namespace sp
