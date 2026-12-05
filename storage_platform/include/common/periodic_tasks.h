#pragma once

/**
 * @file periodic_tasks.h
 * @brief 固定间隔执行后台任务的线程集合。
 *
 * 约束：
 *   - 每项任务独占一个线程并独立计时，间隔以上一轮开始执行的时刻为起点。
 *   - stop() 只能打断等待；已开始的任务须自行遵守其 I/O 超时与停止契约。
 */

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

namespace sp {
/**
 * @brief 一组按固定间隔执行的任务，每项任务一个 jthread。
 * @note 析构调用 stop()；任务体抛出的异常交给各自的 fnError 处理。
 */
class PeriodicTasks {
public:
    ~PeriodicTasks() { stop(); }
    /**
     * @brief 注册任务并立即启动其线程。
     * @param durationPeriod 相邻两轮的间隔，起点为上一轮开始执行的时刻。
     * @param fnTask         任务体。
     * @param fnError        任务体抛出异常时的回调，不接收异常对象。
     */
    void add(std::chrono::milliseconds durationPeriod, std::function<void()> fnTask,
             std::function<void()> fnError) {
        m_vThreads.emplace_back([durationPeriod, fnTask = std::move(fnTask),
                                fnError = std::move(fnError)](std::stop_token tokenStop) {
            std::mutex mtxWait;
            std::condition_variable_any cvWait;
            while (!tokenStop.stop_requested()) {
                const auto tpNext = std::chrono::steady_clock::now() + durationPeriod;
                try { fnTask(); } catch (...) { fnError(); }
                std::unique_lock<std::mutex> lkWait(mtxWait);
                cvWait.wait_until(lkWait, tokenStop, tpNext, [] { return false; });
            }
        });
    }
    /**
     * @brief 请求停止并 join 全部任务线程。
     * @note 阻塞至最后一个任务退出；重复调用无副作用。
     */
    void stop() {
        for (auto &threadTask : m_vThreads) threadTask.request_stop();
        for (auto &threadTask : m_vThreads) if (threadTask.joinable()) threadTask.join();
        m_vThreads.clear();
    }
private:
    std::vector<std::jthread> m_vThreads;
};
}  // namespace sp
