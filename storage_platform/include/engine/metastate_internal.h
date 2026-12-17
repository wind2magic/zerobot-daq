#pragma once

/**
 * @file metastate_internal.h
 * @brief MetaState 私有实现的共享头：列族名、值编解码、Impl 与导出句柄。
 *
 * metastate.cpp 按域拆出的多个编译单元共用这些定义。不属于公开契约，不得被 `engine/`
 * 之外包含。
 */

#include <rocksdb/db.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/metrics.h"
#include "engine/command.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/snapshotfile.h"

namespace sp {
namespace engine {

/**
 * @brief 元数据状态机全局互斥的取证封装。
 *
 * 记录等待时间，用于判断「单全局锁加读路径争用」是否构成瓶颈，以及分片锁或读写锁是否值得
 * 做。只加度量、不改语义：持锁区与不加度量的实现完全一致，不引入并发行为变化。指标名
 * `sp_metastate_mutex_wait_seconds`。
 */
class MetastateMutexLock {
public:
    explicit MetastateMutexLock(std::mutex &mtxLock) : m_lkGuard(mtxLock, std::defer_lock) {
        const auto tpStart = std::chrono::steady_clock::now();
        m_lkGuard.lock();
        Metrics::instance().observeHistogram(
            "sp_metastate_mutex_wait_seconds", "",
            std::chrono::duration<double>(std::chrono::steady_clock::now() - tpStart).count());
    }
    ~MetastateMutexLock() = default;
    MetastateMutexLock(const MetastateMutexLock &) = delete;
    MetastateMutexLock &operator=(const MetastateMutexLock &) = delete;

private:
    std::unique_lock<std::mutex> m_lkGuard;
};

namespace metastate_detail {

constexpr const char *kCfMeta = "meta";
constexpr const char *kCfPlacement = "placement";
// 占位列族：PG 副本列表由节点集合即时派生，当前没有任何键写入（store-design §2/§11）。
// 保留它只为兼容已存在的库：RocksDB 打开时必须列出既有 CF。
constexpr const char *kCfChunks = "chunks";
constexpr const char *kCfTasks = "tasks";
constexpr const char *kCfIdempotency = "idempotency";
// 第六个 CF：chunkref/ 反向索引独立成 CF，便于单独 compaction（目标规模约 4×10⁸ 条引用）。
// 固定 CF ID 为 1=meta、2=placement、3=chunks、4=tasks、5=idempotency、6=chunkrefs
// （§5.6 裁决，为 format:3 预留）。当前 v2 快照按 CF 名枚举，这些 ID 登记于此供 format:3
// 的二进制记录流使用。
//
// 不可降级：新增 CF 后旧二进制缺少该 CF 描述符，RocksDB 打开会失败。回滚需恢复升级前备份，
// 或做经验证的逆向迁移；只切回旧快照不足以回滚。
constexpr const char *kCfChunkRefs = "chunkrefs";

// 全部状态机 CF 的规范有序清单，Open 的 descriptors、快照导出与恢复的 CF 枚举共用。
// 顺序即固定 CF ID 顺序（§5.6 裁决）。
constexpr const char *const kVCfNames[] = {kCfMeta,        kCfPlacement, kCfChunks,
                                           kCfTasks,       kCfIdempotency,
                                           kCfChunkRefs};

// 反向索引值：小型 JSON。键已含全部寻址信息，值损坏时保守视为「存在引用」——与对损坏
// ChunkRef 的保守语义一致，点查只看键是否存在。
inline std::string chunkRefObjectValue(const std::string &strObjectId, uint32_t u32Index) {
    return dumpJson({{"owner_kind", kChunkRefOwnerObject},
                     {"owner_id", strObjectId},
                     {"index", u32Index}});
}


// 值编码用 JSON（复用 jsonutil）：键布局由 keycodec 固定，值编码不是设计约束；JSON 可读、
// 可演进，且避免手写转义出错。

inline std::string encodeObject(const ObjectRecord &record) {
    Json jsChunks = Json::array();
    for (const ChunkRef &ref : record.m_vChunks) {
        jsChunks.push_back({{"index", ref.m_u32Index},
                            {"chunk_id", ref.m_strChunkId},
                            {"length", ref.m_u64Length}});
    }
    return dumpJson({{"object_id", record.m_strObjectId},
                     {"tenant", record.m_strTenant},
                     {"size", record.m_u64Size},
                     {"chunk_count", record.m_u32ChunkCount},
                     {"version", record.m_u64Version},
                     {"state", objectStateName(record.m_eState)},
                     {"created_at_ms", record.i64CreatedAtMs},
                     {"commit_index", record.m_u64CommitIndex},
                     {"sha256", record.m_strSha256},
                     {"chunks", jsChunks}});
}

inline std::optional<ObjectRecord> decodeObject(const std::string &strData) {
    Json js;
    try {
        js = parseJsonStrict(strData, "ObjectRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    const auto optState = parseObjectState(js.value("state", ""));
    if (!optState.has_value()) {
        return std::nullopt;
    }
    ObjectRecord record;
    record.m_strObjectId = js.value("object_id", "");
    record.m_strTenant = js.value("tenant", "");
    record.m_u64Size = js.value("size", 0ULL);
    record.m_u32ChunkCount = js.value("chunk_count", 0U);
    record.m_u64Version = js.value("version", 0ULL);
    record.m_eState = *optState;
    record.i64CreatedAtMs = js.value("created_at_ms", int64_t{0});
    record.m_u64CommitIndex = js.value("commit_index", 0ULL);
    record.m_strSha256 = js.value("sha256", "");
    if (js.contains("chunks") && js["chunks"].is_array()) {
        for (const auto &jsChunk : js["chunks"]) {
            ChunkRef ref;
            ref.m_u32Index = jsChunk.value("index", 0U);
            ref.m_strChunkId = jsChunk.value("chunk_id", "");
            ref.m_u64Length = jsChunk.value("length", 0ULL);
            record.m_vChunks.push_back(ref);
        }
    }
    return record;
}

// 逐块代际水位编码：{generation, last_index, max_gc}。
//
// - 分配与写入路径推进 generation 与 last_index，但必须保留既有 max_gc：分配不得改动回收
//   水位，否则会丢回收信息，让预约判据退回「只看分配」（§5.7）。
// - max_gc 只在 delete_* 的 apply 内推进。
inline std::string encodeChunkGeneration(uint64_t u64Generation, uint64_t u64LastIndex,
                                  uint64_t u64MaxGc) {
    return dumpJson({{"generation", u64Generation},
                     {"last_index", u64LastIndex},
                     {"max_gc", u64MaxGc}});
}

inline std::string encodeChunk(const ChunkRecord &record) {
    return dumpJson({{"chunk_id", record.m_strChunkId},
                     {"length", record.m_u64Length},
                     {"sha256", record.m_strSha256},
                     {"pg_id", record.m_u32PgId},
                     {"desired_replicas", record.m_nDesiredReplicas},
                     {"generation", record.m_u64Generation},
                     {"placement_epoch", record.m_u64PlacementEpoch},
                     {"created_at_ms", record.m_i64CreatedAtMs},
                     {"state", chunkStateName(record.m_eState)},
                     {"replica_nodes", record.m_vReplicaNodes}});
}

inline std::optional<ChunkRecord> decodeChunk(const std::string &strData) {
    Json js;
    try {
        js = parseJsonStrict(strData, "ChunkRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    const auto optState = parseChunkState(js.value("state", ""));
    if (!optState.has_value()) {
        return std::nullopt;
    }
    ChunkRecord record;
    record.m_strChunkId = js.value("chunk_id", "");
    record.m_u64Length = js.value("length", 0ULL);
    record.m_strSha256 = js.value("sha256", "");
    record.m_u32PgId = js.value("pg_id", 0U);
    record.m_nDesiredReplicas = js.value("desired_replicas", kReplicaCount);
    record.m_u64Generation = js.value("generation", 0ULL);
    record.m_u64PlacementEpoch = js.value("placement_epoch", 0ULL);
    record.m_i64CreatedAtMs = js.value("created_at_ms", int64_t{0});
    record.m_eState = *optState;
    if (js.contains("replica_nodes") && js["replica_nodes"].is_array()) {
        record.m_vReplicaNodes = js["replica_nodes"].get<std::vector<std::string>>();
    }
    return record;
}

inline std::string encodeNode(const NodeRecord &record) {
    return dumpJson({{"node_id", record.m_strNodeId},
                     {"endpoint", record.m_strEndpoint},
                     {"state", record.m_strState},
                     {"voter", record.m_bVoter ? 1 : 0}});
}

inline std::optional<NodeRecord> decodeNode(const std::string &strData) {
    Json js;
    try {
        js = parseJsonStrict(strData, "NodeRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    NodeRecord record;
    record.m_strNodeId = js.value("node_id", "");
    record.m_strEndpoint = js.value("endpoint", "");
    record.m_strState = js.value("state", "ACTIVE");
    record.m_bVoter = js.value("voter", 1) != 0;
    return record;
}

inline std::string encodeTask(const TaskRecord &record) {
    return dumpJson({{"task_id", record.m_strTaskId},
                     {"kind", record.m_strKind},
                     {"pg_id", record.m_u32PgId},
                     {"chunk_id", record.m_strChunkId},
                     {"generation", record.m_u64Generation},
                     {"state", taskStateName(record.m_eState)},
                     {"owner_node", record.m_strOwnerNode},
                     {"source_node", record.m_strSourceNode},
                     {"attempts", record.m_nAttempts},
                     {"last_error", record.m_strLastError},
                     {"lease_expires_ms", record.i64LeaseExpiresMs},
                     {"updated_at_ms", record.i64UpdatedAtMs}});
}

inline std::optional<TaskRecord> decodeTask(const std::string &strData) {
    Json js;
    try {
        js = parseJsonStrict(strData, "TaskRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    const auto optState = parseTaskState(js.value("state", ""));
    if (!optState.has_value()) {
        return std::nullopt;
    }
    TaskRecord record;
    record.m_strTaskId = js.value("task_id", "");
    record.m_strKind = js.value("kind", "");
    record.m_u32PgId = js.value("pg_id", 0U);
    record.m_strChunkId = js.value("chunk_id", "");
    record.m_u64Generation = js.value("generation", 0ULL);
    record.m_eState = *optState;
    record.m_strOwnerNode = js.value("owner_node", "");
    record.m_strSourceNode = js.value("source_node", "");
    record.m_nAttempts = js.value("attempts", 0);
    record.m_strLastError = js.value("last_error", "");
    record.i64LeaseExpiresMs = js.value("lease_expires_ms", int64_t{0});
    record.i64UpdatedAtMs = js.value("updated_at_ms", int64_t{0});
    return record;
}

}  // namespace metastate_detail

struct MetaState::Impl {
    // RocksDB 用 shared_ptr：format:3 导出在锁外序列化期间持有同一 DB 的引用，保证 close()
    // 重置 Impl 引用时不会在导出进行中析构 DB 与迭代器。导出与 close、恢复的互斥另由
    // m_mtxExport 与 m_cvExport 门控（见 exportSnapshotFile）。
    std::shared_ptr<rocksdb::DB> m_upDb;
    std::map<std::string, rocksdb::ColumnFamilyHandle *> m_mapHandles;
    mutable std::mutex m_mtx;
    // 单实例导出门控：同一时刻至多一个文件式导出在途；close() 必须等它结束（涉及迭代器与
    // 句柄生命周期），恢复也不与导出并发。
    std::mutex m_mtxExport;
    std::condition_variable m_cvExport;
    bool m_bExportInFlight = false;
    bool m_bRestoreInFlight = false;
    // 测试缝（purge 复杂度回归）：scanRaw 与 scanGenericWithKeys 每访问一个键即自增。
    // 生产不读它；reset 与读取走 MetaState 的公开方法。
    uint64_t m_u64ScanEntries = 0;
    // 本地恢复代次（§4.1）：每次成功的快照恢复（JSON 或 format:3 文件）后自增。
    //
    // - 审计的本地游标以它为准：安装快照会整体替换索引的权威内容，跨过一次恢复的游标不再
    //   代表任何已证实的覆盖，必须废弃重扫。
    // - 纯本地量：不进状态机、不随快照迁移。
    uint64_t m_u64RestoreEpoch = 0;
    // 已应用命令版本水位，两个字段配合决定是否需要落盘，从而让重放幂等。
    //
    // - m_u64PendingCommandVersion：当前正在施加的命令的 cv，由 beginApplyCommand 设置、
    //   finalizeApplyCommand 清零。0 表示不在 apply 中，此时任何本地写入（离线引导、迁移）
    //   都不得顺带写水位键。
    // - m_u64PersistedCommandVersion：已落盘水位的镜像，0 表示键缺失，对外读取按基线 1。
    //   只由 apply 接受的命令抬高，apply 不读时钟与配置。
    uint64_t m_u64PendingCommandVersion = 0;
    uint64_t m_u64PersistedCommandVersion = 0;
    // 测试缝（同批性）：令下一条 applyBatch 落盘失败一次，用于断言「索引写与主记录同一
    // WriteBatch、失败整体不落盘」。生产恒为 false。
    bool m_bFailNextBatch = false;
    // 测试缝（恢复水位持久化）：令下一次 finalizeApplyCommand 的单独水位补写失败一次。
    bool m_bFailNextCommandVersionWrite = false;
    uint64_t m_u64BatchWrites = 0;
    // 测试缝（引用判定）：令下一条 scanGenericWithKeysChecked 读取失败一次，用于断言读取
    // 错误不得被当成没有引用，也就不得据此回收数据。生产恒为 false。
    bool m_bFailNextScan = false;
    // 测试缝：下一次 readRaw 键匹配该前缀时抛出存储读取异常一次（非空生效，命中后清空）。
    std::string m_strFailNextReadPrefix;
    // 测试缝（引用点查判定）：令第 N 次 hasKeyWithPrefixChecked 读取失败一次（0=关闭）。
    // 用于断言"已累计了前一条块删除计划后，第二条读取失败"必须整条命令不落盘。
    // 生产恒为 0。
    uint64_t m_u64FailPrefixCheckOnCall = 0;
    // 测试缝（引用点查判定）：为 true 时每次 hasKeyWithPrefixChecked 都读取失败，直到
    // 显式清零。用于在真实 Raft 重放循环里保持"已提交未施加"的窗口。生产恒为 false。
    bool m_bFailPrefixChecks = false;
    // 测试缝：上次 format:3 导出的记录条数与字节数，用于断言导出路径不构造整份内存 JSON
    // （规模与 snapshotJson 分离）。生产不读。
    uint64_t m_u64LastExportRecords = 0;
    uint64_t m_u64LastExportBytes = 0;
    // 测试缝（§5.6.4 分批恢复中途崩溃的模拟）：每提交一批调用，返回 false 表示模拟该批后
    // 崩溃。生产为空。
    std::function<bool(uint64_t)> m_fnRestoreBatchHook;
    // 派生索引完整性：package 与 conversion 分别维护。开库时按「已被 apply 事务性维护」视为
    // 完成；任何整体恢复先置未知，只有确定性重建成功后才重新发布。未发布时消费者走主记录
    // 回退。
    bool m_bPkgIndexComplete = true;
    bool m_bConvIndexComplete = true;
    // 不可变快照文件的保留引用登记表：释放导出互斥门不等于释放文件。
    //
    // 同一时刻只有一个导出在途，但「已完成未发布」的导出与运行中的发送任务可以并存，
    // 因此文件生命周期由引用计数表达，不由导出门或路径字符串表达。
    SnapshotFileRegistry m_registry;
    // 单请求一致读门控：close() 必须等所有 ReadSnapshotState 析构后才删除 CF 句柄。
    // 读句柄只持有 DB shared_ptr 与 Snapshot，不持 m_mtx，因此不阻塞通用写入。
    std::mutex m_mtxRead;
    std::condition_variable m_cvRead;
    std::size_t m_nReadSnapshots = 0;
    bool m_bClosing = false;
};

/**
 * @brief `MetaStateReadSnapshot` 的实际持有物；析构时释放 Snapshot 并退出 close 读门控。
 */
struct ReadSnapshotState {
    MetaState::Impl *m_pImpl = nullptr;
    std::shared_ptr<rocksdb::DB> m_pDb;
    const rocksdb::Snapshot *m_pSnapshot = nullptr;
    uint64_t m_u64RestoreEpoch = 0;
    uint64_t m_u64CommitIndex = 0;
    uint64_t m_u64Term = 0;
    bool m_bReleased = false;

    ~ReadSnapshotState() {
        if (m_bReleased) return;
        m_bReleased = true;
        if (m_pDb != nullptr && m_pSnapshot != nullptr) {
            m_pDb->ReleaseSnapshot(m_pSnapshot);
        }
        if (m_pImpl == nullptr) return;
        // 必须在同一临界区内递减并 notify，且解锁后不再解引用 Impl：
        // close() 看到计数归零后可能立即析构 Impl。
        std::lock_guard<std::mutex> lkRead(m_pImpl->m_mtxRead);
        if (m_pImpl->m_nReadSnapshots > 0) --m_pImpl->m_nReadSnapshots;
        m_pImpl->m_cvRead.notify_all();
    }
};


/**
 * @brief 两阶段导出句柄：捕获的 RocksDB Snapshot 与边界。
 *
 * 析构时释放 Snapshot 与「导出在途」门控，因此 MetaState::close 能等到它结束。嵌套在
 * MetaState 内以访问私有 Impl。
 */
struct MetaState::ExportHandle : SnapshotExportHandle {
    Impl *m_pImpl = nullptr;
    std::shared_ptr<rocksdb::DB> m_pDb;
    const rocksdb::Snapshot *m_pSnapshot = nullptr;
    uint64_t m_u64SnapshotIndex = 0;
    uint64_t m_u64SnapshotTerm = 0;
    uint64_t m_u64CommitIndex = 0;
    uint64_t m_u64MaxCommandVersion = 0;
    uint64_t m_u64MetaTerm = 0;
    // 本次导出产出文件的保留引用（§5.2）：文件已 durable、描述符尚未发布期间，必须由引用
    // 而不是路径来保护它。
    SnapshotFileLease m_lease;
    // 幂等标志：RaftNode 会在重取 Raft 锁之前显式释放导出门（§5.1），析构只是兜底。
    bool m_bGateReleased = false;
    // P4 2C2b：作用域（激活专用）导出的一次性消费标记。只在测试入口被置位；
    // 普通路径从不读写它，因此普通语义完全不受影响。
    bool m_bScopedFinishAttempted = false;

    void releaseExportGate() override {
        if (m_bGateReleased || m_pImpl == nullptr) {
            return;
        }
        m_bGateReleased = true;
        std::lock_guard<std::mutex> lkExport(m_pImpl->m_mtxExport);
        m_pImpl->m_bExportInFlight = false;
        m_pImpl->m_cvExport.notify_all();
    }
    SnapshotFileLease takeFileRetention() override { return std::move(m_lease); }

    ~ExportHandle() override {
        if (m_pDb != nullptr && m_pSnapshot != nullptr) {
            m_pDb->ReleaseSnapshot(m_pSnapshot);
        }
        releaseExportGate();
    }
};
// 水位值编码：{"max_command_version": N}。与其余记录一样用 JSON，可读、可演进。
inline std::string encodeMaxCommandVersion(uint64_t u64Version) {
    return dumpJson({{"max_command_version", u64Version}});
}

// 解析水位值；缺字段或损坏返回基线。缺键按 cv=1 处理，绝不按二进制当前支持的版本。
inline uint64_t decodeMaxCommandVersion(const std::string &strValue) {
    try {
        return parseJsonStrict(strValue, "max_command_version")
            .value("max_command_version", cmd::kCommandVersionBaseline);
    } catch (const std::exception &) {
        return cmd::kCommandVersionBaseline;
    }
}


}  // namespace engine
}  // namespace sp
