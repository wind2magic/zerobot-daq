#pragma once

/**
 * @file ratelimit.h
 * @brief 字节/秒令牌桶限速，约束修复与迁移的后台复制带宽。
 *
 * 约束：
 *   - 后台复制不得挤占前台 IO（docs/store-design.md §6/§9）。
 *   - 桶容量等于一秒的额度，空闲时可积攒至一秒突发；长期平均速率不超过上限。
 *   - take 在额度不足时按缺失字节数睡眠等待，调用线程在此期间被阻塞。
 *   - 单次申请超过一秒额度时按段取用，每轮最多等待约一秒，期间仍可响应取消。
 *   - 上限为 0 表示不限速。
 */

#include <cstdint>
#include <mutex>

namespace sp {

class RateLimiter {
public:
    /**
     * @brief 构造限速器。
     * @param u64BytesPerSec 字节/秒上限；0 表示不限速，take 立即返回。
     */
    explicit RateLimiter(uint64_t u64BytesPerSec);

    /**
     * @brief 申请字节额度，不足时阻塞至可用。
     * @param u64Bytes 本次申请的字节数。
     * @return 实际等待的毫秒数；不限速时为 0。
     */
    uint64_t take(uint64_t u64Bytes);

    bool limited() const { return m_u64BytesPerSec > 0; }

private:
    uint64_t m_u64BytesPerSec = 0;
    double m_dTokens = 0.0;          // 当前可用令牌（字节）
    int64_t m_i64LastRefillNs = 0;   // 上次补充时间
    std::mutex m_mtx;
};

}  // namespace sp
