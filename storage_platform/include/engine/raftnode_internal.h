#pragma once

/**
 * @file raftnode_internal.h
 * @brief RaftNode 各实现文件共享的常量、计时 RAII 与标签/快照配置编解码。
 *
 * 约束：
 *   - 只供 `src/engine/raftnode*.cpp` 使用，不属于公开契约。
 *   - 这里的时间常量直接决定选举、复制与恢复的时序，改动即改变行为。
 */

#include "engine/raftnode.h"

#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <random>
#include <stdexcept>

#include "common/crypto.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"

namespace sp {
namespace engine {

namespace raftnode_internal {


constexpr int kElectionTimeoutMinMs = 300;
constexpr int kElectionTimeoutMaxMs = 600;
constexpr int kHeartbeatIntervalMs = 100;
// 快照安装未完成时的本地恢复重试间隔：避免每个 tick 都做全量恢复。
// 有上限、固定间隔；故障解除后在此间隔内自动完成恢复，无需人工重启。
constexpr int64_t kInstallRetryIntervalMs = 200;
// 并行复制的等待窗口：运输层自身有 100 ms 截止，调用方只等到多数派成功、全部结算或
// 身份作废。
//
// - 窗口取 500 ms：本机 fsync 抖动与并发 RPC 排队可能让一次 AppendEntries 超过运输层
//   截止；窗口过小会把正常写入误判为"未达多数派"（实测 300 ms 在 900 秒混合读写中仍出现
//   少量 503）。
// - 超时不影响正确性：迟到的应答仍由工作线程按单调规则合并，下一次 propose 或心跳继续
//   推进提交。
constexpr int64_t kReplicationWaitMs = 500;
// 本地容量等待与本条施加共用原有 1s 施加预算，不借用复制的 300ms 窗口。
constexpr int64_t kApplyWaitMs = 1000;
// 仅在 opt-in 精确核账时使用的有界等待：覆盖一次完整选举上限、复制窗口与本地施加。
// 不改正常 propose 的提交/施加截止。
constexpr int64_t kProposeReconcileWaitMs =
    2 * static_cast<int64_t>(kElectionTimeoutMaxMs) + kReplicationWaitMs + kApplyWaitMs;
// 每 peer 作业队列上限：极端过载（大量并发 propose × 慢 peer）时按"本轮未派发"
// 处理，由调用方按等待窗口结算，绝不让队列无限增长。慢 peer 的过期作业在出队时被
// 快速跳过（只对最新一轮真正发 RPC），队列实际维持在很小的规模。
constexpr size_t kMaxReplicationQueueJobsPerPeer = 64;
// 选举后立刻追加的空条目（Raft §5/§6）：只用于让新 Leader 在本任期推进
// commitIndex。状态机对未知 op 原样返回（见 DistributedEngine::applyCommand）。
const char *const kStrNoopCommand = "{\"op\":\"noop\"}";

// 被移除投票成员的收尾复制窗口（raft-membership 设计 §4.8/Q6）。
//
// - 默认 30 s，可经 SP_RAFT_EVICTION_WINDOW_MS 覆盖（100 ms 到 1 h）。
// - 窗口只影响"被移除者自知"（可诊断、可停机），不承担正确性；必须有界，避免一个永远
//   不响应的节点长期占用发送与重试。
// - 非法值回落默认而不是关闭收尾复制：配置错误不得静默去掉这一行为。
constexpr int64_t kDefaultEvictionWindowMs = 30000;
constexpr int64_t kMinEvictionWindowMs = 100;
constexpr int64_t kMaxEvictionWindowMs = 3600000;
const char *const kStrEvictionWindowEnv = "SP_RAFT_EVICTION_WINDOW_MS";

inline int64_t evictionWindowMsFromEnv() {
    const char *szValue = std::getenv(kStrEvictionWindowEnv);
    if (szValue == nullptr || *szValue == '\0') {
        return kDefaultEvictionWindowMs;
    }
    char *szEnd = nullptr;
    errno = 0;
    const long long llValue = std::strtoll(szValue, &szEnd, 10);
    if (errno != 0 || szEnd == szValue || *szEnd != '\0' ||
        llValue < kMinEvictionWindowMs || llValue > kMaxEvictionWindowMs) {
        logWarn("engine.raft_eviction_window_invalid",
                {{"env", kStrEvictionWindowEnv},
                 {"value", std::string(szValue)},
                 {"default_ms", kDefaultEvictionWindowMs}});
        return kDefaultEvictionWindowMs;
    }
    return static_cast<int64_t>(llValue);
}

// 旧 JSON 快照路径：成员配置随快照正文携带。MetaState 的恢复只读 format/data，额外顶层
// 键被忽略；旧二进制同样忽略它。
inline bool extractSnapshotConf(const std::string &strSnapshot, std::string &strConfJson,
                         std::string &strError) {
    strConfJson.clear();
    try {
        const Json jsSnapshot = parseJsonStrict(strSnapshot, "snapshot");
        if (!jsSnapshot.contains("membership_conf")) {
            return true;  // 旧快照：无 conf
        }
        strConfJson = canonicalJson(jsSnapshot.at("membership_conf"));
        RaftConfState conf;
        return parseConfStateJson(strConfJson, &conf, &strError);
    } catch (const std::exception &errorException) {
        strError = errorException.what();
        return false;
    }
}

inline bool injectSnapshotConf(std::string &strSnapshot, const RaftConfState &conf) {
    try {
        Json jsSnapshot = parseJsonStrict(strSnapshot, "snapshot");
        jsSnapshot["membership_conf"] = parseJsonStrict(encodeConfStateJson(conf), "conf");
        strSnapshot = dumpJson(jsSnapshot);
        return true;
    } catch (const std::exception &) {
        return false;
    }
}


// ---- 写路径可观测性 ----
// 标签只允许有界取值（common/metrics.h 的约束）：site 是下列固定枚举，peer 是集群
// 节点 ID（≤ 数十），op 是命令表里的算子名。绝不把项目/对象/文件 ID 拼进标签。
inline double elapsedSeconds(std::chrono::steady_clock::time_point tpStart) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - tpStart).count();
}

inline std::string siteLabel(const char *szSite) {
    return std::string("site=\"") + szSite + "\"";
}

inline std::string peerLabel(const std::string &strPeer) {
    return "peer=\"" + strPeer + "\"";
}

// m_mtxRaft 的取锁计时：等待与持有各一条直方图。
//
// - 用 RAII 统一采集：逐点手写起止时间会漏掉异常与早退路径，度量随即失真。
// - 只替换独占 std::lock_guard 的加锁点；需要提前 unlock 再 lock 的路径（maybeSnapshot
//   的锁外导出）手写同一对观测，不能套用本类。
class TimedRaftLock {
public:
    TimedRaftLock(std::mutex &mtxRaft, const char *szSite)
        : m_mtxRaft(mtxRaft),
          m_szSite(szSite),
          m_tpWaitStart(std::chrono::steady_clock::now()) {
        m_mtxRaft.lock();
        m_tpLocked = std::chrono::steady_clock::now();
        Metrics::instance().observeHistogram(
            "sp_raft_lock_wait_seconds", siteLabel(m_szSite),
            std::chrono::duration<double>(m_tpLocked - m_tpWaitStart).count());
    }
    // 提前释放：apply 契约要求不持 m_mtxRaft 调用，持锁路径先解锁。结算本段持锁时长；
    // 析构不再重复结算或解锁。
    void unlock() {
        if (!m_bLocked) {
            return;
        }
        Metrics::instance().observeHistogram(
            "sp_raft_lock_hold_seconds", siteLabel(m_szSite),
            std::chrono::duration<double>(std::chrono::steady_clock::now() - m_tpLocked).count());
        m_mtxRaft.unlock();
        m_bLocked = false;
    }
    ~TimedRaftLock() { unlock(); }
    TimedRaftLock(const TimedRaftLock &) = delete;
    TimedRaftLock &operator=(const TimedRaftLock &) = delete;

private:
    std::mutex &m_mtxRaft;
    const char *m_szSite;
    std::chrono::steady_clock::time_point m_tpWaitStart;
    std::chrono::steady_clock::time_point m_tpLocked;
    bool m_bLocked = true;
};

// 已持锁的作用域内计时（供需要 unlock/relock 的路径使用）：stop() 结算当前这段
// 持有（调用方必须在 unlock 前调用），restart() 在重新取锁后开启下一段，析构结算
// 最后一段。中间锁外的长耗时（如快照序列化）因此不会被算成持锁时间。
class RaftHoldTimer {
public:
    RaftHoldTimer(const char *szSite, std::chrono::steady_clock::time_point tpLocked)
        : m_szSite(szSite), m_tpLocked(tpLocked), m_bActive(true) {}
    ~RaftHoldTimer() { stop(); }
    RaftHoldTimer(const RaftHoldTimer &) = delete;
    RaftHoldTimer &operator=(const RaftHoldTimer &) = delete;
    void stop() {
        if (!m_bActive) {
            return;
        }
        Metrics::instance().observeHistogram("sp_raft_lock_hold_seconds", siteLabel(m_szSite),
                                             elapsedSeconds(m_tpLocked));
        m_bActive = false;
    }
    void restart(std::chrono::steady_clock::time_point tpLocked) {
        m_tpLocked = tpLocked;
        m_bActive = true;
    }

private:
    const char *m_szSite;
    std::chrono::steady_clock::time_point m_tpLocked;
    bool m_bActive;
};

// 命令对象是 {"op":"..."} 的 JSON；只做一次定位，不为度量做完整解析。op 名取自
// command.h 的命令表（有界，< 50），可直接作为标签。
inline std::string commandOpLabel(const std::string &strCommand) {
    const std::string strKey = "\"op\":\"";
    const size_t nPos = strCommand.find(strKey);
    if (nPos == std::string::npos) {
        return "unknown";
    }
    const size_t nBegin = nPos + strKey.size();
    const size_t nEnd = strCommand.find('"', nBegin);
    if (nEnd == std::string::npos) {
        return "unknown";
    }
    return strCommand.substr(nBegin, nEnd - nBegin);
}

// 只记录固定阶段的直方图；索引/命令名留在慢日志，不增加指标基数。
// CPU 和切换计数描述本线程，不把 wall time 直接解释为磁盘或 CPU 耗时。
class ApplyStageTimer {
public:
    ApplyStageTimer(const std::string &strNodeId, uint64_t u64Index,
                    const std::string &strOp, const char *szPhase)
        : m_strNodeId(strNodeId), m_u64Index(u64Index), m_strOp(strOp),
          m_szPhase(szPhase), m_tpStart(std::chrono::steady_clock::now()),
          m_bUsageValid(::getrusage(RUSAGE_THREAD, &m_usageStart) == 0) {}

