/**
 * @file qc_worker_heartbeat_fence_unit.cpp
 * @brief QC Worker 心跳 Leader 本地准入保护的确定性单测。
 *
 * 覆盖：
 *   - 首次观测任期即起算、任期起点不回退、回退 tick 与旧任期不能重置预算；
 *   - 30s 最小准入间隔的恰好边界，拒绝不记账；
 *   - 全局令牌桶 burst 8 / 每秒补充 4 的毫秒级边界与补满上限；
 *   - 同账户并发只放行一个；
 *   - 记账过期回收、256 行硬上限、活行不被驱逐。
 *
 * 不启动引擎、不读存储/网络/真实时钟，直接使用显式任期与单调毫秒。
 */

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "engine/qc_worker_heartbeat_fence.h"

namespace sp::engine {

/**
 * @brief 仅测试使用的私有状态访问器；生产调用方不应依赖。
 *
 * 直接填充活行记账，用于验证容量上限路径；正常准入无法在有效限流下填满 256 行。
 */
struct QcWorkerHeartbeatFenceTestPeer {
    static void seedLive(QcWorkerHeartbeatFence &guard,
                         std::int64_t i64LastAdmittedMonotonicMs,
                         std::size_t nCount) {
        for (std::size_t nIndex = 0; nIndex < nCount; ++nIndex) {
            const std::string strAccount = "seed-" + std::to_string(nIndex);
            guard.m_mapAdmitted.emplace(
                QcWorkerHeartbeatFence::makeAccountKey("project-a", strAccount),
                QcWorkerHeartbeatFence::Entry{i64LastAdmittedMonotonicMs});
        }
    }
};

}  // namespace sp::engine

