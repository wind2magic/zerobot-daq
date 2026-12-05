#pragma once

/**
 * @file workers.h
 * @brief 有界文件任务线程池。
 *
 * 约束：
 *   - 合并、整文件校验等重磁盘 I/O 在此执行，不占用网络接入线程。
 *   - 队列满时快速失败：submit 返回 false，run 抛 503 queue_full，不排队等待。
 */

#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <thread>
#include <vector>

#include "common/error.h"

namespace sp {

/** @brief 固定线程数、固定队列上限的文件任务池。 */
class Workers {
public:
    /**
     * @brief 启动工作线程。
     * @param nCount    工作线程数。
     * @param nMaxQueue 队列长度上限。
     */
    Workers(int nCount, int nMaxQueue);
    ~Workers();
    Workers(const Workers &) = delete;
    Workers &operator=(const Workers &) = delete;

    /**
     * @brief 提交任务，不等待结果。
     * @return 队列已满或已停止返回 false，任务不会执行。
     */
    bool submit(std::function<void()> fnTask);
    /**
     * @brief 提交任务并等待结果。
     * @throws err::queueFull（503 queue_full）：队列已满。
     * @note 任务体抛出的异常经 future 在调用线程重新抛出。
     */
    template <typename T>
    T run(std::function<T()> fnTask) {
        auto upPromise = std::make_shared<std::promise<T>>();
        std::future<T> future = upPromise->get_future();
        const bool bAccepted = submit([upPromise, fnTask] {
            try {
                upPromise->set_value(fnTask());
            } catch (...) {
                upPromise->set_exception(std::current_exception());
            }
        });
        if (!bAccepted) {
            throw err::queueFull("文件任务队列已满");
        }
        return future.get();
    }

    /** @brief 当前排队等待执行的任务数。 */
    size_t queueLength() const;
    /**
     * @brief 置停止标志并唤醒全部线程。
     * @note 不阻塞等待线程退出；join 在析构中完成，可重复调用。
     */
    void stop();

private:
    void workerLoop();

    mutable std::mutex m_mtxQueue;
    std::condition_variable m_cvTask;
    std::queue<std::function<void()>> m_queueTasks;
    std::vector<std::thread> m_vThreads;
    size_t m_nMaxQueue;
    bool m_bStop = false;
};

}  // namespace sp