    ~ApplyStageTimer() {
        const double dSeconds = elapsedSeconds(m_tpStart);
        Metrics::instance().observeHistogram(
            "sp_raft_apply_stage_seconds", std::string("phase=\"") + m_szPhase + "\"",
            dSeconds);
        if (dSeconds < 0.05) return;
        Json jsFields = {{"node_id", m_strNodeId}, {"index", m_u64Index},
                         {"op", m_strOp.substr(0, 96)}, {"phase", m_szPhase},
                         {"elapsed_ms", dSeconds * 1000.0}};
        struct rusage usageEnd {};
        if (m_bUsageValid && ::getrusage(RUSAGE_THREAD, &usageEnd) == 0) {
            const auto fnCpuMs = [](const struct rusage &usage) {
                return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) *
                           1000.0 +
                       static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) /
                           1000.0;
            };
            jsFields["thread_cpu_ms"] = fnCpuMs(usageEnd) - fnCpuMs(m_usageStart);
            jsFields["voluntary_switches"] = usageEnd.ru_nvcsw - m_usageStart.ru_nvcsw;
            jsFields["involuntary_switches"] = usageEnd.ru_nivcsw - m_usageStart.ru_nivcsw;
            jsFields["major_faults"] = usageEnd.ru_majflt - m_usageStart.ru_majflt;
        }
        logWarn("engine.raft_apply_stage_slow", jsFields);
    }

    ApplyStageTimer(const ApplyStageTimer &) = delete;
    ApplyStageTimer &operator=(const ApplyStageTimer &) = delete;

private:
    const std::string &m_strNodeId;
    uint64_t m_u64Index;
    const std::string &m_strOp;
    const char *m_szPhase;
    std::chrono::steady_clock::time_point m_tpStart;
    struct rusage m_usageStart {};
    bool m_bUsageValid;
};

}  // namespace raftnode_internal

}  // namespace engine
}  // namespace sp
