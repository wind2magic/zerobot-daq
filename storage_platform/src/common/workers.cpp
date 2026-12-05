/**
 * @file workers.cpp
 * @brief 有界文件任务线程池的调度循环与提交入口。
 *
 * 约束：
 *   - 线程数由构造参数 nCount 决定，运行期不再扩容；队列上限为 nMaxQueue 条。
 *   - 队列满或已停止时 submit 返回 false，由调用方转 503 queue_full（见 common/workers.h）。
 *   - 任务的业务异常由提交方经 promise 取回，workerLoop 只兜底，避免线程因异常退出。
 */

#include "common/workers.h"

namespace sp {

Workers::Workers(int nCount, int nMaxQueue) : m_nMaxQueue(static_cast<size_t>(nMaxQueue)) {
    m_vThreads.reserve(static_cast<size_t>(nCount));
    // 线程在构造期启动并立即阻塞在条件变量上，提交方无须等待就绪。
    for (int nIndex = 0; nIndex < nCount; ++nIndex) {
        m_vThreads.emplace_back([this] { workerLoop(); });
    }
}

Workers::~Workers() {
    // 先置停止位并唤醒，再逐个 join；仍有排队任务时会被 workerLoop 取完再退出。
    stop();
    for (auto &threadWorker : m_vThreads) {
        if (threadWorker.joinable()) {
            threadWorker.join();
        }
    }
}

void Workers::workerLoop() {
    for (;;) {
        std::function<void()> fnTask;
        {
            std::unique_lock<std::mutex> lkQueue(m_mtxQueue);
            m_cvTask.wait(lkQueue, [this] { return m_bStop || !m_queueTasks.empty(); });
            // 停止后仍把已入队的任务执行完，避免调用方已拿到 future 却永远等不到结果。
            if (m_queueTasks.empty()) {
                if (m_bStop) {
                    return;
                }
                continue;
            }
            fnTask = std::move(m_queueTasks.front());
            m_queueTasks.pop();
        }
        try {
            fnTask();
        } catch (...) {
            // 任务异常通过 promise 传递；此处兜底避免线程退出。
        }
    }
}

// 入队一条任务。
//
// - 停止位与队列长度在同一把锁内判断，避免 stop 之后仍接受新任务。
// - 返回 false 表示未入队：调用方负责转换成 503 或降级，本函数不阻塞。
bool Workers::submit(std::function<void()> fnTask) {
    {
        std::lock_guard<std::mutex> lkQueue(m_mtxQueue);
        if (m_bStop || m_queueTasks.size() >= m_nMaxQueue) {
            return false;
        }
        m_queueTasks.push(std::move(fnTask));
    }
    m_cvTask.notify_one();
    return true;
}

size_t Workers::queueLength() const {
    std::lock_guard<std::mutex> lkQueue(m_mtxQueue);
    return m_queueTasks.size();
}

void Workers::stop() {
    // 只置位并广播，不阻塞等待线程退出；join 由析构函数完成，可重复调用。
    {
        std::lock_guard<std::mutex> lkQueue(m_mtxQueue);
        m_bStop = true;
    }
    m_cvTask.notify_all();
}

}  // namespace sp