namespace {

using namespace sp::engine;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

const std::string kProject = "project-a";

QcWorkerHeartbeatFenceResult tryAdmit(QcWorkerHeartbeatFence &guard,
                                      const std::string &strAccount,
                                      std::uint64_t u64Term,
                                      std::int64_t i64NowMonotonicMs) {
    return guard.tryAdmit(kProject, strAccount, u64Term, i64NowMonotonicMs);
}

void expectStatus(const QcWorkerHeartbeatFenceResult &result,
                  QcWorkerHeartbeatFenceStatus eExpected,
                  const std::string &strWhat) {
    check(result.m_eStatus == eExpected, strWhat);
}

void testInvalidRequests() {
    QcWorkerHeartbeatFence guard;
    expectStatus(guard.tryAdmit("", "account-a", 1, 0),
                 QcWorkerHeartbeatFenceStatus::kInvalidRequest, "空项目拒绝");
    expectStatus(guard.tryAdmit(kProject, "", 1, 0),
                 QcWorkerHeartbeatFenceStatus::kInvalidRequest, "空账户拒绝");
    expectStatus(guard.tryAdmit(kProject, "account-a", 0, 0),
                 QcWorkerHeartbeatFenceStatus::kInvalidRequest, "任期 0 拒绝");
    expectStatus(guard.tryAdmit(kProject, "account-a", 1, -1),
                 QcWorkerHeartbeatFenceStatus::kInvalidRequest, "负单调时刻拒绝");
    expectStatus(
        guard.tryAdmit(std::string(kQcWorkerHeartbeatFenceMaxIdBytes + 1, 'p'),
                       "account-a", 1, 0),
        QcWorkerHeartbeatFenceStatus::kInvalidRequest, "超长项目拒绝");
    expectStatus(
        guard.tryAdmit(kProject,
                       std::string(kQcWorkerHeartbeatFenceMaxIdBytes + 1, 'a'), 1,
                       0),
        QcWorkerHeartbeatFenceStatus::kInvalidRequest, "超长账户拒绝");
    expectStatus(guard.tryAdmit(kProject, "account\n-a", 1, 0),
                 QcWorkerHeartbeatFenceStatus::kInvalidRequest, "控制字符账户拒绝");

    check(guard.currentTerm() == 0, "非法请求不初始化任期");
    check(guard.trackedAccountCount() == 0, "非法请求不记账");
}

void testWarmStartAndClockRegression() {
    QcWorkerHeartbeatFence guard;
    check(guard.currentTerm() == 0, "新 guard 无任期");

    expectStatus(tryAdmit(guard, "account-a", 5, 1000),
                 QcWorkerHeartbeatFenceStatus::kAdmitted, "首次观测任期即准入");
    check(guard.currentTerm() == 5, "首次观测记录任期");
    check(guard.termStartedMonotonicMs() == 1000, "任期起点为首次观测时刻");

    expectStatus(tryAdmit(guard, "account-a", 5, 999),
                 QcWorkerHeartbeatFenceStatus::kClockRegressed, "相同任期回退 tick 拒绝");
    check(guard.termStartedMonotonicMs() == 1000, "回退 tick 不改任期起点");
    check(guard.currentTerm() == 5, "回退 tick 不改任期");

    expectStatus(tryAdmit(guard, "account-a", 6, 999),
                 QcWorkerHeartbeatFenceStatus::kClockRegressed,
                 "更高任期伴随回退 tick 仍拒绝");
    check(guard.currentTerm() == 5, "回退 tick 不借更高任期换主");
    check(guard.termStartedMonotonicMs() == 1000, "回退 tick 不重置任期起点");
    check(guard.trackedAccountCount() == 1, "回退 tick 不清旧记账");

    expectStatus(tryAdmit(guard, "account-a", 5, 1000),
                 QcWorkerHeartbeatFenceStatus::kRefreshTooSoon,
                 "回退 tick 未重置 30s 间隔");

    expectStatus(tryAdmit(guard, "account-a", 6, 1000),
                 QcWorkerHeartbeatFenceStatus::kAdmitted,
                 "时钟追上后更高任期准入");
    check(guard.currentTerm() == 6, "更高任期更新");
    check(guard.termStartedMonotonicMs() == 1000, "新任期起点为本次观测");
    check(guard.trackedAccountCount() == 1, "换任期清空旧记账后重新记账");

    expectStatus(tryAdmit(guard, "account-a", 6, 2000),
                 QcWorkerHeartbeatFenceStatus::kRefreshTooSoon,
                 "新任期首准入后仍受 30s 间隔约束");
    check(guard.currentTerm() == 6, "刷新过早不改任期");
    check(guard.termStartedMonotonicMs() == 1000, "刷新过早不改任期起点");
}

void testExactInterval() {
    QcWorkerHeartbeatFence guard;
    expectStatus(tryAdmit(guard, "account-a", 3, 0),
                 QcWorkerHeartbeatFenceStatus::kAdmitted, "t=0 首次准入");
    expectStatus(tryAdmit(guard, "account-a", 3, 29'999),
                 QcWorkerHeartbeatFenceStatus::kRefreshTooSoon,
                 "29.999s 仍拒绝");
    expectStatus(tryAdmit(guard, "account-a", 3, 30'000),
                 QcWorkerHeartbeatFenceStatus::kAdmitted, "恰好 30s 允许");
    expectStatus(tryAdmit(guard, "account-a", 3, 59'999),
                 QcWorkerHeartbeatFenceStatus::kRefreshTooSoon,
                 "距上次 29.999s 拒绝");
    expectStatus(tryAdmit(guard, "account-a", 3, 60'000),
                 QcWorkerHeartbeatFenceStatus::kAdmitted,
                 "距上次恰好 30s 允许");

    // 不同账户共享全局桶，但互不占用 30s 账户间隔。
    expectStatus(tryAdmit(guard, "account-b", 3, 60'000),
                 QcWorkerHeartbeatFenceStatus::kAdmitted, "另一账户准入");
    expectStatus(tryAdmit(guard, "account-b", 3, 60'001),
                 QcWorkerHeartbeatFenceStatus::kRefreshTooSoon,
                 "另一账户仍受自身 30s 约束");
}

void testTokenBucketBurstAndRefill() {
    QcWorkerHeartbeatFence guard;
    for (std::int64_t i64Index = 0;
         i64Index < kQcWorkerHeartbeatFenceBurstTokens; ++i64Index) {
        expectStatus(tryAdmit(guard, "burst-" + std::to_string(i64Index), 1, 0),
                     QcWorkerHeartbeatFenceStatus::kAdmitted,
                     "burst 内第 " + std::to_string(i64Index) + " 个准入");
    }
    check(guard.trackedAccountCount() ==
              static_cast<std::size_t>(kQcWorkerHeartbeatFenceBurstTokens),
          "burst 全部记账");

    expectStatus(tryAdmit(guard, "burst-over", 1, 0),
                 QcWorkerHeartbeatFenceStatus::kRateLimited, "burst 用尽即限流");
    check(guard.trackedAccountCount() ==
              static_cast<std::size_t>(kQcWorkerHeartbeatFenceBurstTokens),
          "被限流请求不记账");

    expectStatus(tryAdmit(guard, "burst-over", 1, 249),
                 QcWorkerHeartbeatFenceStatus::kRateLimited,
                 "249ms 不足一个令牌");
    expectStatus(tryAdmit(guard, "burst-over", 1, 250),
                 QcWorkerHeartbeatFenceStatus::kAdmitted, "恰好 250ms 补 1 个令牌");
    expectStatus(tryAdmit(guard, "burst-over-2", 1, 250),
                 QcWorkerHeartbeatFenceStatus::kRateLimited,
                 "补到的令牌已被用掉");
    expectStatus(tryAdmit(guard, "burst-over-2", 1, 500),
                 QcWorkerHeartbeatFenceStatus::kAdmitted, "再等 250ms 补 1 个");

    // 长时间空闲后补满到 burst 上限，不按空闲时长无限累积。
    expectStatus(tryAdmit(guard, "idle-0", 1, 10'000),
                 QcWorkerHeartbeatFenceStatus::kAdmitted, "空闲后补满准入 1");
    for (std::int64_t i64Index = 1;
         i64Index < kQcWorkerHeartbeatFenceBurstTokens; ++i64Index) {
        expectStatus(tryAdmit(guard, "idle-" + std::to_string(i64Index), 1,
                              10'000),
                     QcWorkerHeartbeatFenceStatus::kAdmitted,
                     "空闲后 burst 第 " + std::to_string(i64Index) + " 个");
    }
    expectStatus(tryAdmit(guard, "idle-over", 1, 10'000),
                 QcWorkerHeartbeatFenceStatus::kRateLimited,
                 "补满后仍不超过 burst 8");
}

void testOldTermCannotReset() {
    QcWorkerHeartbeatFence guard;
    for (std::int64_t i64Index = 0;
         i64Index < kQcWorkerHeartbeatFenceBurstTokens; ++i64Index) {
        expectStatus(tryAdmit(guard, "term10-" + std::to_string(i64Index), 10, 0),
                     QcWorkerHeartbeatFenceStatus::kAdmitted, "任期 10 burst 准入");
    }

    expectStatus(tryAdmit(guard, "late", 9, 1),
                 QcWorkerHeartbeatFenceStatus::kStaleTerm, "更低任期拒绝");
    check(guard.currentTerm() == 10, "更低任期不改当前任期");
    check(guard.termStartedMonotonicMs() == 0, "更低任期不改任期起点");

    // 若更低任期重置了桶，此处应直接准入；实际仍应限流。
    expectStatus(tryAdmit(guard, "late", 10, 1),
                 QcWorkerHeartbeatFenceStatus::kRateLimited,
                 "更低任期未重置当前预算");
    expectStatus(tryAdmit(guard, "late", 10, 249),
                 QcWorkerHeartbeatFenceStatus::kRateLimited,
                 "更低任期后 249ms 仍不足令牌");
    expectStatus(tryAdmit(guard, "late", 10, 250),
                 QcWorkerHeartbeatFenceStatus::kAdmitted,
                 "更低任期后按原节奏补 1 个令牌");
}

void testHigherTermResets() {
    QcWorkerHeartbeatFence guard;
    for (std::int64_t i64Index = 0;
         i64Index < kQcWorkerHeartbeatFenceBurstTokens; ++i64Index) {
        expectStatus(tryAdmit(guard, "term10-" + std::to_string(i64Index), 10, 0),
                     QcWorkerHeartbeatFenceStatus::kAdmitted, "任期 10 burst 准入");
    }
    check(guard.trackedAccountCount() ==
              static_cast<std::size_t>(kQcWorkerHeartbeatFenceBurstTokens),
          "任期 10 记账 8 行");

    expectStatus(tryAdmit(guard, "term11-0", 11, 1),
                 QcWorkerHeartbeatFenceStatus::kAdmitted,
                 "更高任期首请求获得新 burst");
    check(guard.currentTerm() == 11, "更高任期更新");
    check(guard.termStartedMonotonicMs() == 1, "更高任期起点为首次观测");
    check(guard.trackedAccountCount() == 1, "更高任期清空旧任期记账");

    // 旧任期的 30s tick 不参与新任期比较：旧账户可直接再次准入。
    for (std::int64_t i64Index = 0;
         i64Index + 1 < kQcWorkerHeartbeatFenceBurstTokens; ++i64Index) {
        expectStatus(tryAdmit(guard, "term10-" + std::to_string(i64Index), 11, 1),
                     QcWorkerHeartbeatFenceStatus::kAdmitted,
                     "新任期不比较旧任期 tick");
    }
    expectStatus(tryAdmit(guard, "term11-over", 11, 1),
                 QcWorkerHeartbeatFenceStatus::kRateLimited,
                 "新任期 burst 仍为 8");

    expectStatus(tryAdmit(guard, "term11-over", 10, 2),
                 QcWorkerHeartbeatFenceStatus::kStaleTerm,
                 "新任期后旧任期仍拒绝");
    expectStatus(tryAdmit(guard, "term11-over", 11, 2),
                 QcWorkerHeartbeatFenceStatus::kRateLimited,
                 "旧任期再次拒绝后未重置新任期预算");
}

void testBoundsAndExpiry() {
    QcWorkerHeartbeatFence guard;
    std::int64_t i64NowMs = 0;
    constexpr std::int64_t kStepMs = 250;
    constexpr int kAdmissions = 400;
    for (int nIndex = 0; nIndex < kAdmissions; ++nIndex) {
        i64NowMs += kStepMs;
        const QcWorkerHeartbeatFenceResult result =
            tryAdmit(guard, "stream-" + std::to_string(nIndex), 1, i64NowMs);
        check(result.admitted(),
              "长期流式准入 #" + std::to_string(nIndex) + " 成功");
        check(guard.trackedAccountCount() <=
                  kQcWorkerHeartbeatFenceMaxTrackedAccounts,
              "长期流式记账不超过硬上限");
    }
    // 30s 窗口 + 4/s 补充，稳定存活行数远小于 256。
    check(guard.trackedAccountCount() <= 128, "过期行被回收，不无界增长");
    check(guard.trackedAccountCount() > 0, "仍有未过期行");
}

void testNoLiveEvictionAtCapacity() {
    QcWorkerHeartbeatFence guard;
    expectStatus(tryAdmit(guard, "seed-initial", 7, 1000),
                 QcWorkerHeartbeatFenceStatus::kAdmitted, "容量测试初始准入");
    QcWorkerHeartbeatFenceTestPeer::seedLive(
        guard, 1000, kQcWorkerHeartbeatFenceMaxTrackedAccounts - 1);
    check(guard.trackedAccountCount() ==
              kQcWorkerHeartbeatFenceMaxTrackedAccounts,
          "已填满 256 行记账");

    expectStatus(tryAdmit(guard, "new-account", 7, 1001),
                 QcWorkerHeartbeatFenceStatus::kCapacityFull,
                 "满行时新账户被容量拒绝");
    check(guard.trackedAccountCount() ==
              kQcWorkerHeartbeatFenceMaxTrackedAccounts,
          "容量拒绝不驱逐活行");

    expectStatus(tryAdmit(guard, "seed-0", 7, 1001),
                 QcWorkerHeartbeatFenceStatus::kRefreshTooSoon,
                 "满行时活账户仍被自身间隔阻断");
    check(guard.trackedAccountCount() ==
              kQcWorkerHeartbeatFenceMaxTrackedAccounts,
          "活行未被新请求替换");

    expectStatus(tryAdmit(guard, "new-account", 7, 1000 + 30'000),
                 QcWorkerHeartbeatFenceStatus::kAdmitted,
                 "30s 后过期行可回收并准入");
    check(guard.trackedAccountCount() == 1, "回收过期行后只保留新准入");
}

void testSameAccountConcurrentGate() {
    QcWorkerHeartbeatFence guard;
    constexpr std::size_t kThreads = 8;
    std::vector<QcWorkerHeartbeatFenceResult> vResults(kThreads);
    std::vector<std::thread> vThreads;
    vThreads.reserve(kThreads);
    for (std::size_t nIndex = 0; nIndex < kThreads; ++nIndex) {
        vThreads.emplace_back([&guard, &vResults, nIndex]() {
            vResults[nIndex] =
                guard.tryAdmit(kProject, "same-account", 9, 5000);
        });
    }
    for (std::thread &thread : vThreads) thread.join();

    std::size_t nAdmitted = 0;
    for (const QcWorkerHeartbeatFenceResult &result : vResults) {
        if (result.admitted()) {
            ++nAdmitted;
        } else {
            check(result.m_eStatus ==
                      QcWorkerHeartbeatFenceStatus::kRefreshTooSoon,
                  "并发未获准者均为 30s 间隔拒绝");
        }
    }
    check(nAdmitted == 1, "同账户并发只放行一个");
    check(guard.trackedAccountCount() == 1, "同账户并发只记一行");
}

}  // namespace

int main() {
    testInvalidRequests();
    testWarmStartAndClockRegression();
    testExactInterval();
    testTokenBucketBurstAndRefill();
    testOldTermCannotReset();
    testHigherTermResets();
    testBoundsAndExpiry();
    testNoLiveEvictionAtCapacity();
    testSameAccountConcurrentGate();

    std::cout << "QC Worker 心跳准入保护：" << g_nChecks << " 项检查，失败 "
              << g_nFailures << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
