/**
 * @file raftlog.cpp
 * @brief Raft 日志与硬状态的持久化：追加、截断、压缩、快照与恢复。
 *
 * 约束：
 *   - term 与 vote 在同一批内落盘，恢复时先校验，再对外提供。
 *   - 日志区间 (snapshot_index, last_index] 是唯一可重放范围。
 *   - 写入路径维护"仍存在的配置条目索引"，供离线诊断 O(1) 判定降级阻断。
 */

#include "engine/raftlog.h"

#include <rocksdb/db.h>
#include <rocksdb/flush_block_policy.h>
#include <rocksdb/options.h>
#include <rocksdb/table.h>
#include <rocksdb/write_batch.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include "common/crypto.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "engine/keycodec.h"
#include "engine/lineage_activation_binding.h"
#include "engine/lineage_activation_snapshot.h"

namespace sp {
namespace engine {
namespace {

// 测试缝：令下一次"确认处置"整批落盘失败一次。离线处置入口每次新建
// RaftLog，因此这里用进程级一次性开关，而不是实例成员。
std::atomic<bool> g_bFailNextAdminQueueAckForTest{false};

constexpr char kKeyCurrentTerm[] = "current_term";
constexpr char kKeyVotedFor[] = "voted_for";
constexpr char kKeySnapshot[] = "snapshot";
// format:3 快照描述符：值 = {"path":…,"bytes":N,"sha256":…,"index":I,
// "term":T,"commit_index":C}。Raft 库不再保存整份正文，只保存文件描述符与边界。
constexpr char kKeySnapshotFile[] = "snapshot_file";
// 本机历史锚点（B1.2 显式局部路径）：值 = {"version":1,"boundary_index":I,"boundary_term":T,
// "snapshot_sha256":H,"conf":{…}}。只有 saveSnapshotWithHistoricalAnchor 写它；旧路径同批删除。
// 它是**本机**可证记录，不随快照传输，也不代表跨主机/跨版本可转移。
constexpr char kKeySnapshotHistoryAnchor[] = "snapshot_history_anchor_v1";
// 已提交索引：重启后必须据此重放快照之后的日志（见 RaftNode::start）。
// 只靠快照边界恢复会让"快照生成后提交的条目"永不生效；重启即静默回退。
constexpr char kKeyCommitIndex[] = "commit_index";
// 已应用索引：状态机已吃进的最后一条日志序号。重启只重放它之后的条目。
constexpr char kKeyLastApplied[] = "last_applied";
// 快照安装标记：一次安装已持久化正文与边界、但状态机尚未确认完成。
// 值 = {"index":I,"term":T,"sha256":H}。存在即表示重启时必须先重入安装恢复。
constexpr char kKeySnapshotInstall[] = "snapshot_install_marker";
// 成员配置：值 = {"conf_index":I,"committed_index":C,
// "voters":[…],"learners":[…] }。键不存在 = 旧库，首次启动由 CLUSTER_NODES 播种。
constexpr char kKeyConfState[] = "conf_state";
// 配置条目索引（降级阻断判据的诊断面）：值 =
// {"covered_upto":L,"covered_term":T,"indexes":[i,…]}。
// indexes = 仍存在于日志中的、载荷含 raft_conf 的条目索引（升序去重）；covered_upto =
// 上述集合已覆盖到的日志索引（水位），covered_term = 该水位条目的任期（水位为快照边界
// 时即快照任期）。写入/截断/快照与日志变更在同一 sync 批次里更新，因此"键存在"即
// 代表集合已覆盖到水位，诊断可 O(1) 判定而不必扫描日志区间。
// 键不存在、或水位与日志前缀不再对应（见 verifyConfEntryTrackingLocked）= 本版本之前
// 写入的数据目录/别的版本改写过的日志，open() 首次补齐或重扫。
constexpr char kKeyConfEntryIndexes[] = "conf_entry_indexes";
// 持久化成员变更 admin_op_id 去重表（有界 FIFO，不随日志压缩清理）。
constexpr char kKeyMembershipHandoffs[] = "membership_handoffs";
constexpr size_t kMaxMembershipHandoffs = 1024;

// phase 只取固定调用点；计量同步 RocksDB 写入，不把队列等待误算为磁盘耗时。
void observeRaftPersist(const std::string &strNodeId, const char *szPhase,
                        std::chrono::steady_clock::time_point tpStart) {
    const double dSeconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - tpStart).count();
    Metrics::instance().observeHistogram("sp_raft_log_persist_seconds",
                                         std::string("phase=\"") + szPhase + "\"", dSeconds);
    if (dSeconds >= 0.05) {
        logWarn("engine.raft_log_persist_slow",
                {{"node_id", strNodeId}, {"phase", szPhase}, {"elapsed_ms", dSeconds * 1000.0}});
    }
}

// 默认按大小分块允许“尚未接近 4KiB 的小块 + 下一个 MB 级值”共块
//
// - v2 快照因此会把旁边的日志/元数据变成大块读取，超过 block cache 后每次点读都重新pread
// 整份正文。
// - 大值入块前先冲掉非空块；大值之后默认 size 策略会立即分块。
// - 仅改变标准 SST的分块边界，不改变键、值、CF 或快照/升级格式，旧读者可直接打开。
class RaftLogFlushBlockPolicy final : public rocksdb::FlushBlockPolicy {
public:
    RaftLogFlushBlockPolicy(const rocksdb::BlockBasedTableOptions &options,
                           const rocksdb::BlockBuilder &builder)
        : m_u64BlockSize(options.block_size),
          m_upDefault(rocksdb::FlushBlockBySizePolicyFactory().NewFlushBlockPolicy(
              options, builder)),
          m_upNonempty(rocksdb::FlushBlockBySizePolicyFactory::NewFlushBlockPolicy(
              1, 0, builder)) {}

    bool Update(const rocksdb::Slice &key, const rocksdb::Slice &value) override {
        return value.size() >= m_u64BlockSize ? m_upNonempty->Update(key, value)
                                             : m_upDefault->Update(key, value);
    }

private:
    uint64_t m_u64BlockSize;
    std::unique_ptr<rocksdb::FlushBlockPolicy> m_upDefault;
    std::unique_ptr<rocksdb::FlushBlockPolicy> m_upNonempty;
};

class RaftLogFlushBlockPolicyFactory final : public rocksdb::FlushBlockPolicyFactory {
public:
    const char *Name() const override { return "RaftLogFlushBlockPolicyFactory"; }
    rocksdb::FlushBlockPolicy *NewFlushBlockPolicy(
        const rocksdb::BlockBasedTableOptions &options,
        const rocksdb::BlockBuilder &builder) const override {
        return new RaftLogFlushBlockPolicy(options, builder);
    }
};

// - 测试缝：日志条目读取计数（点读与索引补齐扫描各计一次）。进程级而非实例级
// - inspect-state 在内部自建 RaftLog，测试拿不到实例。生产不读该值。
std::atomic<uint64_t> g_u64EntryReads{0};

// - 日志条目键：log/<大端 uint64 index>，保证按 index 顺序扫描。
std::string logKey(uint64_t u64Index) {
    return "log/" + encodeUint64(u64Index);
}

// 日志键按大端索引排序
//
// - 逐条迭代删除不仅是 O(日志条数)，越过末条时还可能读到紧邻的 MB 级 snapshot 数据块，在 Raft
// 锁内阻塞复制ACK。
// - log0 是整个 log/ 前缀的严格上界，不触碰元数据。
void deleteSnapshotLogRange(rocksdb::WriteBatch &batch, uint64_t u64Index,
                            bool bDiscardSuffix) {
    const std::string strEnd = bDiscardSuffix ||
                                      u64Index == std::numeric_limits<uint64_t>::max()
                                  ? std::string("log0")
                                  : logKey(u64Index + 1);
    batch.DeleteRange(logKey(0), strEnd);
}

void observeSnapshotPersistPhase(const char *szFormat, const char *szPhase,
                                 std::chrono::steady_clock::time_point tpStart) {
    Metrics::instance().observeHistogram(
        "sp_raft_snapshot_persist_duration_seconds",
        std::string("format=\"") + szFormat + "\",phase=\"" + szPhase + "\"",
        std::chrono::duration<double>(std::chrono::steady_clock::now() - tpStart).count());
}

// - 所有 log/<index> 的上界键（index 全 0xFF）。SeekForPrev 到它即可定位最后
// 一条日志，且不会落到 snapshot/voted_for 这些排序在 "log/" 之后的元数据键上。
std::string logUpperBound() { return "log/" + std::string(8, '\xff'); }

bool isLogKey(const rocksdb::Slice &sliceKey) {
    return sliceKey.size() == 12 && std::memcmp(sliceKey.data(), "log/", 4) == 0;
}

// - 配置条目索引键的值：{"covered_upto":L,"covered_term":T,"indexes":[…]}。
// - 调用方保证 indexes 升序去重、covered_term 是水位条目的真实任期。
std::string encodeConfEntryIndexes(const std::vector<uint64_t> &vIndexes,
                                   uint64_t u64CoveredUpto, uint64_t u64CoveredTerm) {
    Json jsIndexes = Json::array();
    for (const uint64_t u64Index : vIndexes) {
        jsIndexes.push_back(u64Index);
    }
    return dumpJson({{"covered_upto", u64CoveredUpto},
                     {"covered_term", u64CoveredTerm},
                     {"indexes", jsIndexes}});
}

// - 把索引集合写进批次：与日志条目/边界同一 WriteBatch 落盘，崩溃时不会出现
// "日志里已有配置条目、索引却没记"的漏判窗口。
void putConfEntryIndexes(rocksdb::WriteBatch &batch,
                         const std::vector<uint64_t> &vIndexes, uint64_t u64CoveredUpto,
                         uint64_t u64CoveredTerm) {
    batch.Put(kKeyConfEntryIndexes,
              encodeConfEntryIndexes(vIndexes, u64CoveredUpto, u64CoveredTerm));
}

// - 配置条目判定：与 RaftNode::isConfPayload 的快速排除同一字面量。这里刻意只做
// 子串判断（不解析 JSON）；与旧实现的逐条扫描判据完全相同，避免"优化后判据更严"
// 悄悄改变降级结论；误判只会落在"保守阻断"一侧。
bool payloadLooksLikeConfEntry(const std::string &strPayload) {
    return strPayload.find("raft_conf") != std::string::npos;
}

std::string encodeMembershipHandoffsJson(
    const std::map<std::string, RaftLog::MembershipHandoffEntry> &mapEntries,
    uint64_t u64NextSeq) {
    Json jsEntries = Json::array();
    for (const auto &[strKey, entry] : mapEntries) {
        (void)strKey;
        jsEntries.push_back({{"admin_op_id", entry.m_strAdminOpId},
                             {"payload_digest", entry.m_strPayloadDigest},
                             {"assigned_conf_index", entry.m_u64AssignedConfIndex},
                             {"seq", entry.m_u64Seq}});
    }
    return dumpJson({{"next_seq", u64NextSeq}, {"entries", jsEntries}});
}

bool parseMembershipHandoffsJson(
    std::string_view vJson,
    std::map<std::string, RaftLog::MembershipHandoffEntry> &mapEntries,
    uint64_t &u64NextSeq) {
    mapEntries.clear();
    u64NextSeq = 1;
    try {
        const Json js = parseJsonStrict(vJson, "membership_handoffs");
        if (!js.is_object() || !js.contains("entries") || !js.at("entries").is_array()) {
            return false;
        }
        uint64_t u64MaxSeq = 0;
        for (const Json &jsItem : js.at("entries")) {
            if (!jsItem.is_object()) continue;
            RaftLog::MembershipHandoffEntry rec;
            rec.m_strAdminOpId = jsItem.value("admin_op_id", std::string());
            rec.m_strPayloadDigest = jsItem.value("payload_digest", std::string());
            rec.m_u64AssignedConfIndex = jsItem.value("assigned_conf_index", uint64_t{0});
            rec.m_u64Seq = jsItem.value("seq", uint64_t{0});
            if (rec.m_strAdminOpId.empty() || rec.m_strPayloadDigest.empty()) continue;
            u64MaxSeq = std::max(u64MaxSeq, rec.m_u64Seq);
            mapEntries[rec.m_strAdminOpId] = std::move(rec);
        }
        const uint64_t u64ParsedNext = js.value("next_seq", uint64_t{1});
        u64NextSeq = std::max(u64ParsedNext, u64MaxSeq + 1);
        return true;
    } catch (const std::exception &) {
        mapEntries.clear();
        u64NextSeq = 1;
        return false;
    }
}

void upsertMembershipHandoffMap(
    std::map<std::string, RaftLog::MembershipHandoffEntry> &mapEntries,
    uint64_t &u64NextSeq, const std::string &strAdminOpId,
    const std::string &strPayloadDigest, uint64_t u64AssignedConfIndex) {
    if (strAdminOpId.empty() || strPayloadDigest.empty()) return;
    auto iterExisting = mapEntries.find(strAdminOpId);
    if (iterExisting != mapEntries.end()) {
        if (iterExisting->second.m_strPayloadDigest == strPayloadDigest) {
            iterExisting->second.m_u64AssignedConfIndex = u64AssignedConfIndex;
            iterExisting->second.m_u64Seq = u64NextSeq++;
        }
        return;
    }
    while (mapEntries.size() >= kMaxMembershipHandoffs) {
        auto iterOldest = mapEntries.begin();
        for (auto iter = mapEntries.begin(); iter != mapEntries.end(); ++iter) {
            if (iter->second.m_u64Seq < iterOldest->second.m_u64Seq) {
                iterOldest = iter;
            }
        }
        mapEntries.erase(iterOldest);
    }
    RaftLog::MembershipHandoffEntry entry;
    entry.m_strAdminOpId = strAdminOpId;
    entry.m_strPayloadDigest = strPayloadDigest;
    entry.m_u64AssignedConfIndex = u64AssignedConfIndex;
    entry.m_u64Seq = u64NextSeq++;
    mapEntries[strAdminOpId] = std::move(entry);
}

bool extractConfHandoffMeta(const std::string &strPayload, std::string &strAdminOpId,
                            std::string &strPayloadDigest,
                            uint64_t &u64AssignedConfIndex) {
    if (strPayload.find("\"handoff\"") == std::string::npos) return false;
    try {
        const Json js = parseJsonStrict(strPayload, "raft_conf_handoff");
        if (!js.is_object() || js.value("op", std::string()) != "raft_conf" ||
            !js.contains("handoff") || !js.at("handoff").is_object()) {
            return false;
        }
        const Json &jsHandoff = js.at("handoff");
        strAdminOpId = jsHandoff.value("admin_op_id", std::string());
        strPayloadDigest = jsHandoff.value("payload_digest", std::string());
        if (jsHandoff.contains("conf_index") && jsHandoff.at("conf_index").is_number_unsigned()) {
            u64AssignedConfIndex = jsHandoff.at("conf_index").get<uint64_t>();
        }
        return !strAdminOpId.empty() && !strPayloadDigest.empty();
    } catch (const std::exception &) {
        return false;
    }
}

// - "前缀 + 大端 uint64 序号"的键解析：大端保证前缀内字典序 == 数值序，因此前缀扫描
// 即按序号升序返回。队列、诊断、归档三个族共用同一形状，只是前缀不同。
bool parseSeqKey(const rocksdb::Slice &sliceKey, const char *szPrefix, uint64_t &u64Seq) {
    const size_t nPrefixLen = std::strlen(szPrefix);
    if (sliceKey.size() != nPrefixLen + 8 ||
        std::memcmp(sliceKey.data(), szPrefix, nPrefixLen) != 0) {
        return false;
    }
    const auto optSeq = decodeUint64(sliceKey.ToString().substr(nPrefixLen));
    if (!optSeq.has_value()) {
        return false;
    }
    u64Seq = *optSeq;
    return true;
}

// - 引导命令队列键：admin_queue/<大端 uint64 序号>。键空间与 log/ 不重叠，也不在日志
// 压缩的删除范围内。
bool parseAdminQueueKey(const rocksdb::Slice &sliceKey, uint64_t &u64Seq) {
    return parseSeqKey(sliceKey, kRaftAdminQueuePrefix, u64Seq);
}

// 读单键并把"键不存在"与"读失败"分开
//
// - 二者对调用方含义完全不同：不存在是可用作判据的事实（幂等分支），读失败必须报错
// 把它当不存在会让离线处置把读不到的内容当成已ACK。
// - 日志只带序号（键尾是大端 uint64，直接打印会混入非 UTF-8 字节）。
std::optional<std::string> getKeyDistinguishingNotFound(rocksdb::DB &db,
                                                        const std::string &strKey,
                                                        uint64_t u64Seq,
                                                        const std::string &strLogKey,
                                                        const std::string &strNodeId,
                                                        bool *pbReadError) {
    if (pbReadError != nullptr) {
        *pbReadError = false;
    }
    std::string strValue;
    const rocksdb::Status status = db.Get(rocksdb::ReadOptions(), strKey, &strValue);
    if (status.ok()) {
        return strValue;
    }
    if (status.IsNotFound()) {
        return std::nullopt;
    }
    if (pbReadError != nullptr) {
        *pbReadError = true;
    }
    logWarn(strLogKey, {{"node_id", strNodeId}, {"seq", u64Seq}, {"error", status.ToString()}});
    return std::nullopt;
}

// - 前缀扫描某个"前缀 + 大端序号"族，按序号升序返回最多 nMaxCount 条（键不存在即空）。
std::vector<std::pair<uint64_t, std::string>> listSeqEntriesForKey(
    rocksdb::DB &db, const char *szPrefix, int nMaxCount) {
    std::vector<std::pair<uint64_t, std::string>> vOut;
    if (nMaxCount <= 0) {
        return vOut;
    }
    const size_t nPrefixLen = std::strlen(szPrefix);
    std::unique_ptr<rocksdb::Iterator> upIter(db.NewIterator(rocksdb::ReadOptions()));
    for (upIter->Seek(std::string(szPrefix)); upIter->Valid(); upIter->Next()) {
        const rocksdb::Slice key = upIter->key();
        if (key.size() < nPrefixLen || std::memcmp(key.data(), szPrefix, nPrefixLen) != 0) {
            break;  // 越过该前缀：后续键不属于本族
        }
        uint64_t u64Seq = 0;
        if (!parseSeqKey(key, szPrefix, u64Seq)) {
            continue;
        }
        vOut.emplace_back(u64Seq, upIter->value().ToString());
        if (static_cast<int>(vOut.size()) >= nMaxCount) {
            break;
        }
    }
    return vOut;
}

}  // namespace

struct RaftLog::Impl {
    std::unique_ptr<rocksdb::DB> m_upDb;
    mutable std::mutex m_mtx;
    // - 独立的 applied 写入序列；close、open 和快照安装收尾同时排斥该序列。
    std::mutex m_mtxApplied;
    std::function<void()> m_fnLastAppliedBeforePersist;
    std::function<bool()> m_fnAppendBeforePersist;
    // RocksDB 独占本库；打开时从真实日志重建
    //
    // - 不在热路径反复创建尾部迭代器：v2 大快照与小键同库时，尾部 seek 会读取包含快照正文的 SST
    // 数据块，造成与日志条数无关的 MB 级读取放大。
    uint64_t m_u64LastIndex = 0;
    bool m_bLastIndexKnown = false;
    // - 测试缝：让下一次诊断落盘 / 队列删除失败一次（生产恒为 false）。
    bool m_bFailNextAdminQueueStatusPut = false;
    bool m_bFailNextAdminQueueRemove = false;
    // 降级判据的诊断索引（见
    // maxConfEntryIndex）仍存在的配置条目索引（升序去重）与"上述集合已覆盖到的日志索引"（水位）
    //
    // - 覆盖水位落后于 last_index 表示有本进程之外的写入（别的版本在本库上追加过日志），
    // 诊断前只补扫水位之后的尾部。
    std::vector<uint64_t> m_vConfEntryIndexes;
    uint64_t m_u64ConfEntryCoveredUpto = 0;
    // - 水位条目的任期：打开库时用它校验"水位之前的日志前缀没被别的版本改写"。
    uint64_t m_u64ConfEntryCoveredTerm = 0;
    bool m_bConfEntryTracked = false;
    std::map<std::string, MembershipHandoffEntry> m_mapMembershipHandoffs;
    uint64_t m_u64NextHandoffSeq = 1;
};

RaftLog::RaftLog(Config pConfig, const std::string &strNodeId)
    : m_upImpl(std::make_unique<Impl>()), m_config(std::move(pConfig)),
      m_strNodeId(strNodeId) {}

RaftLog::~RaftLog() { close(); }

void RaftLog::open() {
    std::lock_guard<std::mutex> lkApplied(m_upImpl->m_mtxApplied);
    rocksdb::Options options;
    options.create_if_missing = true;
    // - Raft 日志是已承诺状态的唯一持久化：WAL 保持开启，并显式 sync 落盘。
    // - 默认 WriteOptions(sync=false) 下机器掉电会丢已确认日志/投票（P1）。
    options.atomic_flush = true;
    options.use_fsync = true;
    rocksdb::BlockBasedTableOptions tableOptions;
    tableOptions.flush_block_policy_factory =
        std::make_shared<RaftLogFlushBlockPolicyFactory>();
    options.table_factory.reset(rocksdb::NewBlockBasedTableFactory(tableOptions));
    const fs::path pathDb = m_config.m_pathRoot / "raft";
    ensureDir(pathDb);
    rocksdb::DB *pDb = nullptr;
    const rocksdb::Status statusOpen =
        rocksdb::DB::Open(options, pathDb.string(), &pDb);
    if (!statusOpen.ok()) {
        throw std::runtime_error("Raft 日志打开失败: " + statusOpen.ToString());
    }
    m_upImpl->m_upDb.reset(pDb);

    loadPersistedMeta();
    {
        std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
        // 旧数据目录（本版本之前写入、
        // 没有索引键）在启动时补齐一次索引与日志前缀不一致（别的版本在关闭期间截断/改写过日志）也
        // 在这里作废并重扫
        //
        // - 此后每次日志写入都在同一 sync 批次里维护水位，inspect-state
        // 的降级判据不再扫描日志区间。
        // - RocksDB 的独占 LOCK 保证本进程持有库期间没有外部写入，因此只需在此校验一次。
        // - 落盘失败只告警、不阻断启动：缺键只会让诊断退回一次有界扫描，不会漏判。
        const bool bTrackedBefore = m_upImpl->m_bConfEntryTracked;
        const std::vector<uint64_t> vIndexesBefore = m_upImpl->m_vConfEntryIndexes;
        const uint64_t u64CoveredBefore = m_upImpl->m_u64ConfEntryCoveredUpto;
        const uint64_t u64CoveredTermBefore = m_upImpl->m_u64ConfEntryCoveredTerm;
        verifyConfEntryTrackingLocked();
        ensureConfEntryTrackingLocked();
        const bool bChanged =
            !bTrackedBefore ||
            m_upImpl->m_vConfEntryIndexes != vIndexesBefore ||
            m_upImpl->m_u64ConfEntryCoveredUpto != u64CoveredBefore ||
            m_upImpl->m_u64ConfEntryCoveredTerm != u64CoveredTermBefore;
        if (bChanged &&
            !m_upImpl->m_upDb
                 ->Put(syncOptions(), kKeyConfEntryIndexes,
                       encodeConfEntryIndexes(m_upImpl->m_vConfEntryIndexes,
                                              m_upImpl->m_u64ConfEntryCoveredUpto,
                                              m_upImpl->m_u64ConfEntryCoveredTerm))
                 .ok()) {
            logWarn("engine.raft_conf_entry_index_persist_failed",
                    {{"node_id", m_strNodeId}});
        }
    }
}

void RaftLog::openReadOnly() {
    std::lock_guard<std::mutex> lkApplied(m_upImpl->m_mtxApplied);
    // - 只读检测：不创建目录/DB、不写任何键。raft/ 不存在即抛出
    // - 检测必须显式报"未完成"，绝不能建库后把空库当成健康。
    const fs::path pathDb = m_config.m_pathRoot / "raft";
    std::error_code resIsDirEc;
    if (!fs::is_directory(pathDb, resIsDirEc)) {
        throw std::runtime_error("Raft 库目录不存在（只读检测不创建）: " + pathDb.string());
    }
    rocksdb::Options options;
    options.create_if_missing = false;
    options.atomic_flush = true;
    options.use_fsync = true;
    rocksdb::DB *pDb = nullptr;
    const rocksdb::Status statusOpen =
        rocksdb::DB::OpenForReadOnly(options, pathDb.string(), &pDb);
    if (!statusOpen.ok()) {
        throw std::runtime_error("Raft 日志只读打开失败: " + statusOpen.ToString());
    }
    m_upImpl->m_upDb.reset(pDb);
    loadPersistedMeta();
    {
        std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
        // - 只读检测同样校验索引与日志前缀一致：不一致就在内存里作废索引，
        // 由 maxConfEntryIndex() 退回全量补扫；绝不信任可能过期的索引而漏判。
        verifyConfEntryTrackingLocked();
    }
}

void RaftLog::loadPersistedMeta() {
    m_upImpl->m_bLastIndexKnown = false;
    m_upImpl->m_mapMembershipHandoffs.clear();
    m_upImpl->m_u64NextHandoffSeq = 1;
    // 载入持久化元数据：任期、投票、快照边界
    //
    // - 快照索引/任期必须与快照本体原子持久化（见 saveSnapshot），否则重开后 snapshotIndex
    // 归零而日志已被删，lastIndex/termAt 错乱。
    std::string strTerm;
    if (m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeyCurrentTerm, &strTerm).ok()) {
        m_u64CurrentTerm = std::stoull(strTerm);
    }
    std::string strVoted;
    if (m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeyVotedFor, &strVoted).ok()) {
        m_strVotedFor = strVoted;
    }
    std::string strSnapIndex;
    if (m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), "snapshot_index", &strSnapIndex).ok()) {
        m_u64SnapshotIndex = std::stoull(strSnapIndex);
    }
    std::string strSnapTerm;
    if (m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), "snapshot_term", &strSnapTerm).ok()) {
        m_u64SnapshotTerm = std::stoull(strSnapTerm);
    }
    std::string strConfState;
    if (m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeyConfState, &strConfState).ok()) {
        std::string strConfError;
        if (!parseConfStateJson(strConfState, &m_confState, &strConfError)) {
            // - 配置键损坏不能静默回退到 CLUSTER_NODES（那会让节点以错误的投票集服务）。
            throw std::runtime_error("conf_state 解析失败: " + strConfError);
        }
    }
    // 降级判据的诊断索引（见
    // maxConfEntryIndex）仍存在的配置条目索引（升序去重）与"上述集合已覆盖到的日志索引"（水位）
    //
    // - 覆盖水位落后于 last_index 表示有本进程之外的写入（别的版本在本库上追加过日志），
    // 诊断前只补扫水位之后的尾部。
    std::string strConfEntries;
    if (m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeyConfEntryIndexes, &strConfEntries)
            .ok()) {
        try {
            const Json jsEntries = parseJsonStrict(strConfEntries, "conf_entry_indexes");
            std::vector<uint64_t> vIndexes;
            for (const Json &jsIndex : jsEntries.at("indexes")) {
                if (!jsIndex.is_number_unsigned()) {
                    throw std::runtime_error("indexes 含非无符号整数");
                }
                vIndexes.push_back(jsIndex.get<uint64_t>());
            }
            if (!jsEntries.at("covered_upto").is_number_unsigned()) {
                throw std::runtime_error("covered_upto 非无符号整数");
            }
            if (!jsEntries.at("covered_term").is_number_unsigned()) {
                throw std::runtime_error("covered_term 非无符号整数");
            }
            std::sort(vIndexes.begin(), vIndexes.end());
            vIndexes.erase(std::unique(vIndexes.begin(), vIndexes.end()), vIndexes.end());
            m_upImpl->m_vConfEntryIndexes = std::move(vIndexes);
            m_upImpl->m_u64ConfEntryCoveredUpto = jsEntries.at("covered_upto").get<uint64_t>();
            m_upImpl->m_u64ConfEntryCoveredTerm =
                jsEntries.at("covered_term").get<uint64_t>();
            m_upImpl->m_bConfEntryTracked = true;
        } catch (const std::exception &errorException) {
            logWarn("engine.raft_conf_entry_index_parse_failed",
                    {{"node_id", m_strNodeId}, {"error", errorException.what()}});
        }
    }
    // - 已提交索引：重启后 RaftNode 用它重放快照之后的日志。缺失（旧版本写入的
    // 数据目录）时退回快照边界，即"只恢复快照"，与修复前行为一致但不再更差。
    std::string strCommit;
    if (m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeyCommitIndex, &strCommit).ok()) {
        m_u64CommitIndex = std::stoull(strCommit);
    } else {
        m_u64CommitIndex = m_u64SnapshotIndex;
    }
    std::string strHandoffs;
    if (m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeyMembershipHandoffs, &strHandoffs).ok()) {
        if (!parseMembershipHandoffsJson(strHandoffs, m_upImpl->m_mapMembershipHandoffs,
                                         m_upImpl->m_u64NextHandoffSeq)) {
            logWarn("engine.raft_membership_handoffs_parse_failed", {{"node_id", m_strNodeId}});
        }
    }
// 已应用索引：状态机已吃进的最后一条日志序号
//
// - 重启只重放它之后的条目。
    std::string strApplied;
    if (m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeyLastApplied, &strApplied).ok()) {
        m_u64LastApplied = std::stoull(strApplied);
    } else {
        m_u64LastApplied = m_u64SnapshotIndex;
    }
    logInfo("engine.raftlog_open",
            {{"node_id", m_strNodeId}, {"term", m_u64CurrentTerm},
             {"snapshot_index", m_u64SnapshotIndex}, {"commit_index", m_u64CommitIndex},
             {"last_applied", lastApplied()}});
}

RaftLog::LogContinuityReport RaftLog::inspectLogContinuity() const {
    // - 只读体检：日志空洞与边界自洽性。只迭代，不写任何键。
    // - 空洞会让重启重放"以为已连续"地跳过缺失条目：必须显式报告首个缺失索引。
    LogContinuityReport report;
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_upDb == nullptr) {
        report.m_strError = "Raft 日志未打开";
        return report;
    }
    uint64_t u64PrevIndex = 0;
    report.m_bContiguous = true;
    std::unique_ptr<rocksdb::Iterator> upIter(m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions()));
    for (upIter->Seek("log/"); upIter->Valid() && isLogKey(upIter->key()); upIter->Next()) {
        const auto optIndex = decodeUint64(upIter->key().ToString().substr(4));
        if (!optIndex.has_value()) {
            report.m_strError = "日志键无法解码";
            return report;
        }
        const uint64_t u64Index = *optIndex;
        ++report.m_u64Entries;
        if (report.m_u64FirstIndex == 0) {
            report.m_u64FirstIndex = u64Index;
        }
        if (u64PrevIndex != 0 && u64Index != u64PrevIndex + 1) {
            report.m_bContiguous = false;
            if (report.m_u64MissingIndex == 0) {
                report.m_u64MissingIndex = u64PrevIndex + 1;
            }
        }
        u64PrevIndex = u64Index;
    }
    if (!upIter->status().ok()) {
        report.m_strError = "日志扫描失败: " + upIter->status().ToString();
        return report;
    }
    // - 本函数已持 m_mtx，不能再走 lastIndex()（它会再次加同一把非递归锁）；正向迭代
    // 已把末条索引记在 u64PrevIndex 上，空日志时末条索引即快照边界。
    report.m_u64LastIndex =
        report.m_u64Entries > 0 ? u64PrevIndex : m_u64SnapshotIndex;
    // - 快照压缩会删掉 <= snapshot_index 的条目：首条必须恰好是 snapshot_index + 1
    // - 中间任何空洞都意味着一部分已提交日志不见了（重启重放会静默跳过）。
    if (report.m_u64Entries > 0) {
        const uint64_t u64ExpectedFirst = m_u64SnapshotIndex + 1;
        if (report.m_u64FirstIndex != u64ExpectedFirst) {
            report.m_bContiguous = false;
            if (report.m_u64MissingIndex == 0) {
                report.m_u64MissingIndex = u64ExpectedFirst;
            }
        }
        if (report.m_u64LastIndex != u64PrevIndex) {
            report.m_bContiguous = false;
        }
    }
    const uint64_t u64LastApplied = lastApplied();
    report.m_bBoundsSane = m_u64SnapshotIndex <= u64LastApplied &&
                           u64LastApplied <= m_u64CommitIndex &&
                           m_u64CommitIndex <= report.m_u64LastIndex;
    report.m_bComplete = true;
    return report;
}

void RaftLog::close() {
    if (m_upImpl == nullptr) {
        return;
    }
    std::scoped_lock lkGuard(m_upImpl->m_mtx, m_upImpl->m_mtxApplied);
    m_upImpl->m_upDb.reset();
    m_upImpl->m_mapMembershipHandoffs.clear();
    m_upImpl->m_u64NextHandoffSeq = 1;
}

void RaftLog::persistMeta() {
    // - 任期与投票必须原子更新：分两次 Put 若中途崩溃，会出现"任期已涨但投票
    // 仍是旧值（或反之）"的分裂状态。同一 WriteBatch + sync 落盘。
    rocksdb::WriteBatch batch;
    batch.Put(kKeyCurrentTerm, std::to_string(m_u64CurrentTerm));
    batch.Put(kKeyVotedFor, m_strVotedFor);
    const auto tpPersistStart = std::chrono::steady_clock::now();
    const rocksdb::Status status = m_upImpl->m_upDb->Write(syncOptions(), &batch);
    observeRaftPersist(m_strNodeId, "term_vote", tpPersistStart);
    if (!status.ok()) {
        throw std::runtime_error("Raft 任期/投票持久化失败: " + status.ToString());
    }
}

std::string encodeConfStateJson(const RaftConfState &state) {
    Json jsVoters = Json::array();
    for (const std::string &strNode : state.m_vVoters) {
        jsVoters.push_back(strNode);
    }
    Json jsLearners = Json::array();
    for (const std::string &strNode : state.m_vLearners) {
        jsLearners.push_back(strNode);
    }
    return dumpJson({{"conf_index", state.m_u64ConfIndex},
                     {"committed_index", state.m_u64CommittedIndex},
                     {"voters", jsVoters},
                     {"learners", jsLearners}});
}

bool parseConfStateJson(std::string_view vJson, RaftConfState *pState, std::string *pstrError) {
    const auto fail = [pstrError](const std::string &strReason) {
        if (pstrError != nullptr) {
            *pstrError = strReason;
        }
        return false;
    };
    if (pState == nullptr) {
        return fail("输出为空");
    }
    Json js;
    try {
        js = parseJsonStrict(vJson, "conf_state");
    } catch (const std::exception &errorException) {
        return fail(errorException.what());
    }
    RaftConfState state;
    try {
        state.m_u64ConfIndex = js.value("conf_index", uint64_t{0});
        state.m_u64CommittedIndex = js.value("committed_index", uint64_t{0});
        const Json &jsVoters = js.at("voters");
        if (!jsVoters.is_array()) {
            return fail("voters 不是数组");
        }
        std::set<std::string> setVoters;
        for (const Json &item : jsVoters) {
            if (!item.is_string() || item.get<std::string>().empty()) {
                return fail("voters 含非字符串/空项");
            }
            const std::string strNode = item.get<std::string>();
            if (!setVoters.insert(strNode).second) {
                return fail("voters 重复: " + strNode);
            }
            state.m_vVoters.push_back(strNode);
        }
        if (state.m_vVoters.empty()) {
            return fail("voters 为空");
        }
        if (js.contains("learners")) {
            const Json &jsLearners = js.at("learners");
            if (!jsLearners.is_array()) {
                return fail("learners 不是数组");
            }
            std::set<std::string> setLearners;
            for (const Json &item : jsLearners) {
                if (!item.is_string() || item.get<std::string>().empty()) {
                    return fail("learners 含非字符串/空项");
                }
                const std::string strNode = item.get<std::string>();
                if (setVoters.count(strNode) != 0) {
                    return fail("learners 与 voters 重叠: " + strNode);
                }
                if (!setLearners.insert(strNode).second) {
                    return fail("learners 重复: " + strNode);
                }
                state.m_vLearners.push_back(strNode);
            }
        }
        if (state.m_u64CommittedIndex > 0 && state.m_u64ConfIndex == 0) {
            return fail("committed_index 非零但 conf_index 为 0");
        }
    } catch (const std::exception &errorException) {
        return fail(errorException.what());
    }
    state.m_bSeeded = true;
    *pState = std::move(state);
    return true;
}

std::optional<RaftLog::MembershipHandoffEntry> RaftLog::lookupMembershipHandoff(
    const std::string &strAdminOpId) const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    const auto iter = m_upImpl->m_mapMembershipHandoffs.find(strAdminOpId);
    if (iter == m_upImpl->m_mapMembershipHandoffs.end()) {
        return std::nullopt;
    }
    return iter->second;
}

bool RaftLog::recordMembershipHandoff(const std::string &strAdminOpId,
                                      const std::string &strPayloadDigest,
                                      uint64_t u64AssignedConfIndex) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_upDb == nullptr || strAdminOpId.empty() || strPayloadDigest.empty()) {
        return false;
    }
    const auto iter = m_upImpl->m_mapMembershipHandoffs.find(strAdminOpId);
    if (iter != m_upImpl->m_mapMembershipHandoffs.end()) {
        if (iter->second.m_strPayloadDigest != strPayloadDigest) {
            return false;
        }
        if (iter->second.m_u64AssignedConfIndex == u64AssignedConfIndex) {
            return true;
        }
    }
    auto mapNew = m_upImpl->m_mapMembershipHandoffs;
    uint64_t u64NextSeq = m_upImpl->m_u64NextHandoffSeq;
    upsertMembershipHandoffMap(mapNew, u64NextSeq, strAdminOpId, strPayloadDigest,
                               u64AssignedConfIndex);
    const rocksdb::Status status = m_upImpl->m_upDb->Put(
        syncOptions(), kKeyMembershipHandoffs, encodeMembershipHandoffsJson(mapNew, u64NextSeq));
    if (!status.ok()) {
        logWarn("engine.raft_membership_handoff_persist_failed",
                {{"node_id", m_strNodeId}, {"error", status.ToString()}});
        return false;
    }
    m_upImpl->m_mapMembershipHandoffs = std::move(mapNew);
    m_upImpl->m_u64NextHandoffSeq = u64NextSeq;
    return true;
}

RaftConfState RaftLog::confState() const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return m_confState;
}

bool RaftLog::seedConfState(const std::vector<std::string> &vVoters,
                            const std::vector<std::string> &vLearners) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (m_confState.m_bSeeded) {
        // - 已持久化的配置是唯一权威：环境变量只在首次播种时使用。
        return true;
    }
    // 写前校验：与 parseConfStateJson 的判据一致（非空投票集、每项非空、各自唯一、两类
    // 不相交）。非法输入返回 false 且不写盘、不产生内存状态；合法输入原样保留，不做规范化。
    if (vVoters.empty()) return false;
    std::set<std::string> setVoters;
    for (const std::string &strVoter : vVoters) {
        if (strVoter.empty() || !setVoters.insert(strVoter).second) return false;
    }
    std::set<std::string> setLearners;
    for (const std::string &strLearner : vLearners) {
        if (strLearner.empty() || setVoters.count(strLearner) != 0 ||
            !setLearners.insert(strLearner).second) {
            return false;
        }
    }
    RaftConfState state;
    state.m_u64ConfIndex = 0;
    state.m_u64CommittedIndex = 0;
    state.m_vVoters = vVoters;
    state.m_vLearners = vLearners;
    state.m_bSeeded = true;
    return saveConfStateLocked(state);
}

bool RaftLog::saveConfState(const RaftConfState &state) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return saveConfStateLocked(state);
}

bool RaftLog::saveConfStateLocked(const RaftConfState &state) {
    const std::string strValue = encodeConfStateJson(state);
    const rocksdb::Status status =
        m_upImpl->m_upDb->Put(syncOptions(), kKeyConfState, strValue);
    if (!status.ok()) {
        logWarn("engine.raft_conf_state_persist_failed",
                {{"node_id", m_strNodeId}, {"error", status.ToString()}});
        return false;
    }
    // - 先落盘再更新内存：写失败时内存不得前进。
    m_confState = state;
    m_confState.m_bSeeded = true;
    return true;
}

uint64_t RaftLog::confCoveredTermLocked(uint64_t u64Index) const {
    if (u64Index == 0) {
        return 0;
    }
    if (u64Index == m_u64SnapshotIndex) {
        return m_u64SnapshotTerm;
    }
    const auto optEntry = entryAtLocked(u64Index);
    return optEntry.has_value() ? optEntry->m_u64Term : 0;
}

void RaftLog::verifyConfEntryTrackingLocked() const {
    if (!m_upImpl->m_bConfEntryTracked) {
        return;  // 没有索引键：由 ensureConfEntryTrackingLocked 全量补扫
    }
    const uint64_t u64Covered = m_upImpl->m_u64ConfEntryCoveredUpto;
    const uint64_t u64Last = lastIndexLocked();
    // 索引可信的前提是"水位及之前的日志前缀没变" 快照不能越过水位、日志不能比水位短、
    // 水位条目的任期必须与记录一致
    //
    // - Raft的日志匹配性质保证同 index+term的条目及其整个前缀完全相同
    // 任一条不成立就作废索引并全量重扫。
    // - 别的版本可能在关闭期间截断并改写水位之内的条目（末条索引甚至可能恰好等于水位），
    // 直接信任索引会把其中的配置条目漏判成"可降级"。
    bool bPrefixIntact = u64Covered >= m_u64SnapshotIndex && u64Last >= u64Covered;
    if (bPrefixIntact && u64Covered != 0) {
        bPrefixIntact = confCoveredTermLocked(u64Covered) ==
                        m_upImpl->m_u64ConfEntryCoveredTerm;
    }
    if (!bPrefixIntact) {
        m_upImpl->m_vConfEntryIndexes.clear();
        m_upImpl->m_u64ConfEntryCoveredUpto = 0;
        m_upImpl->m_u64ConfEntryCoveredTerm = 0;
        m_upImpl->m_bConfEntryTracked = false;
    }
}

uint64_t RaftLog::maxConfEntryIndex() const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_upDb == nullptr) {
        // - 未打开的库不能回答"有没有配置条目"：显式抛出，由调用方报"检测未完成"，
        // 绝不返回 0 冒充"没有"；那会让降级判据漏判。
        throw std::runtime_error("Raft 日志未打开");
    }
    ensureConfEntryTrackingLocked();
    return m_upImpl->m_vConfEntryIndexes.empty() ? 0 : m_upImpl->m_vConfEntryIndexes.back();
}

void RaftLog::ensureConfEntryTrackingLocked() const {
    const uint64_t u64Last = lastIndexLocked();
    if (m_upImpl->m_bConfEntryTracked && u64Last <= m_upImpl->m_u64ConfEntryCoveredUpto) {
        return;  // 正常路径：索引已覆盖到末条，零次日志读取
    }
    // 补齐区间的下界：已建立索引 → 只扫水位之后的尾部（正常运行时为空
    //
    // - 因为每次日志写入都在同一批次里把水位推到新末条）；旧数据目录（键不存在）→
    // 首次补扫未压缩日志。
    // - 快照边界及之前的条目不在判据范围内；旧实现同样只扫 (snapshot_index, last_index]，
    // 语义逐条对应。
    uint64_t u64From = m_upImpl->m_bConfEntryTracked
                           ? m_upImpl->m_u64ConfEntryCoveredUpto + 1
                           : m_u64SnapshotIndex + 1;
    if (u64From == 0) {
        u64From = 1;  // 索引从 1 开始；覆盖水位为 0 且无快照时从首条扫起
    }
    std::vector<uint64_t> vScanned;
    uint64_t u64LastEntryTerm = 0;
    std::unique_ptr<rocksdb::Iterator> upIter(
        m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions()));
    for (upIter->Seek(logKey(u64From)); upIter->Valid(); upIter->Next()) {
        if (!isLogKey(upIter->key())) {
            break;  // 越过 log/ 前缀：后续只可能是元数据键
        }
        const auto optIndex = decodeUint64(upIter->key().ToString().substr(4));
        if (!optIndex.has_value() || *optIndex > u64Last) {
            break;  // 键布局异常 / 越过末条：由日志连续性体检负责报告
        }
        g_u64EntryReads.fetch_add(1, std::memory_order_relaxed);  // 测试缝
        const std::string strValue = upIter->value().ToString();
        const size_t nSep = strValue.find('\n');
        if (nSep == std::string::npos) {
            continue;  // 值损坏：与 entryAtLocked 的判定一致（读不到该条目）
        }
        if (*optIndex == u64Last) {
            // - 只解析末条的任期（即水位任期），供下次打开时校验前缀未被改写。值损坏
            // 时留 0：下次打开任期对不上会重扫，偏向安全一侧。
            try {
                u64LastEntryTerm = std::stoull(strValue.substr(0, nSep));
            } catch (const std::exception &) {
                u64LastEntryTerm = 0;
            }
        }
        if (payloadLooksLikeConfEntry(strValue.substr(nSep + 1))) {
            vScanned.push_back(*optIndex);
        }
    }
    if (!upIter->status().ok()) {
        // - 扫描出错时保持集合不动：宁可下一次再扫，也不能把"读不到"当成"没有"。
        throw std::runtime_error("Raft 日志扫描失败: " + upIter->status().ToString());
    }
    // - 既有集合与新扫到的合并：既有集合的索引都落在水位之内（截断/压缩时已同步清理），
    // 与本次尾部扫描不相交，排序去重后即为"仍存在的配置条目索引"。
    vScanned.insert(vScanned.end(), m_upImpl->m_vConfEntryIndexes.begin(),
                    m_upImpl->m_vConfEntryIndexes.end());
    std::sort(vScanned.begin(), vScanned.end());
    vScanned.erase(std::unique(vScanned.begin(), vScanned.end()), vScanned.end());
    m_upImpl->m_vConfEntryIndexes = std::move(vScanned);
    m_upImpl->m_u64ConfEntryCoveredUpto = u64Last;
    // - 水位任期：水位恰为快照边界时取快照任期，否则取扫描到的末条任期。
    m_upImpl->m_u64ConfEntryCoveredTerm =
        u64Last == m_u64SnapshotIndex ? m_u64SnapshotTerm : u64LastEntryTerm;
    m_upImpl->m_bConfEntryTracked = true;
}

void RaftLog::resetEntryReadCounterForTest() {
    g_u64EntryReads.store(0, std::memory_order_relaxed);
}

uint64_t RaftLog::entryReadCounterForTest() {
    return g_u64EntryReads.load(std::memory_order_relaxed);
}

bool RaftLog::flushForTest() {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    rocksdb::FlushOptions options;
    options.wait = true;
    return m_upImpl->m_upDb->Flush(options).ok();
}

bool RaftLog::setCommitIndex(uint64_t u64CommitIndex) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return setCommitIndexLocked(u64CommitIndex);
}

bool RaftLog::setCommitIndexLocked(uint64_t u64CommitIndex) {
    if (u64CommitIndex <= m_u64CommitIndex) {
        // - 提交索引只前进；等于时无需重写（避免每个 AppendEntries 都写盘）。
        return true;
    }
    // - 先落盘再更新内存：写失败时内存边界不回退会让后续调用命中 <= 分支而
    // 永久跳过持久化（见 setLastApplied 注释）。
    Metrics::instance().increment("sp_raft_commit_index_persist_total");
    const auto tpPersistStart = std::chrono::steady_clock::now();
    const rocksdb::Status status =
        m_upImpl->m_upDb->Put(syncOptions(), kKeyCommitIndex, std::to_string(u64CommitIndex));
    observeRaftPersist(m_strNodeId, "commit", tpPersistStart);
    if (!status.ok()) {
        // - 提交索引写失败：保持内存边界不变并向上传播，不能静默（否则重启会
        // 少重放一部分已提交条目，数据丢失却无痕迹）。
        logWarn("engine.raft_commit_index_persist_failed",
                {{"node_id", m_strNodeId}, {"error", status.ToString()}});
        return false;
    }
    m_u64CommitIndex = u64CommitIndex;
    return true;
}

bool RaftLog::setLastApplied(uint64_t u64LastApplied) {
    // RocksDB 支持并发写；该独立键的 fsync 不得占住日志/任期/心跳的主锁
    //
    // - applied 写者单独串行；open/close/安装收尾也持此锁，DB 生命周期及边界替换仍互斥。
    // - 内存边界是原子量，并且只在本次同步写成功后发布。
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtxApplied);
    if (u64LastApplied <= m_u64LastApplied) {
        // - 只前进；等于时无需重写（避免每条命令都多写一次盘）。
        return true;
    }
    // - 必须先落盘、成功后才更新内存（与 writeSnapshotLocked 同序）。曾经先推进内存
    // 再写盘：写失败时内存已前进而磁盘仍旧值，只要进程不退出，后续每次
    // setLastApplied 都命中 <= 分支直接返回 true，持久化被永久跳过；进程在下
    // 次快照前崩溃重启就会从旧的 last_applied 重放已应用条目，覆盖更新后的
    // 状态（实测表现为"已发布版本回退成草稿"）。
    // - 每次 sync 的耗时要单列：apply 滞后可能来自状态机逻辑，也可能来自这次
    // last_applied 的 fsync。该同步写入既不持 Raft 锁，也不持日志主锁
    // - 不能再把此直方图直接解释为复制主锁占用时间。
    const auto tpSyncStart = std::chrono::steady_clock::now();
    if (m_upImpl->m_fnLastAppliedBeforePersist) {
        auto fnHook = std::move(m_upImpl->m_fnLastAppliedBeforePersist);
        m_upImpl->m_fnLastAppliedBeforePersist = nullptr;
        fnHook();
    }
    const rocksdb::Status status =
        m_upImpl->m_upDb->Put(syncOptions(), kKeyLastApplied,
                              std::to_string(u64LastApplied));
    Metrics::instance().observeHistogram(
        "sp_raft_last_applied_sync_seconds", "",
        std::chrono::duration<double>(std::chrono::steady_clock::now() - tpSyncStart).count());
    if (!status.ok()) {
        // - 内存边界保持不变：调用方看到的失败与磁盘一致，下一轮重放同一条。
        logWarn("engine.raft_last_applied_persist_failed",
                {{"node_id", m_strNodeId}, {"error", status.ToString()}});
        return false;
    }
    m_u64LastApplied = u64LastApplied;
    return true;
}

void RaftLog::setLastAppliedBeforePersistForTest(std::function<void()> fnHook) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtxApplied);
    m_upImpl->m_fnLastAppliedBeforePersist = std::move(fnHook);
}

void RaftLog::setAppendBeforePersistForTest(std::function<bool()> fnHook) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_fnAppendBeforePersist = std::move(fnHook);
}

rocksdb::WriteOptions RaftLog::syncOptions() const {
    rocksdb::WriteOptions options;
    options.sync = true;
    return options;
}

bool RaftLog::putSync(const std::string &strKey, const std::string &strValue) {
    return m_upImpl->m_upDb->Put(syncOptions(), strKey, strValue).ok();
}

void RaftLog::setCurrentTerm(uint64_t u64Term) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    m_u64CurrentTerm = u64Term;
    persistMeta();
}

void RaftLog::setVotedFor(const std::string &strCandidateId) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    m_strVotedFor = strCandidateId;
    persistMeta();
}

void RaftLog::setTermAndVote(uint64_t u64Term, const std::string &strVotedFor) {
    // - 一次状态迁移只写一遍盘：涨任期 + 清/置投票落同一 WriteBatch。
    // - currentTerm/votedFor 本就在 persistMeta 里成对写，这里只是省掉第二次 fsync。
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    m_u64CurrentTerm = u64Term;
    m_strVotedFor = strVotedFor;
    persistMeta();
}

bool RaftLog::append(const std::vector<LogEntry> &vEntries, uint64_t u64CommitIndex) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (vEntries.empty()) {
        return u64CommitIndex <= lastIndexLocked() && setCommitIndexLocked(u64CommitIndex);
    }
    // - 诊断索引先补齐：本进程之外追加的条目只存在于覆盖水位之后的尾部，必须在改动
    // 日志前纳入集合，否则会被本次批次写回的旧集合覆盖掉。
    ensureConfEntryTrackingLocked();
    const uint64_t u64OldLast = lastIndexLocked();
    // 冲突后缀整体截断：找到首个 term 不一致的位置
    //
    // - 删除其及之后全部条目只覆盖冲突索引会留下"后面的旧日志"，故障转移后可能应用不属于新 Leader
    // 的日志。
    uint64_t u64TruncateFrom = 0;
    bool bIdenticalReplay = true;
    for (const LogEntry &entry : vEntries) {
        const auto optExisting = entryAtLocked(entry.m_u64Index);
        if (!optExisting.has_value() || optExisting->m_u64Term != entry.m_u64Term ||
            optExisting->m_strPayload != entry.m_strPayload) {
            bIdenticalReplay = false;
        }
        if (optExisting.has_value() && optExisting->m_u64Term != entry.m_u64Term) {
            if (u64TruncateFrom == 0 || entry.m_u64Index < u64TruncateFrom) {
                u64TruncateFrom = entry.m_u64Index;
            }
        }
    }
    // 超时重发/合并队列会重复携带已经 durable 的前缀
    //
    // - 逐条确认任期和正文完全一致后可直接 ACK；重写相同键并 fsync 会放大慢盘窗口，
    // 使后续心跳排在无新增数据的持久化后面。；缺条目、冲突或同任期不同正文仍走原写路径。
    if (bIdenticalReplay) {
        Metrics::instance().increment("sp_raft_log_append_replays_total");
        // - 正文已 durable 不等于新的提交边界已 durable；只补一次边界写入。
        return u64CommitIndex <= u64OldLast && setCommitIndexLocked(u64CommitIndex);
    }
    rocksdb::WriteBatch batch;
    if (u64TruncateFrom != 0) {
        std::unique_ptr<rocksdb::Iterator> upIter(
            m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions()));
        // - 仅删除日志键（log/ 前缀内），元数据键不受影响（见 truncateFrom 注释）。
        for (upIter->Seek(logKey(u64TruncateFrom)); upIter->Valid(); upIter->Next()) {
            if (!isLogKey(upIter->key())) {
                break;
            }
            batch.Delete(upIter->key());
        }
    }
    // 配置条目索引随日志条目同一批次更新（崩溃不会留下"日志有配置条目、索引没记"）
    //
    // - * 被截断的后缀里的条目已不存在→ 从集合移除
    // - 否则判据会永久偏保守；* 新条目里载荷含 raft_conf的 → 记入，漏记会让降级判据漏判。
    std::vector<uint64_t> vNewIndexes = m_upImpl->m_vConfEntryIndexes;
    if (u64TruncateFrom != 0) {
        vNewIndexes.erase(std::remove_if(vNewIndexes.begin(), vNewIndexes.end(),
                                         [u64TruncateFrom](uint64_t u64Index) {
                                             return u64Index >= u64TruncateFrom;
                                         }),
                          vNewIndexes.end());
    }
    uint64_t u64MaxAppended = 0;
    uint64_t u64MaxAppendedTerm = 0;
    bool bHandoffsDirty = false;
    std::map<std::string, MembershipHandoffEntry> mapNewHandoffs;
    uint64_t u64NextHandoffSeq = 0;
    for (const LogEntry &entry : vEntries) {
        if (entry.m_u64Index >= u64MaxAppended) {
            u64MaxAppended = entry.m_u64Index;
            u64MaxAppendedTerm = entry.m_u64Term;
        }
        batch.Put(logKey(entry.m_u64Index),
                  std::to_string(entry.m_u64Term) + "\n" + entry.m_strPayload);
        if (payloadLooksLikeConfEntry(entry.m_strPayload)) {
            vNewIndexes.push_back(entry.m_u64Index);
            std::string strOpId;
            std::string strDigest;
            uint64_t u64HandoffConfIdx = entry.m_u64Index;
            if (extractConfHandoffMeta(entry.m_strPayload, strOpId, strDigest,
                                       u64HandoffConfIdx)) {
                if (!bHandoffsDirty) {
                    mapNewHandoffs = m_upImpl->m_mapMembershipHandoffs;
                    u64NextHandoffSeq = m_upImpl->m_u64NextHandoffSeq;
                    bHandoffsDirty = true;
                }
                upsertMembershipHandoffMap(mapNewHandoffs, u64NextHandoffSeq, strOpId,
                                           strDigest, u64HandoffConfIdx);
            }
        }
    }
    std::sort(vNewIndexes.begin(), vNewIndexes.end());
    vNewIndexes.erase(std::unique(vNewIndexes.begin(), vNewIndexes.end()),
                      vNewIndexes.end());
    // - 覆盖水位 = 追加后的末条索引（保留后缀的上界是 min(原末条, 截断点-1)）。
    const uint64_t u64KeptLast =
        u64TruncateFrom == 0 ? u64OldLast : std::min(u64OldLast, u64TruncateFrom - 1);
    const uint64_t u64Covered = std::max(u64MaxAppended, u64KeptLast);
    if (u64CommitIndex > u64Covered) {
        return false;  // 不能持久化超过本批次真实日志末端的提交位置
    }
    uint64_t u64CoveredTerm = 0;
    if (u64Covered == u64MaxAppended) {
        u64CoveredTerm = u64MaxAppendedTerm;  // 水位落在新追加的末条上
    } else if (u64Covered == u64OldLast) {
        // - 本次没有越过旧末条（幂等重放）：ensure 已把水位对齐到旧末条，任期沿用。
        u64CoveredTerm = m_upImpl->m_u64ConfEntryCoveredTerm;
    } else if (u64Covered != 0) {
        // - 罕见：冲突截断后新条目没追平旧末条，水位落在幸存条目上。
        u64CoveredTerm = confCoveredTermLocked(u64Covered);
    }
    putConfEntryIndexes(batch, vNewIndexes, u64Covered, u64CoveredTerm);
    if (bHandoffsDirty) {
        batch.Put(kKeyMembershipHandoffs,
                  encodeMembershipHandoffsJson(mapNewHandoffs, u64NextHandoffSeq));
    }
    if (u64CommitIndex > m_u64CommitIndex) {
        batch.Put(kKeyCommitIndex, std::to_string(u64CommitIndex));
    }
    Metrics::instance().increment("sp_raft_log_append_persist_total");
    const auto tpPersistStart = std::chrono::steady_clock::now();
    if (m_upImpl->m_fnAppendBeforePersist) {
        auto fnHook = std::move(m_upImpl->m_fnAppendBeforePersist);
        m_upImpl->m_fnAppendBeforePersist = nullptr;
        if (!fnHook()) {
            return false;
        }
    }
    const rocksdb::Status status = m_upImpl->m_upDb->Write(syncOptions(), &batch);
    observeRaftPersist(m_strNodeId, "append", tpPersistStart);
    if (!status.ok()) {
        logWarn("engine.raftlog_append_failed",
                {{"node_id", m_strNodeId}, {"error", status.ToString()}});
        // - 先落盘再更新内存：写失败时集合与水位保持旧值（与日志一致）。
        return false;
    }
    if (u64CommitIndex > m_u64CommitIndex) {
        m_u64CommitIndex = u64CommitIndex;
        Metrics::instance().increment("sp_raft_log_append_commit_batches_total");
    }
    m_upImpl->m_vConfEntryIndexes = std::move(vNewIndexes);
    m_upImpl->m_u64LastIndex = u64Covered;
    m_upImpl->m_bLastIndexKnown = true;
    m_upImpl->m_u64ConfEntryCoveredUpto = u64Covered;
    m_upImpl->m_u64ConfEntryCoveredTerm = u64CoveredTerm;
    if (bHandoffsDirty) {
        m_upImpl->m_mapMembershipHandoffs = std::move(mapNewHandoffs);
        m_upImpl->m_u64NextHandoffSeq = u64NextHandoffSeq;
    }
    return true;
}

std::optional<LogEntry> RaftLog::entryAtLocked(uint64_t u64Index) const {
    // - 压缩区没有日志，超过已持久化末条也没有日志。不要为这些确定的空值查库：
    // SST 中的大快照正文可能与邻近的小键共块，缺键查询同样会读整块。
    if (u64Index <= m_u64SnapshotIndex ||
        (m_upImpl->m_bLastIndexKnown && u64Index > m_upImpl->m_u64LastIndex)) {
        return std::nullopt;
    }
    g_u64EntryReads.fetch_add(1, std::memory_order_relaxed);  // 测试缝：点读计入诊断成本
    std::string strValue;
    const rocksdb::Status status =
        m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), logKey(u64Index), &strValue);
    if (status.IsNotFound()) {
        return std::nullopt;
    }
    if (!status.ok()) {
        throw std::runtime_error("Raft 日志读取失败: " + status.ToString());
    }
    const size_t nSep = strValue.find('\n');
    if (nSep == std::string::npos) {
        return std::nullopt;
    }
    LogEntry entry;
    entry.m_u64Index = u64Index;
    entry.m_u64Term = std::stoull(strValue.substr(0, nSep));
    entry.m_strPayload = strValue.substr(nSep + 1);
    return entry;
}

std::optional<LogEntry> RaftLog::entryAt(uint64_t u64Index) const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return entryAtLocked(u64Index);
}

namespace {

// B1.2 锚点与内联正文的**共享**上限：写入方与校验方必须用同一组值，否则会写出读不回的锚点。
constexpr std::size_t kMaxHistoricalAnchorBytes = 256 * 1024;
constexpr std::size_t kMaxInlineSnapshotBytes = 8ULL * 1024 * 1024;
constexpr int kHistoricalAnchorVersion = 1;

// P4 2B1a：opt-in 内联激活见证。键独立于正文/锚点；普通与 format:3 路径在同一批次删除它。
constexpr char kKeySnapshotActivationWitness[] = "snapshot_activation_witness_v1";
constexpr std::size_t kMaxActivationWitnessBytes = 4 * 1024;
constexpr uint64_t kActivationWitnessVersion = 1;
// 见证校验与正文提取必须使用同一内联上限，避免写出取不回的正文字节。
static_assert(lineage_activation_snapshot::kMaxInlineSnapshotBytes == kMaxInlineSnapshotBytes,
              "inline snapshot bounds must match");

// P4 2B1c：opt-in **文件**激活见证。独立键/独立 schema，不与 inline-v1 混用。
constexpr char kKeySnapshotActivationFileWitness[] = "snapshot_activation_file_witness_v1";
constexpr std::size_t kMaxActivationFileWitnessBytes = 8 * 1024;
constexpr uint64_t kActivationFileWitnessVersion = 1;
// 显式 total-file digest 域：与其它 SHA-256 用途区分；文件本身由 inspectFilePair 校验。
constexpr char kSnapshotFileDigestDomain[] = "snapshotfile-total-sha256-v1";
// 持久化描述符与路径的读取上限（原始键字节，先于解析/复制）。
constexpr std::size_t kMaxSnapshotFileDescriptorBytes = 256 * 1024;
constexpr std::size_t kMaxSnapshotFilePathBytes = 4096;

/** @brief 严格解析持久化文件描述符的**原始 JSON 字节**（封闭字段，无锁/无文件 IO）。 */
bool parseSnapshotFileDescriptorStrict(const std::string &strRaw, SnapshotFileDescriptor *pDesc) {
    if (pDesc == nullptr || strRaw.empty() || strRaw.size() > kMaxSnapshotFileDescriptorBytes) {
        return false;
    }
    if (strRaw.find('\0') != std::string::npos) {
        return false;
    }
    try {
        const Json js = parseJsonStrict(strRaw, "snapshot file descriptor");
        if (!js.is_object()) {
            return false;
        }
        const bool bHasConf = js.contains("conf");
        if (js.size() != (bHasConf ? 7U : 6U) || !js.contains("path") || !js.contains("bytes") ||
            !js.contains("sha256") || !js.contains("index") || !js.contains("term") ||
            !js.contains("commit_index")) {
            return false;
        }
        const auto fnString = [&js](const char *szKey, std::string *pOut) {
            const auto iterField = js.find(szKey);
            if (iterField == js.end() || !iterField->is_string()) {
                return false;
            }
            *pOut = iterField->get<std::string>();
            return true;
        };
        const auto fnUnsigned = [&js](const char *szKey, uint64_t *pOut) {
            const auto iterField = js.find(szKey);
            if (iterField == js.end() || !iterField->is_number_unsigned()) {
                return false;
            }
            *pOut = iterField->get<uint64_t>();
            return true;
        };
        SnapshotFileDescriptor desc;
        if (!fnString("path", &desc.m_strPath) || !fnString("sha256", &desc.m_strSha256) ||
            !fnUnsigned("bytes", &desc.m_u64Bytes) ||
            !fnUnsigned("index", &desc.m_u64Index) || !fnUnsigned("term", &desc.m_u64Term) ||
            !fnUnsigned("commit_index", &desc.m_u64CommitIndex)) {
            return false;
        }
        if (desc.m_strPath.empty() || desc.m_strPath.size() > kMaxSnapshotFilePathBytes ||
            desc.m_u64Bytes == 0 ||
            desc.m_u64Bytes > lineage_activation_snapshot::kMaxFilePairScanBytes ||
            !isHexSha256(desc.m_strSha256) || desc.m_u64Index == 0 || desc.m_u64Term == 0 ||
            desc.m_u64CommitIndex == 0 || desc.m_u64CommitIndex != desc.m_u64Index) {
            return false;
        }
        if (bHasConf) {
            const auto iterConf = js.find("conf");
            if (iterConf == js.end() || !iterConf->is_object()) {
                return false;
            }
            const std::string strConf = canonicalJson(*iterConf);
            RaftConfState conf;
            std::string strConfError;
            if (!parseConfStateJson(strConf, &conf, &strConfError)) {
                return false;
            }
            desc.m_strConfJson = strConf;
        }
        *pDesc = std::move(desc);
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

/** @brief 生成文件见证的封闭规范字节；任何编码失败返回 `std::nullopt`。 */
std::optional<std::string> buildActivationFileWitness(const SnapshotFileDescriptor &desc,
                                                      const std::string &strDescriptorJson,
                                                      std::string_view vProof,
                                                      std::string_view vWatermark) {
    if (desc.m_u64Index == 0 || desc.m_u64Term == 0 || !isHexSha256(desc.m_strSha256) ||
        vProof.size() > lineage_activation_pair::detail::kMaxProofBytes ||
        vWatermark.size() > lineage_activation_pair::detail::kMaxWatermarkBytes) {
        return std::nullopt;
    }
    try {
        const std::string strWitness = canonicalJson(
            {{"version", kActivationFileWitnessVersion},
             {"boundary_index", desc.m_u64Index},
             {"boundary_term", desc.m_u64Term},
             {"file_digest_domain", kSnapshotFileDigestDomain},
             {"file_sha256", desc.m_strSha256},
             {"descriptor_sha256", sha256Hex(strDescriptorJson)},
             {"proof_sha256", sha256Hex(vProof)},
             {"watermark_sha256", sha256Hex(vWatermark)}});
        if (strWitness.size() > kMaxActivationFileWitnessBytes) {
            return std::nullopt;
        }
        return strWitness;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

/**
 * @brief 文件见证的**无锁**核心校验：解析有界原始描述符/见证，扫描文件并比对精确成对字节。
 *
 * 不读取 Raft 状态、不取锁；调用方负责在锁内捕获/复核原始字节与边界。任何异常 fail closed。
 */
bool verifyActivationFileWitnessCore(const std::string &strDescriptorRaw,
                                     const std::string &strWitnessRaw, std::string_view vProof,
                                     std::string_view vWatermark,
                                     uint64_t u64ExpectedBoundaryIndex,
                                     uint64_t u64ExpectedBoundaryTerm,
                                     std::optional<std::string_view> optRequiredPath = std::nullopt) {
    if (vProof.size() > lineage_activation_pair::detail::kMaxProofBytes ||
        vWatermark.size() > lineage_activation_pair::detail::kMaxWatermarkBytes) {
        return false;
    }
    if (strWitnessRaw.empty() || strWitnessRaw.size() > kMaxActivationFileWitnessBytes ||
        strWitnessRaw.find('\0') != std::string::npos ||
        !lineage_cv13::detail::withinContainerDepth(
            strWitnessRaw, lineage_activation_snapshot::kMaxSnapshotContainerDepth)) {
        return false;
    }
    try {
        const Json jsWitness = parseJsonStrict(strWitnessRaw, "activation file witness");
        if (!jsWitness.is_object() || jsWitness.size() != 8U ||
            !jsWitness.contains("version") || !jsWitness.contains("boundary_index") ||
            !jsWitness.contains("boundary_term") || !jsWitness.contains("file_digest_domain") ||
            !jsWitness.contains("file_sha256") || !jsWitness.contains("descriptor_sha256") ||
            !jsWitness.contains("proof_sha256") || !jsWitness.contains("watermark_sha256")) {
            return false;
        }
        const std::string strCanonicalWitness = canonicalJson(jsWitness);
        if (std::string_view(strCanonicalWitness) != strWitnessRaw) {
            return false;
        }
        const auto fnUnsigned = [&jsWitness](const char *szKey, uint64_t *pOut) {
            const auto iterField = jsWitness.find(szKey);
            if (iterField == jsWitness.end() || !iterField->is_number_unsigned()) {
                return false;
            }
            *pOut = iterField->get<uint64_t>();
            return true;
        };
        const auto fnDigest = [&jsWitness](const char *szKey, std::string *pOut) {
            const auto iterField = jsWitness.find(szKey);
            if (iterField == jsWitness.end() || !iterField->is_string()) {
                return false;
            }
            const std::string &strValue = iterField->get_ref<const std::string &>();
            if (!isHexSha256(strValue)) {
                return false;
            }
            *pOut = strValue;
            return true;
        };
        uint64_t u64Version = 0;
        uint64_t u64BoundaryIndex = 0;
        uint64_t u64BoundaryTerm = 0;
        std::string strDomain;
        std::string strFileSha;
        std::string strDescriptorSha;
        std::string strProofSha;
        std::string strWatermarkSha;
        const auto iterDomain = jsWitness.find("file_digest_domain");
        if (!fnUnsigned("version", &u64Version) ||
            u64Version != kActivationFileWitnessVersion ||
            !fnUnsigned("boundary_index", &u64BoundaryIndex) ||
            !fnUnsigned("boundary_term", &u64BoundaryTerm) ||
            iterDomain == jsWitness.end() || !iterDomain->is_string() ||
            !fnDigest("file_sha256", &strFileSha) ||
            !fnDigest("descriptor_sha256", &strDescriptorSha) ||
            !fnDigest("proof_sha256", &strProofSha) ||
            !fnDigest("watermark_sha256", &strWatermarkSha)) {
            return false;
        }
        strDomain = iterDomain->get<std::string>();
        if (strDomain != kSnapshotFileDigestDomain ||
            u64BoundaryIndex != u64ExpectedBoundaryIndex ||
            u64BoundaryTerm != u64ExpectedBoundaryTerm) {
            return false;
        }
        SnapshotFileDescriptor desc;
        if (!parseSnapshotFileDescriptorStrict(strDescriptorRaw, &desc) ||
            desc.m_u64Index != u64ExpectedBoundaryIndex ||
            desc.m_u64Term != u64ExpectedBoundaryTerm) {
            return false;
        }
        // 显式 carry 路径选项：解析旧描述符后、**打开旧文件之前**要求精确路径匹配。
        if (optRequiredPath.has_value() &&
            std::string_view(desc.m_strPath) != *optRequiredPath) {
            return false;
        }
        if (sha256Hex(strDescriptorRaw) != strDescriptorSha || desc.m_strSha256 != strFileSha ||
            sha256Hex(vProof) != strProofSha || sha256Hex(vWatermark) != strWatermarkSha) {
            return false;
        }
        const std::optional<lineage_activation_snapshot::InlinePair> optPair =
            lineage_activation_snapshot::inspectFilePair(desc);
        if (!optPair.has_value() || optPair->m_strProof.size() != vProof.size() ||
            std::string_view(optPair->m_strProof) != vProof ||
            optPair->m_strWatermark.size() != vWatermark.size() ||
            std::string_view(optPair->m_strWatermark) != vWatermark) {
            return false;
        }
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

// 任期段最长 20 位（uint64 十进制），先按定长前缀定位换行，避免在长载荷上做全文查找。
constexpr std::size_t kMaxTermDigits = 20;

struct HistoryEntryView {
    uint64_t m_u64Term = 0;
    std::string_view m_vPayload;
};

/**
 * @brief 严格解析一条已读取条目的任期与载荷视图（不复制载荷）。
 *
 * @param sliceValue [in,out] 调用方持有的 PinnableSlice；返回的 view 只在该对象存活期内有效。
 * @param view       [out] 任期与载荷视图。
 *
 * - 任期段是 `\n` 之前的定长十进制：先用 `memchr` 在前 21 字节内找分隔符，再用
 *   `std::from_chars` 全量消费（拒绝 `-`、前缀空白、尾随文本、溢出）。
 * - 载荷长度先判，再返回视图；任何长度/格式异常都返回 false。
 */
bool parseEntryViewForHistory(const rocksdb::PinnableSlice &sliceValue, HistoryEntryView *view) {
    const std::string_view vValue(sliceValue.data(), sliceValue.size());
    if (vValue.empty()) {
        return false;
    }
    const void *pNewline = std::memchr(vValue.data(), '\n',
                                       std::min<std::size_t>(vValue.size(), kMaxTermDigits + 1));
    if (pNewline == nullptr) {
        return false;  // 没有分隔符或任期段超过 20 字节：格式非法。
    }
    const char *pTermBegin = vValue.data();
    const char *pTermEnd = static_cast<const char *>(pNewline);
    if (pTermEnd == pTermBegin) {
        return false;  // 空任期。
    }
    uint64_t u64Term = 0;
    const auto resParse = std::from_chars(pTermBegin, pTermEnd, u64Term);
    if (resParse.ec != std::errc() || resParse.ptr != pTermEnd) {
        return false;  // 非纯十进制、带符号、前导空白、尾随文本或溢出。
    }
    view->m_u64Term = u64Term;
    view->m_vPayload = vValue.substr(static_cast<std::size_t>(pTermEnd - pTermBegin) + 1);
    return true;
}

/**
 * @brief 读取一条保留条目到调用方持有的 PinnableSlice。
 *
 * 返回 false 表示：压缩区/键不存在/读失败；调用方一律按"不可用"处理。
 */
bool readEntrySliceForHistory(rocksdb::DB &db, uint64_t u64Index, uint64_t u64SnapshotIndex,
                              rocksdb::PinnableSlice *pSlice) {
    if (u64Index <= u64SnapshotIndex || pSlice == nullptr) {
        return false;
    }
    pSlice->Reset();
    const rocksdb::Status status =
        db.Get(rocksdb::ReadOptions(), db.DefaultColumnFamily(), logKey(u64Index), pSlice);
    return status.ok();  // NotFound 与读失败都不可作为前缀证据。
}

// 有界预解析：在交给递归 JSON 解析之前，用线性扫描确认引号/转义配平且容器深度有界。
//
// - 只为"可能候选"调用，避免让损坏或超深数据驱动递归解析。
// - 原始 NUL 一律拒绝（JSON 不允许，部分解析器会当输入结束）。
// - 这里只约束**本实现自己的解析工作量**，不代表能限制 RocksDB 内部读取成本。
constexpr int kMaxPreparseDepth = 8;
bool isPreparseableEntry(std::string_view vPayload) {
    if (vPayload.find('\0') != std::string_view::npos) {
        return false;
    }
    bool bInString = false;
    bool bEscaped = false;
    int nDepth = 0;
    for (const char ch : vPayload) {
        if (bInString) {
            if (bEscaped) bEscaped = false;
            else if (ch == '\\') bEscaped = true;
            else if (ch == '"') bInString = false;
            continue;
        }
        if (ch == '"') bInString = true;
        else if (ch == '{' || ch == '[') {
            if (++nDepth > kMaxPreparseDepth) return false;
        } else if ((ch == '}' || ch == ']') && nDepth > 0) {
            --nDepth;
        }
    }
    return !bInString && !bEscaped;
}

}  // namespace

namespace {

// 一条候选日志载荷的分类结果。
enum class HistoryCandidateKind {
    kNotConfig,  // 确定不是配置条目（可继续向前走）
    kConfig,     // 严格完整的配置条目，且 conf_index 精确等于其物理索引
    kUnavailable,// 声明为配置却不可证（fail closed）
};

/**
 * @brief 对单条载荷做"是否配置条目"的严格分类（B1.1 与 B1.2 共用同一判据）。
 *
 * - 触发解析：原始字节含 `raft_conf`，或含反斜杠（op 可能被转义拼写）。
 * - 合法 JSON 的其它 op ⇒ `kNotConfig`（即便正文含该字面量或其转义）。
 * - 解码出 `raft_conf` 但原文没有该字面量 ⇒ `kUnavailable`（与 apply 快检读法不一致）。
 * - `conf` 缺失/非对象、`conf_index` 非无符号或不等于 `u64PhysicalIndex`、集合解析失败、
 *   `committed_index` 非无符号或既不为 0 也不等于物理索引 ⇒ `kUnavailable`。
 * - `pConf` 输出为已提交口径（index = committed_index = 物理索引）。
 */
HistoryCandidateKind classifyHistoryConfCandidate(std::string_view vPayload,
                                                  uint64_t u64PhysicalIndex,
                                                  RaftConfState *pConf) {
    const bool bMayBeConf = vPayload.find("raft_conf") != std::string_view::npos ||
                            vPayload.find('\\') != std::string_view::npos;
    if (!bMayBeConf) {
        return HistoryCandidateKind::kNotConfig;
    }
    if (!isPreparseableEntry(vPayload)) {
        return HistoryCandidateKind::kUnavailable;
    }
    try {
        const Json jsEntry = parseJsonStrict(vPayload, "raft entry");
        // 取 op 本身也可能因类型不符抛错，因此放在 try 内。
        const std::string strOp =
            jsEntry.is_object() ? jsEntry.value("op", std::string()) : std::string();
        if (strOp != "raft_conf") {
            return HistoryCandidateKind::kNotConfig;
        }
        if (vPayload.find("raft_conf") == std::string_view::npos) {
            return HistoryCandidateKind::kUnavailable;
        }
        if (!jsEntry.contains("conf") || !jsEntry.at("conf").is_object()) {
            return HistoryCandidateKind::kUnavailable;
        }
        const Json &jsConf = jsEntry.at("conf");
        const auto iterConfIndex = jsConf.find("conf_index");
        if (iterConfIndex == jsConf.end() || !iterConfIndex->is_number_unsigned() ||
            iterConfIndex->get<uint64_t>() != u64PhysicalIndex) {
            return HistoryCandidateKind::kUnavailable;
        }
        // committed_index 若出现，必须是无符号整数且为 0 或恰好等于本条索引。
        const auto iterCommitted = jsConf.find("committed_index");
        if (iterCommitted != jsConf.end() &&
            (!iterCommitted->is_number_unsigned() ||
             (iterCommitted->get<uint64_t>() != 0 &&
              iterCommitted->get<uint64_t>() != u64PhysicalIndex))) {
            return HistoryCandidateKind::kUnavailable;
        }
        RaftConfState conf;
        std::string strConfError;
        if (!parseConfStateJson(canonicalJson(jsConf), &conf, &strConfError) ||
            conf.m_u64ConfIndex != u64PhysicalIndex) {
            return HistoryCandidateKind::kUnavailable;
        }
        conf.m_u64ConfIndex = u64PhysicalIndex;
        conf.m_u64CommittedIndex = u64PhysicalIndex;  // 以已提交口径输出
        if (pConf != nullptr) {
            *pConf = std::move(conf);
        }
        return HistoryCandidateKind::kConfig;
    } catch (const std::exception &) {
        return HistoryCandidateKind::kUnavailable;  // 解析/取值/序列化异常：不可用。
    }
}

}  // namespace

std::optional<RaftLog::HistoricalApplyContext> RaftLog::historicalApplyContextLocked(
    uint64_t u64EntryIndex, LogEntry *pEntry) const {
    // **调用方须已持 m_upImpl->m_mtx**：本函数不取锁，也不调用任何会再取锁的公开读取接口。
    if (m_upImpl->m_upDb == nullptr || u64EntryIndex == 0) {
        return std::nullopt;  // 未打开或 0 号条目没有前置配置语义。
    }
    // 目标必须是仍保留的精确条目，且不得越过已持久化的提交水位。
    if (u64EntryIndex <= m_u64SnapshotIndex || u64EntryIndex > m_u64CommitIndex) {
        return std::nullopt;
    }
    // 安装标记存在（含损坏）或读失败：快照/日志前缀都不可作为证据。
    try {
        std::string strMarker;
        const rocksdb::Status statusMarker =
            m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeySnapshotInstall, &strMarker);
        if (!statusMarker.IsNotFound()) {
            return std::nullopt;
        }
    } catch (const std::exception &) {
        return std::nullopt;
    }
    // 预算：最多 4096 次前置读取，累计载荷（含目标条目）≤ 8 MiB。
    //
    // 预算只约束**本实现读取之后的工作**（长度判定、解析、复制），不能限制 RocksDB 内部
    // 读取既有键的成本；一次 Get 仍可能触碰所在数据块。
    constexpr uint64_t kMaxPredecessorReads = 4096;
    constexpr uint64_t kMaxWalkBytes = 8ULL * 1024 * 1024;
    // 目标条目：先取出任期与载荷长度，随后立即释放目标 slice，循环期间只保留自己的 slice。
    uint64_t u64TargetTerm = 0;
    uint64_t u64Bytes = 0;
    try {
        rocksdb::PinnableSlice sliceTarget;
        if (!readEntrySliceForHistory(*m_upImpl->m_upDb, u64EntryIndex, m_u64SnapshotIndex,
                                      &sliceTarget)) {
            return std::nullopt;  // 键不存在或读失败：不是精确保留条目。
        }
        HistoryEntryView viewTarget;
        if (!parseEntryViewForHistory(sliceTarget, &viewTarget)) {
            return std::nullopt;  // 任期/载荷格式非法。
        }
        if (viewTarget.m_vPayload.size() > kMaxWalkBytes) {
            return std::nullopt;  // 目标条目自己就超出预算：不读、不截断。
        }
        u64TargetTerm = viewTarget.m_u64Term;
        u64Bytes = viewTarget.m_vPayload.size();
        // 只有索取证据时才复制目标载荷：仍在同一 pinned 视图上、且已通过大小上限判定。
        if (pEntry != nullptr) {
            pEntry->m_u64Index = u64EntryIndex;
            pEntry->m_u64Term = viewTarget.m_u64Term;
            pEntry->m_strPayload.assign(viewTarget.m_vPayload);
        }
        sliceTarget.Reset();  // 目标视图到此不再使用，先释放再进入循环。
    } catch (const std::exception &) {
        return std::nullopt;
    }
    // 从 i-1 开始**只读快照边界之上**的条目：cursor 表示"下一个待读的前置索引"。
    uint64_t u64Cursor = u64EntryIndex - 1;
    uint64_t u64PredecessorReads = 0;
    while (u64Cursor > m_u64SnapshotIndex) {
        if (u64PredecessorReads >= kMaxPredecessorReads) {
            return std::nullopt;  // 预算耗尽而未到边界：前缀不可证。
        }
        ++u64PredecessorReads;
        // 候选 slice 在整个分支内都存活：view 只在它之后使用，不保存任何悬垂引用。
        rocksdb::PinnableSlice sliceEntry;
        HistoryEntryView viewEntry;
        try {
            if (!readEntrySliceForHistory(*m_upImpl->m_upDb, u64Cursor, m_u64SnapshotIndex,
                                          &sliceEntry)) {
                return std::nullopt;  // 缺口：不跳过、不猜测。
            }
            if (!parseEntryViewForHistory(sliceEntry, &viewEntry)) {
                return std::nullopt;  // 任期/载荷格式非法：前缀不可证。
            }
        } catch (const std::exception &) {
            return std::nullopt;
        }
        if (viewEntry.m_vPayload.size() > kMaxWalkBytes - u64Bytes) {
            return std::nullopt;  // 预算耗尽（先判长度，再解析/复制）。
        }
        u64Bytes += viewEntry.m_vPayload.size();
        // 单一分类函数与 B1.2 锚点推导共用同一 fail-closed 判据。
        RaftConfState conf;
        const HistoryCandidateKind kind =
            classifyHistoryConfCandidate(viewEntry.m_vPayload, u64Cursor, &conf);
        if (kind == HistoryCandidateKind::kNotConfig) {
            --u64Cursor;
            continue;
        }
        if (kind == HistoryCandidateKind::kUnavailable) {
            return std::nullopt;  // 声明为配置却不可证：fail closed，不跳过。
        }
        HistoricalApplyContext context;
        context.m_u64EntryIndex = u64EntryIndex;
        context.m_u64EntryTerm = u64TargetTerm;  // term 取自目标条目本身
        context.m_predecessorConf = conf;        // 分类函数已给出已提交口径
        return context;
    }
    // 走到日志前缀尽头：cursor 已到快照边界。
    // - 边界为 0 且未压缩：仍只允许"明确 index=0 播种"这一种可证情形。
    // - 边界为正：允许接续该边界上**已经过校验**的本机锚点（B1.2 写入），
    //   旧正文里的成员信息不作为证据。
    RaftConfState confPredecessor;
    bool bHavePredecessor = false;
    if (u64Cursor == 0) {
        bHavePredecessor = m_u64SnapshotIndex == 0 && m_confState.m_bSeeded &&
                           m_confState.m_u64ConfIndex == 0 &&
                           m_confState.m_u64CommittedIndex == 0;
        if (bHavePredecessor) {
            confPredecessor = m_confState;
        }
    } else if (u64Cursor == m_u64SnapshotIndex) {
        bHavePredecessor =
            readVerifiedHistoricalAnchorLocked(u64Cursor, &confPredecessor) &&
            confPredecessor.m_u64ConfIndex != 0;  // conf_index=0 不是可证的前置配置
    }
    if (!bHavePredecessor) {
        return std::nullopt;
    }
    HistoricalApplyContext context;
    context.m_u64EntryIndex = u64EntryIndex;
    context.m_u64EntryTerm = u64TargetTerm;
    context.m_predecessorConf = confPredecessor;
    return context;
}

std::optional<RaftLog::HistoricalApplyContext> RaftLog::historicalApplyContext(
    uint64_t u64EntryIndex) const {
    // 只取上下文：不复制目标载荷（`pEntry == nullptr` 时目标视图立即释放）。
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return historicalApplyContextLocked(u64EntryIndex, nullptr);
}

std::optional<RaftLog::HistoricalApplyEvidence> RaftLog::historicalApplyEvidence(
    uint64_t u64EntryIndex) const {
    // 单次互斥量获取内同时取得原始条目与既有前置配置：两者来自同一目标读取/同一前缀走查。
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    LogEntry entry;
    std::optional<HistoricalApplyContext> optContext =
        historicalApplyContextLocked(u64EntryIndex, &entry);
    if (!optContext.has_value()) {
        return std::nullopt;  // 不可用时不猜测原因，也不返回半份证据
    }
    return HistoricalApplyEvidence{std::move(entry), std::move(*optContext)};
}

std::vector<LogEntry> RaftLog::entriesFrom(uint64_t u64FromIndex, int nMaxCount,
                                           uint64_t u64ByteBudget) const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    std::vector<LogEntry> vOut;
    uint64_t u64Bytes = 0;
    for (uint64_t u64Index = u64FromIndex; static_cast<int>(vOut.size()) < nMaxCount;
         ++u64Index) {
        const auto optEntry = entryAtLocked(u64Index);
        if (!optEntry.has_value()) {
            break;
        }
        // - 字节预算：累计载荷尺寸超预算即停，但至少携带 1 条
        // - 首条即超预算也必须发，否则 nextIndex 永不前进、复制死锁。
        if (!vOut.empty() && u64Bytes + optEntry->m_strPayload.size() > u64ByteBudget) {
            break;
        }
        u64Bytes += optEntry->m_strPayload.size();
        vOut.push_back(*optEntry);
    }
    return vOut;
}

uint64_t RaftLog::lastIndex() const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return lastIndexLocked();
}

uint64_t RaftLog::lastIndexLocked() const {
    if (m_upImpl->m_bLastIndexKnown) {
        return m_upImpl->m_u64LastIndex;
    }
    std::unique_ptr<rocksdb::Iterator> upIter(
        m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions()));
    // 必须限定在 log/ 前缀内库里还有 current_term/voted_for/snapshot 等键
    //
    // - 其中 snapshot、voted_for 按字典序排在 "log/"之后。
    // - 若直接 SeekToLast，会取到这些非日志键，decode 失败后返回 0 ；于是每条新日志都写 index=1，
    // 后写覆盖先写、状态机只应用第一条，提交结果被静默丢弃。
    upIter->SeekForPrev(logUpperBound());
    if (!upIter->status().ok()) {
        throw std::runtime_error("Raft 日志末索引读取失败: " + upIter->status().ToString());
    }
    uint64_t u64Last = m_u64SnapshotIndex;
    if (upIter->Valid() && isLogKey(upIter->key())) {
        const auto optIndex = decodeUint64(upIter->key().ToString().substr(4));
        if (optIndex.has_value()) {
            u64Last = *optIndex;
        }
    }
    m_upImpl->m_u64LastIndex = u64Last;
    m_upImpl->m_bLastIndexKnown = true;
    return u64Last;
}

uint64_t RaftLog::lastTerm() const {
    const auto optEntry = entryAt(lastIndex());
    if (!optEntry.has_value()) {
        return snapshotTerm();
    }
    return optEntry->m_u64Term;
}

std::optional<uint64_t> RaftLog::termAt(uint64_t u64Index) const {
    if (u64Index == m_u64SnapshotIndex) {
        return m_u64SnapshotTerm;
    }
    const auto optEntry = entryAt(u64Index);
    if (!optEntry.has_value()) {
        return std::nullopt;
    }
    return optEntry->m_u64Term;
}

bool RaftLog::truncateFrom(uint64_t u64Index) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    ensureConfEntryTrackingLocked();
    rocksdb::WriteBatch batch;
    std::unique_ptr<rocksdb::Iterator> upIter(
        m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions()));
    // - 从 log/<u64Index> 起向后删，且只删日志键：不能越过 log/ 前缀去删
    // snapshot/voted_for（它们在 "log/" 之后，会被无差别删除）。
    for (upIter->Seek(logKey(u64Index)); upIter->Valid(); upIter->Next()) {
        if (!isLogKey(upIter->key())) {
            break;
        }
        batch.Delete(upIter->key());
    }
    // - 被删区间里的配置条目已不存在：同一批次里从索引集合移除并把水位退到截断点之前。
    // - 留着陈旧索引会让降级判据偏保守（阻断本可降级的情形），与逐条扫描的语义不符。
    std::vector<uint64_t> vNewIndexes = m_upImpl->m_vConfEntryIndexes;
    vNewIndexes.erase(std::remove_if(vNewIndexes.begin(), vNewIndexes.end(),
                                     [u64Index](uint64_t u64LogIndex) {
                                         return u64LogIndex >= u64Index;
                                     }),
                      vNewIndexes.end());
    const uint64_t u64OldLast = lastIndexLocked();
    // - 截断后的末条 = min(旧末条, 截断点-1)，但不会低于快照边界（<= 快照的条目已压缩）。
    uint64_t u64Covered = u64Index == 0 ? 0 : std::min(u64OldLast, u64Index - 1);
    u64Covered = std::max(u64Covered, m_u64SnapshotIndex);
    uint64_t u64CoveredTerm = 0;
    if (u64Covered != 0) {
        if (u64Covered == m_u64SnapshotIndex) {
            u64CoveredTerm = m_u64SnapshotTerm;
        } else if (u64Covered == u64OldLast) {
            u64CoveredTerm = m_upImpl->m_u64ConfEntryCoveredTerm;
        } else {
            u64CoveredTerm = confCoveredTermLocked(u64Covered);
        }
    }
    putConfEntryIndexes(batch, vNewIndexes, u64Covered, u64CoveredTerm);
    if (!m_upImpl->m_upDb->Write(syncOptions(), &batch).ok()) {
        return false;  // 集合不动：与未截断的日志保持一致
    }
    m_upImpl->m_vConfEntryIndexes = std::move(vNewIndexes);
    m_upImpl->m_u64LastIndex = u64Covered;
    m_upImpl->m_bLastIndexKnown = true;
    m_upImpl->m_u64ConfEntryCoveredUpto = u64Covered;
    m_upImpl->m_u64ConfEntryCoveredTerm = u64CoveredTerm;
    return true;
}

std::optional<RaftConfState> RaftLog::deriveHistoricalAnchorLocked(uint64_t u64Boundary) const {
    // 与 B1.1 相同的预算与遍历规则；只约束本实现读取之后的工作。
    //
    // - **包含边界本身**：先读 cursor == N。压缩后 `historicalApplyContext(N+1)` 需要的
    //   正是 ConfAt(N)；若只从 N-1 开始，边界恰好是配置条目时会被漏掉。
    constexpr uint64_t kMaxPredecessorReads = 4096;
    constexpr uint64_t kMaxWalkBytes = 8ULL * 1024 * 1024;
    if (u64Boundary == 0) {
        return std::nullopt;  // 边界 0 没有可证的前置配置
    }
    uint64_t u64Cursor = u64Boundary;
    uint64_t u64PredecessorReads = 0;
    uint64_t u64Bytes = 0;
    while (u64Cursor > m_u64SnapshotIndex) {
        if (u64PredecessorReads >= kMaxPredecessorReads) {
            return std::nullopt;
        }
        ++u64PredecessorReads;
        rocksdb::PinnableSlice sliceEntry;
        HistoryEntryView viewEntry;
        try {
            if (!readEntrySliceForHistory(*m_upImpl->m_upDb, u64Cursor, m_u64SnapshotIndex,
                                          &sliceEntry)) {
                return std::nullopt;  // 缺口：不跳过
            }
            if (!parseEntryViewForHistory(sliceEntry, &viewEntry)) {
                return std::nullopt;
            }
        } catch (const std::exception &) {
            return std::nullopt;
        }
        if (viewEntry.m_vPayload.size() > kMaxWalkBytes - u64Bytes) {
            return std::nullopt;
        }
        u64Bytes += viewEntry.m_vPayload.size();
        RaftConfState conf;
        const HistoryCandidateKind kind =
            classifyHistoryConfCandidate(viewEntry.m_vPayload, u64Cursor, &conf);
        if (kind == HistoryCandidateKind::kUnavailable) {
            return std::nullopt;
        }
        if (kind == HistoryCandidateKind::kConfig) {
            return conf;  // 最近的完整已提交配置（含边界本身）
        }
        u64Cursor = u64Cursor - 1;  // 非配置：前进到下一条更早的条目
    }
    // 前缀用尽（已降到快照边界）：继续沿该正边界上**已校验**的本机锚点携带。
    RaftConfState confAnchor;
    if (u64Cursor == m_u64SnapshotIndex && m_u64SnapshotIndex != 0 &&
        readVerifiedHistoricalAnchorLocked(m_u64SnapshotIndex, &confAnchor) &&
        confAnchor.m_u64ConfIndex != 0) {
        return confAnchor;
    }
    return std::nullopt;  // 0 边界播种在这里不被采纳
}

bool RaftLog::readVerifiedHistoricalAnchorLocked(uint64_t u64ExpectedBoundary,
                                                 RaftConfState *pConf) const {
    if (m_upImpl->m_upDb == nullptr || u64ExpectedBoundary == 0) {
        return false;
    }
    // 期望边界必须就是**当前实际持久化的**快照边界，而不是只与调用方参数自洽。
    if (u64ExpectedBoundary != m_u64SnapshotIndex) {
        return false;
    }
    // 所有读取（含 RocksDB 抛错）都在同一个 catch 内：任何异常一律不可用。
    try {
        // 只在内联正文路径上成立：存在 format:3 描述符时正文不作为锚点依据。
        std::string strFile;
        const rocksdb::Status statusFile =
            m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeySnapshotFile, &strFile);
        if (!statusFile.IsNotFound()) {
            return false;  // 描述符存在（或读失败）：不接受锚点
        }
        rocksdb::PinnableSlice sliceAnchor;
        const rocksdb::Status statusAnchor = m_upImpl->m_upDb->Get(
            rocksdb::ReadOptions(), m_upImpl->m_upDb->DefaultColumnFamily(),
            kKeySnapshotHistoryAnchor, &sliceAnchor);
        if (!statusAnchor.ok() || sliceAnchor.size() > kMaxHistoricalAnchorBytes) {
            return false;
        }
        rocksdb::PinnableSlice sliceSnapshot;
        const rocksdb::Status statusSnapshot = m_upImpl->m_upDb->Get(
            rocksdb::ReadOptions(), m_upImpl->m_upDb->DefaultColumnFamily(), kKeySnapshot,
            &sliceSnapshot);
        if (!statusSnapshot.ok() || sliceSnapshot.size() > kMaxInlineSnapshotBytes) {
            return false;
        }
        const std::string_view vAnchor(sliceAnchor.data(), sliceAnchor.size());
        const std::string_view vSnapshot(sliceSnapshot.data(), sliceSnapshot.size());
        // 与编辑器同一套有界预解析：拒绝 NUL、未配平引号/转义与超深容器。
        if (!isPreparseableEntry(vAnchor)) {
            return false;
        }
        const Json jsAnchor = parseJsonStrict(vAnchor, "snapshot history anchor");
        // 严格封闭字段集合：多余/缺失都拒绝（版本化记录只允许这几个键）。
        if (!jsAnchor.is_object() || jsAnchor.size() != 5 || !jsAnchor.contains("version") ||
            !jsAnchor.contains("boundary_index") || !jsAnchor.contains("boundary_term") ||
            !jsAnchor.contains("snapshot_sha256") || !jsAnchor.contains("conf")) {
            return false;
        }
        const auto iterVersion = jsAnchor.find("version");
        if (!iterVersion->is_number_unsigned() ||
            iterVersion->get<uint64_t>() != static_cast<uint64_t>(kHistoricalAnchorVersion)) {
            return false;
        }
        const auto iterIndex = jsAnchor.find("boundary_index");
        const auto iterTerm = jsAnchor.find("boundary_term");
        if (!iterIndex->is_number_unsigned() || !iterTerm->is_number_unsigned()) {
            return false;
        }
        if (iterIndex->get<uint64_t>() != u64ExpectedBoundary ||
            iterTerm->get<uint64_t>() != m_u64SnapshotTerm) {
            return false;  // 必须与持久化边界（索引与任期）一致
        }
        const auto iterSha = jsAnchor.find("snapshot_sha256");
        if (!iterSha->is_string() || iterSha->get<std::string>() != sha256Hex(vSnapshot)) {
            return false;  // 必须与**精确的内联正文字节**一致
        }
        const Json &jsConf = jsAnchor.at("conf");
        if (!jsConf.is_object()) {
            return false;
        }
        // conf_index 与 committed_index 都必须**以原始 JSON 无符号整数存在**且相等。
        const auto iterConfIndex = jsConf.find("conf_index");
        const auto iterCommitted = jsConf.find("committed_index");
        if (iterConfIndex == jsConf.end() || !iterConfIndex->is_number_unsigned() ||
            iterCommitted == jsConf.end() || !iterCommitted->is_number_unsigned()) {
            return false;
        }
        const uint64_t u64AnchorConfIndex = iterConfIndex->get<uint64_t>();
        if (u64AnchorConfIndex != iterCommitted->get<uint64_t>()) {
            return false;  // 锚点必须已是已提交口径
        }
        RaftConfState conf;
        std::string strConfError;
        if (!parseConfStateJson(canonicalJson(jsConf), &conf, &strConfError)) {
            return false;  // 完整角色集校验
        }
        // 有界且与原始字段一致：0 < conf_index <= 边界。
        if (u64AnchorConfIndex == 0 || u64AnchorConfIndex > u64ExpectedBoundary ||
            conf.m_u64ConfIndex != u64AnchorConfIndex ||
            conf.m_u64CommittedIndex != u64AnchorConfIndex) {
            return false;
        }
        if (pConf != nullptr) {
            *pConf = std::move(conf);
        }
        return true;
    } catch (const std::exception &) {
        return false;  // 读取/解析/序列化异常：不可用。
    }
}

bool RaftLog::saveSnapshotWithHistoricalAnchor(const std::string &strSnapshotJson,
                                               uint64_t u64Index, uint64_t u64Term) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_upDb == nullptr) {
        return false;
    }
    // 前置条件：无待完成安装；边界必须向前推进且落在已提交、已施加的水位上。
    try {
        std::string strMarker;
        const rocksdb::Status statusMarker =
            m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeySnapshotInstall, &strMarker);
        if (!statusMarker.IsNotFound()) {
            return false;
        }
    } catch (const std::exception &) {
        return false;
    }
    if (u64Index <= m_u64SnapshotIndex || u64Index > m_u64CommitIndex ||
        u64Index != lastApplied()) {
        return false;
    }
    // 内联正文超限：在哈希与任何压缩之前拒绝（与校验方共用同一上限）。
    if (strSnapshotJson.size() > kMaxInlineSnapshotBytes) {
        return false;
    }
    // 边界必须有保留条目，且任期与该条目一致（不允许用调用方自报任期）。
    try {
        rocksdb::PinnableSlice sliceTarget;
        if (!readEntrySliceForHistory(*m_upImpl->m_upDb, u64Index, m_u64SnapshotIndex,
                                      &sliceTarget)) {
            return false;
        }
        HistoryEntryView viewTarget;
        if (!parseEntryViewForHistory(sliceTarget, &viewTarget) ||
            viewTarget.m_u64Term != u64Term) {
            return false;
        }
    } catch (const std::exception &) {
        return false;
    }
    // 锚点必须在写盘/压缩之前推导成功；否则不改动任何状态。
    const std::optional<RaftConfState> optConf = deriveHistoricalAnchorLocked(u64Index);
    if (!optConf.has_value()) {
        return false;
    }
    std::string strAnchor;
    try {
        // 版本化锚点用**严格规范形式**输出（键升序、紧凑、严格 UTF-8）。
        strAnchor = canonicalJson(
            {{"version", kHistoricalAnchorVersion},
             {"boundary_index", u64Index},
             {"boundary_term", u64Term},
             {"snapshot_sha256", sha256Hex(strSnapshotJson)},
             {"conf", parseJsonStrict(encodeConfStateJson(*optConf), "conf")}});
    } catch (const std::exception &) {
        return false;  // 含非法 UTF-8 等无法严格编码的情况：不写盘。
    }
    // 锚点自身超限：同样在写盘前拒绝，保证写出的记录一定能被校验方读回。
    if (strAnchor.size() > kMaxHistoricalAnchorBytes) {
        return false;
    }
    return writeSnapshotLocked(strSnapshotJson, u64Index, u64Term, false, strAnchor);
}

bool RaftLog::saveSnapshotWithActivationWitness(const std::string &strSnapshotJson,
                                                uint64_t u64Index, uint64_t u64Term) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_upDb == nullptr) {
        return false;
    }
    // 前置条件：无待完成安装。与 B1.2 同判据：任何非 NotFound（含读失败/损坏）都失败关闭。
    try {
        rocksdb::PinnableSlice sliceMarker;
        const rocksdb::Status statusMarker = m_upImpl->m_upDb->Get(
            rocksdb::ReadOptions(), m_upImpl->m_upDb->DefaultColumnFamily(),
            kKeySnapshotInstall, &sliceMarker);
        if (!statusMarker.IsNotFound()) {
            return false;
        }
    } catch (const std::exception &) {
        return false;
    }
    // 边界必须为正、严格前进，且正好是本节点已应用检查点、不越过本地提交水位。
    if (u64Index == 0 || u64Index <= m_u64SnapshotIndex || u64Index > m_u64CommitIndex ||
        u64Index != lastApplied()) {
        return false;
    }
    // 内联正文上限在解析前先判；inspectInlinePair 还会做 NUL/深度/格式/键集合检查。
    if (strSnapshotJson.size() > kMaxInlineSnapshotBytes) {
        return false;
    }
    // 必须是本地 format2 正文：commit_index==u64Index、term==u64Term，且内含形状有效、
    // 水位精确为 13 的原始成对字节。
    const std::optional<lineage_activation_snapshot::InlinePair> optPair =
        lineage_activation_snapshot::inspectInlinePair(strSnapshotJson, u64Index, u64Term);
    if (!optPair.has_value()) {
        return false;
    }
    // 成对键的证明记录可能对应**更早**的激活条目（例如激活在 4、成员变更在 5、快照边界在 6）。
    // 必须用 proof 记录自带的 entry_index 取历史证据，绝不能用快照边界 N 代替。
    const lineage_activation_pair::PairInspection pairInspection = lineage_activation_pair::inspect(
        lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kPresent,
                                        std::string_view(optPair->m_strProof)},
        lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kPresent,
                                        std::string_view(optPair->m_strWatermark)});
    if (pairInspection.m_eVerdict !=
            lineage_activation_pair::PairVerdict::kActivationPairShapeValid ||
        !pairInspection.m_optRecord.has_value()) {
        return false;
    }
    const uint64_t u64ActivationIndex = pairInspection.m_optRecord->m_u64EntryIndex;
    // 激活索引必须为正，且不得晚于快照边界或已应用检查点。
    if (u64ActivationIndex == 0 || u64ActivationIndex > u64Index ||
        u64ActivationIndex > lastApplied()) {
        return false;
    }
    // 激活条目可能已被**既有**快照压缩（索引 <= 当前 snapshotIndex）。此时不能从日志重新取
    // 历史证据，只允许用旧见证的完整校验结果做 carry-forward；否则必须走仍保留的历史证据路径。
    const bool bActivationRetained = (u64ActivationIndex > m_u64SnapshotIndex);
    uint64_t u64BoundaryTerm = 0;
    bool bHaveBoundaryTerm = false;
    if (bActivationRetained) {
        // 一次锁定历史证据：目标为**激活条目**（可为更早索引），仍保留且前置配置可证；
        // 随后 verify 只比较**历史前置配置**，绝不采用快照边界处的 live conf。
        LogEntry entry;
        const std::optional<HistoricalApplyContext> optContext =
            historicalApplyContextLocked(u64ActivationIndex, &entry);
        if (!optContext.has_value()) {
            return false;  // 不可用绝不回退到 carry-forward
        }
        if (entry.m_u64Index != u64ActivationIndex) {
            return false;
        }
        const lineage_activation_pair::RawKey rawProof{
            lineage_activation_pair::KeyReadState::kPresent,
            std::string_view(optPair->m_strProof)};
        const lineage_activation_pair::RawKey rawWatermark{
            lineage_activation_pair::KeyReadState::kPresent,
            std::string_view(optPair->m_strWatermark)};
        if (lineage_activation_binding::verify(rawProof, rawWatermark, &entry, &*optContext) !=
            lineage_activation_binding::BindingVerdict::kMatchesRetainedEntry) {
            return false;
        }
        if (u64ActivationIndex == u64Index) {
            u64BoundaryTerm = entry.m_u64Term;
            bHaveBoundaryTerm = true;
        }
    } else {
        // 旧激活条目已不在保留日志里：只允许“旧见证完整校验通过”的 carry-forward。
        // 必须有正的既有快照边界；同一现场见证必须存在且完好。锁定内核会拒绝伪造的新 pair、
        // 缺失/脏旧见证、零/缺口/更新收据；它不取锁（调用方已持有），且仍在同一写批次之前。
        if (m_u64SnapshotIndex == 0) {
            return false;
        }
        if (!verifyLocalActivationSnapshotWitnessLocked(optPair->m_strProof,
                                                        optPair->m_strWatermark)) {
            return false;
        }
    }
    // 新边界任期必须独立点读；激活正好在 N（仅保留路径）时复用该证据条目任期。
    if (!bHaveBoundaryTerm) {
        try {
            rocksdb::PinnableSlice sliceBoundary;
            HistoryEntryView viewBoundary;
            if (!readEntrySliceForHistory(*m_upImpl->m_upDb, u64Index, m_u64SnapshotIndex,
                                          &sliceBoundary) ||
                !parseEntryViewForHistory(sliceBoundary, &viewBoundary)) {
                return false;
            }
            u64BoundaryTerm = viewBoundary.m_u64Term;
        } catch (const std::exception &) {
            return false;
        }
    }
    if (u64BoundaryTerm != u64Term) {
        return false;
    }
    // 封闭规范见证（键升序、紧凑、严格 UTF-8）：version=1 + 边界 + 三枚摘要。
    std::string strWitness;
    try {
        strWitness = canonicalJson(
            {{"version", kActivationWitnessVersion},
             {"boundary_index", u64Index},
             {"boundary_term", u64Term},
             {"snapshot_sha256", sha256Hex(strSnapshotJson)},
             {"proof_sha256", sha256Hex(optPair->m_strProof)},
             {"watermark_sha256", sha256Hex(optPair->m_strWatermark)}});
    } catch (const std::exception &) {
        return false;
    }
    if (strWitness.size() > kMaxActivationWitnessBytes) {
        return false;
    }
    // 同一 sync 批次写正文/边界/压缩与见证；本路径不发布历史锚点（同批删除，避免陈旧锚点）。
    return writeSnapshotLocked(strSnapshotJson, u64Index, u64Term, false, std::nullopt, strWitness);
}

bool RaftLog::saveSnapshot(const std::string &strSnapshotJson, uint64_t u64Index,
                            uint64_t u64Term) {
    // 单次加锁内完成"写快照 + 边界 + 截断日志"
    //
    // - 快照本体、snapshot_index、snapshot_term 必须同一 WriteBatch 原子落盘：
    // 否则"日志已删但边界只在内存"，重开后 snapshotIndex 归零，lastIndex/termAt 错乱，
    // 落后节点也无法被正确追赶。
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return writeSnapshotLocked(strSnapshotJson, u64Index, u64Term, false);
}

bool RaftLog::saveSnapshotForInstall(const std::string &strSnapshotJson, uint64_t u64Index,
                                     uint64_t u64Term) {
    // 安装路径：正文、边界、冲突后缀处理与安装标记同一 sync 批次落盘
    //
    // - 形成持久化的 "可恢复依据"。
    // - 调用方随后必须 completeSnapshotInstall；若中途崩溃，重启路径据标记重入恢复。
    // - sha256 供启动时校验快照正文未被损坏。
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return writeSnapshotLocked(strSnapshotJson, u64Index, u64Term, true);
}

bool RaftLog::writeSnapshotLocked(const std::string &strSnapshotJson, uint64_t u64Index,
                                  uint64_t u64Term, bool bMarkInstall) {
    // 旧路径：不在本路径推导锚点，且必须同批删除锚点键，避免留下陈旧锚点。
    return writeSnapshotLocked(strSnapshotJson, u64Index, u64Term, bMarkInstall, std::nullopt);
}

bool RaftLog::writeSnapshotLocked(const std::string &strSnapshotJson, uint64_t u64Index,
                                  uint64_t u64Term, bool bMarkInstall,
                                  const std::optional<std::string> &optAnchorJson) {
    // 普通路径不携带激活见证：主写路径会同批删除可能存在的旧见证。
    return writeSnapshotLocked(strSnapshotJson, u64Index, u64Term, bMarkInstall, optAnchorJson,
                               std::nullopt);
}

bool RaftLog::writeSnapshotLocked(const std::string &strSnapshotJson, uint64_t u64Index,
                                  uint64_t u64Term, bool bMarkInstall,
                                  const std::optional<std::string> &optAnchorJson,
                                  const std::optional<std::string> &optActivationWitness) {
    const auto tpPrepareStart = std::chrono::steady_clock::now();
    // - Raft §5/§7 快照一致性：安装快照时本地日志可能与快照分叉。若本地在 u64Index 处的
    // 条目任期与快照不一致（或本地根本没有该条目、且本地边界也不等于快照），则快照边界
    // 之后的所有条目都建立在错误的祖先上，必须以快照为准整体丢弃。仅删除
    // <= u64Index 的条目会让这些旧后缀留在库里：节点故障转移后当选时它们被提交并施加，
    // 破坏日志一致性（也会让 lastIndex 停在一个小于 snapshotIndex 的值上）。
    // - 本地快照（maybeSnapshot 取 u64Term = termAt(u64Index)）因此 bDiscardSuffix 恒为
    // false，只压缩 <= u64Index 的条目。
    ensureConfEntryTrackingLocked();
    bool bDiscardSuffix = false;
    if (const auto optExisting = entryAtLocked(u64Index); optExisting.has_value()) {
        bDiscardSuffix = optExisting->m_u64Term != u64Term;
    } else {
        // - 本地无 u64Index 的条目（日志更短，或该索引已被压缩）：无法验证后缀与本快照
        // 同源。只有本地边界恰好等于快照（索引与任期都相同）时才认为后缀一致。
        bDiscardSuffix = !(m_u64SnapshotIndex == u64Index && m_u64SnapshotTerm == u64Term);
    }
    rocksdb::WriteBatch batch;
    batch.Put(kKeySnapshot, strSnapshotJson);
    batch.Put("snapshot_index", std::to_string(u64Index));
    batch.Put("snapshot_term", std::to_string(u64Term));
    // - 旧正文路径：清掉可能并存的 format:3 描述符，避免下一次加载优先取到陈旧描述符。
    batch.Delete(kKeySnapshotFile);
    // - 历史锚点：只有显式锚点路径写入；其余路径同批删除，绝不复用入参快照里的任何内容。
    if (optAnchorJson.has_value()) {
        batch.Put(kKeySnapshotHistoryAnchor, *optAnchorJson);
    } else {
        batch.Delete(kKeySnapshotHistoryAnchor);
    }
    // P4 2B1a：激活见证只能由 opt-in 写入方提供；其余所有路径（普通/旧/安装）同批删除，
    // 避免陈旧见证被后续读取误用。
    if (optActivationWitness.has_value()) {
        batch.Put(kKeySnapshotActivationWitness, *optActivationWitness);
    } else {
        batch.Delete(kKeySnapshotActivationWitness);
    }
    // P4 2B1c：inline/旧路径一律清除文件见证，避免跨格式陈旧见证。
    batch.Delete(kKeySnapshotActivationFileWitness);
    if (bMarkInstall) {
        // - 标记至少记录安装索引、任期与快照校验信息。
        batch.Put(kKeySnapshotInstall,
                  dumpJson({{"index", u64Index},
                            {"term", u64Term},
                            {"sha256", sha256Hex(strSnapshotJson)}}));
    }
    // - 范围墓碑与边界、快照同批 sync；不扫描或读取待压缩的条目正文。
    deleteSnapshotLogRange(batch, u64Index, bDiscardSuffix);
    // - 配置条目索引与压缩/丢弃同批更新：<= 快照边界的条目已不在日志里；丢弃冲突后缀时
    // 日志整体清空，索引集合随之清空。水位 = 压缩后的末条索引。
    std::vector<uint64_t> vNewIndexes = m_upImpl->m_vConfEntryIndexes;
    if (bDiscardSuffix) {
        vNewIndexes.clear();
    } else {
        vNewIndexes.erase(std::remove_if(vNewIndexes.begin(), vNewIndexes.end(),
                                         [u64Index](uint64_t u64LogIndex) {
                                             return u64LogIndex <= u64Index;
                                         }),
                          vNewIndexes.end());
    }
    // - 未丢弃后缀时水位取压缩后的末条索引：日志已空时 lastIndexLocked() 仍返回旧快照
    // 边界，必须用新边界兜底，否则水位会落后于末条，下次诊断白扫一段空区间。
    const uint64_t u64Covered =
        bDiscardSuffix ? u64Index : std::max(lastIndexLocked(), u64Index);
    // - 水位任期：水位落在新快照边界上（日志清空或后缀被整体丢弃）时取新快照任期
    // - 否则幸存末条没变，沿用 ensure 已对齐到旧末条的任期。
    const uint64_t u64CoveredTerm =
        u64Covered == 0 ? 0
                        : (u64Covered == u64Index
                               ? u64Term
                               : m_upImpl->m_u64ConfEntryCoveredTerm);
    putConfEntryIndexes(batch, vNewIndexes, u64Covered, u64CoveredTerm);
    observeSnapshotPersistPhase("2", "prepare", tpPrepareStart);
    const auto tpWriteStart = std::chrono::steady_clock::now();
    const rocksdb::Status status = m_upImpl->m_upDb->Write(syncOptions(), &batch);
    observeSnapshotPersistPhase("2", "write", tpWriteStart);
    if (!status.ok()) {
        logWarn("engine.raft_snapshot_failed",
                {{"node_id", m_strNodeId}, {"error", status.ToString()}});
        return false;
    }
    m_upImpl->m_vConfEntryIndexes = std::move(vNewIndexes);
    m_upImpl->m_u64LastIndex = u64Covered;
    m_upImpl->m_bLastIndexKnown = true;
    m_upImpl->m_u64ConfEntryCoveredUpto = u64Covered;
    m_upImpl->m_u64ConfEntryCoveredTerm = u64CoveredTerm;
    m_u64SnapshotIndex = u64Index;
    m_u64SnapshotTerm = u64Term;
    return true;
}

std::optional<std::string> RaftLog::buildSnapshotFileDescriptorJson(
    const SnapshotFileDescriptor &desc) const {
    Json jsDescriptor = {{"path", desc.m_strPath},
                         {"bytes", desc.m_u64Bytes},
                         {"sha256", desc.m_strSha256},
                         {"index", desc.m_u64Index},
                         {"term", desc.m_u64Term},
                         {"commit_index", desc.m_u64CommitIndex}};
    if (!desc.m_strConfJson.empty()) {
        // - 描述符携带的成员配置必须是合法形状；非法描述符拒绝发布，
        // 避免把损坏的投票集写进快照并在安装后成为既成事实。
        RaftConfState conf;
        std::string strConfError;
        if (!parseConfStateJson(desc.m_strConfJson, &conf, &strConfError)) {
            logWarn("engine.raft_snapshot_conf_invalid",
                    {{"node_id", m_strNodeId}, {"error", strConfError}});
            return std::nullopt;
        }
        try {
            jsDescriptor["conf"] = parseJsonStrict(desc.m_strConfJson, "snapshot conf");
        } catch (const std::exception &) {
            return std::nullopt;
        }
    }
    try {
        return dumpJson(jsDescriptor);
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

bool RaftLog::publishSnapshotFileLocked(SnapshotFileDescriptor desc, bool bMarkInstall,
                                        const std::optional<std::string> &optActivationFileWitness,
                                        const std::optional<std::string> &optDescriptorJson) {
    // 与正文路径同一套边界/冲突后缀处理
    //
    // - 只是把"快照正文"换成文件描述符：正文已先 durable（调用方 stage 到不可变文件），
    // 本批次只发布描述符与边界元数据，因此"正文先 durable、元数据后发布"。
    // - 提交前崩溃只留可清理的孤儿文件；提交后崩溃可按描述符校验恢复。
    // - 描述符字符串可由 opt-in 写入方预先生成并复用（见证绑定同一字节）；否则在此用同一
    //   序列化函数生成。两种路径得到确定性一致的字节。
    std::string strDescriptorJson;
    if (optDescriptorJson.has_value()) {
        strDescriptorJson = *optDescriptorJson;
    }
    const auto tpPrepareStart = std::chrono::steady_clock::now();
    ensureConfEntryTrackingLocked();
    const uint64_t u64Index = desc.m_u64Index;
    const uint64_t u64Term = desc.m_u64Term;
    bool bDiscardSuffix = false;
    if (const auto optExisting = entryAtLocked(u64Index); optExisting.has_value()) {
        bDiscardSuffix = optExisting->m_u64Term != u64Term;
    } else {
        bDiscardSuffix = !(m_u64SnapshotIndex == u64Index && m_u64SnapshotTerm == u64Term);
    }
    // 默认路径保持原始顺序：在锁内、边界判定之后用同一序列化函数生成描述符。
    if (!optDescriptorJson.has_value()) {
        const std::optional<std::string> optDescriptor = buildSnapshotFileDescriptorJson(desc);
        if (!optDescriptor.has_value()) {
            return false;
        }
        strDescriptorJson = *optDescriptor;
    }
    // 描述符字节上限只属于 opt-in 激活见证路径；普通 saveSnapshotFile 保持既有大小语义。
    if (optActivationFileWitness.has_value() &&
        strDescriptorJson.size() > kMaxSnapshotFileDescriptorBytes) {
        return false;
    }
    rocksdb::WriteBatch batch;
    Json jsMarker = {{"index", u64Index},
                     {"term", u64Term},
                     {"sha256", desc.m_strSha256},
                     {"path", desc.m_strPath},
                     {"bytes", desc.m_u64Bytes}};
    if (!desc.m_strConfJson.empty()) {
        // 与原始实现一致：marker 直接取 conf 的严格解析结果，不重解析整份描述符。
        try {
            jsMarker["conf"] = parseJsonStrict(desc.m_strConfJson, "snapshot conf");
        } catch (const std::exception &) {
            return false;
        }
    }
    batch.Put(kKeySnapshotFile, strDescriptorJson);
    batch.Put("snapshot_index", std::to_string(u64Index));
    batch.Put("snapshot_term", std::to_string(u64Term));
    // - 与描述符并存时禁止旧正文键残留：加载优先描述符，若旧键还在会掩盖描述符的损坏。
    batch.Delete(kKeySnapshot);
    // - 历史锚点依赖内联正文，描述符路径下一律删除，避免陈旧锚点被误用。
    batch.Delete(kKeySnapshotHistoryAnchor);
    // - P4 2B1a/2B1c：format:3 描述符/收到的安装不携带 inline 见证；文件见证单独写入或清除。
    batch.Delete(kKeySnapshotActivationWitness);
    if (optActivationFileWitness.has_value()) {
        batch.Put(kKeySnapshotActivationFileWitness, *optActivationFileWitness);
    } else {
        batch.Delete(kKeySnapshotActivationFileWitness);
    }
    if (bMarkInstall) {
        batch.Put(kKeySnapshotInstall, dumpJson(jsMarker));
    }
    deleteSnapshotLogRange(batch, u64Index, bDiscardSuffix);
    // - 与正文路径同一条纪律：配置条目索引随压缩/丢弃同批更新（见 writeSnapshotLocked）。
    std::vector<uint64_t> vNewIndexes = m_upImpl->m_vConfEntryIndexes;
    if (bDiscardSuffix) {
        vNewIndexes.clear();
    } else {
        vNewIndexes.erase(std::remove_if(vNewIndexes.begin(), vNewIndexes.end(),
                                         [u64Index](uint64_t u64LogIndex) {
                                             return u64LogIndex <= u64Index;
                                         }),
                          vNewIndexes.end());
    }
    const uint64_t u64Covered =
        bDiscardSuffix ? u64Index : std::max(lastIndexLocked(), u64Index);
    // - 水位任期：水位落在新快照边界上（日志清空或后缀被整体丢弃）时取新快照任期
    // - 否则幸存末条没变，沿用 ensure 已对齐到旧末条的任期。
    const uint64_t u64CoveredTerm =
        u64Covered == 0 ? 0
                        : (u64Covered == u64Index
                               ? u64Term
                               : m_upImpl->m_u64ConfEntryCoveredTerm);
    putConfEntryIndexes(batch, vNewIndexes, u64Covered, u64CoveredTerm);
    observeSnapshotPersistPhase("3", "prepare", tpPrepareStart);
    const auto tpWriteStart = std::chrono::steady_clock::now();
    const rocksdb::Status status = m_upImpl->m_upDb->Write(syncOptions(), &batch);
    observeSnapshotPersistPhase("3", "write", tpWriteStart);
    if (!status.ok()) {
        logWarn("engine.raft_snapshot_file_failed",
                {{"node_id", m_strNodeId}, {"error", status.ToString()}});
        return false;
    }
    m_upImpl->m_vConfEntryIndexes = std::move(vNewIndexes);
    m_upImpl->m_u64LastIndex = u64Covered;
    m_upImpl->m_bLastIndexKnown = true;
    m_upImpl->m_u64ConfEntryCoveredUpto = u64Covered;
    m_upImpl->m_u64ConfEntryCoveredTerm = u64CoveredTerm;
    m_u64SnapshotIndex = u64Index;
    m_u64SnapshotTerm = u64Term;
    return true;
}

bool RaftLog::saveSnapshotFile(SnapshotFileDescriptor desc, bool bMarkInstall) {
    // - 描述符可能未携带 commit_index（调用方只填了 path/bytes/sha256/index/term）：
    // 从文件头部回填（O(1) 读头，不读整份正文），避免把错误的提交边界写进 Raft 库。
    if (desc.m_u64CommitIndex == 0) {
        SnapshotFileHeader header;
        std::string strHeaderError;
        if (readSnapshotFileHeaderFromPath(desc.m_strPath, &header, &strHeaderError)) {
            desc.m_u64CommitIndex = header.m_u64CommitIndex;
        }
    }
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return publishSnapshotFileLocked(std::move(desc), bMarkInstall, std::nullopt, std::nullopt);
}

bool RaftLog::readBoundedSnapshotKeyLocked(const char *szKey, std::size_t nMaxBytes,
                                           std::string *pOut) const {
    if (m_upImpl->m_upDb == nullptr || szKey == nullptr || pOut == nullptr) {
        return false;
    }
    try {
        rocksdb::PinnableSlice sliceValue;
        const rocksdb::Status status = m_upImpl->m_upDb->Get(
            rocksdb::ReadOptions(), m_upImpl->m_upDb->DefaultColumnFamily(), szKey,
            &sliceValue);
        if (!status.ok() || sliceValue.size() == 0 || sliceValue.size() > nMaxBytes) {
            return false;
        }
        pOut->assign(sliceValue.data(), sliceValue.size());
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

bool RaftLog::snapshotKeyAbsentLocked(const char *szKey) const {
    if (m_upImpl->m_upDb == nullptr || szKey == nullptr) {
        return false;
    }
    try {
        rocksdb::PinnableSlice sliceValue;
        const rocksdb::Status status = m_upImpl->m_upDb->Get(
            rocksdb::ReadOptions(), m_upImpl->m_upDb->DefaultColumnFamily(), szKey,
            &sliceValue);
        return status.IsNotFound();
    } catch (const std::exception &) {
        return false;
    }
}

bool RaftLog::snapshotInlineBodyAndInstallMarkerAbsentLocked() const {
    return snapshotKeyAbsentLocked(kKeySnapshot) && snapshotKeyAbsentLocked(kKeySnapshotInstall);
}

bool RaftLog::saveSnapshotFileWithActivationWitness(SnapshotFileDescriptor desc) {
    // 公共包装保持原签名/语义：prepare 只读验证并捕获 token，finalize 在锁内复核后
    // 走既有同步批次发布。默认 fixture 路径为 nullopt（既有 owned-file 模式）。
    std::unique_ptr<PreparedActivationFileSnapshot> upPrepared =
        prepareActivationFileSnapshotPublication(std::move(desc), std::nullopt);
    if (upPrepared == nullptr) {
        return false;
    }
    return publishPreparedActivationFileSnapshot(std::move(upPrepared));
}

std::unique_ptr<RaftLog::PreparedActivationFileSnapshot>
RaftLog::prepareActivationFileSnapshotPublication(
    SnapshotFileDescriptor desc, std::optional<std::string_view> optRequiredCarryPath) {
    // ---- 1) 新文件/成对字节/描述符/见证：锁外只读，无任何写键 ----
    if (desc.m_u64CommitIndex == 0 || desc.m_u64CommitIndex != desc.m_u64Index) {
        return nullptr;
    }
    const std::optional<lineage_activation_snapshot::InlinePair> optNewPair =
        lineage_activation_snapshot::inspectFilePair(desc);
    if (!optNewPair.has_value()) {
        return nullptr;
    }
    const lineage_activation_pair::PairInspection newPairInspection =
        lineage_activation_pair::inspect(
            lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kPresent,
                                            std::string_view(optNewPair->m_strProof)},
            lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kPresent,
                                            std::string_view(optNewPair->m_strWatermark)});
    if (newPairInspection.m_eVerdict !=
            lineage_activation_pair::PairVerdict::kActivationPairShapeValid ||
        !newPairInspection.m_optRecord.has_value()) {
        return nullptr;
    }
    const uint64_t u64ActivationIndex = newPairInspection.m_optRecord->m_u64EntryIndex;
    if (u64ActivationIndex == 0 ||
        desc.m_strConfJson.size() > kMaxSnapshotFileDescriptorBytes) {
        return nullptr;
    }
    // 描述符字符串只生成一次，供见证摘要与实际写盘共用。
    const std::optional<std::string> optDescriptorJson = buildSnapshotFileDescriptorJson(desc);
    if (!optDescriptorJson.has_value() ||
        optDescriptorJson->size() > kMaxSnapshotFileDescriptorBytes) {
        return nullptr;
    }
    const std::optional<std::string> optWitness =
        buildActivationFileWitness(desc, *optDescriptorJson, optNewPair->m_strProof,
                                   optNewPair->m_strWatermark);
    if (!optWitness.has_value()) {
        return nullptr;
    }

    auto upPrepared = std::unique_ptr<PreparedActivationFileSnapshot>(
        new PreparedActivationFileSnapshot());
    upPrepared->m_pOwner = this;
    upPrepared->m_desc = std::move(desc);
    upPrepared->m_strDescriptorJson = *optDescriptorJson;
    upPrepared->m_strWitness = *optWitness;
    upPrepared->m_strProof = optNewPair->m_strProof;
    upPrepared->m_strWatermark = optNewPair->m_strWatermark;
    upPrepared->m_u64ActivationIndex = u64ActivationIndex;

    const SnapshotFileDescriptor &newDesc = upPrepared->m_desc;
    std::unique_lock<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_upDb == nullptr) {
        return nullptr;
    }
    // 绑定精确实例与当前打开生命周期；finalize 会复核同一 Impl/DB。
    upPrepared->m_pImpl = static_cast<void *>(m_upImpl.get());
    upPrepared->m_pDb = static_cast<void *>(m_upImpl->m_upDb.get());
    // 无待完成安装；边界正、严格前进、恰好是已应用检查点且不越过本地提交水位。
    if (!snapshotKeyAbsentLocked(kKeySnapshotInstall) || newDesc.m_u64Index == 0 ||
        newDesc.m_u64Index <= m_u64SnapshotIndex ||
        newDesc.m_u64Index > m_u64CommitIndex || newDesc.m_u64Index != lastApplied()) {
        return nullptr;
    }
    // 边界任期必须由保留条目独立点读确认。
    uint64_t u64BoundaryTerm = 0;
    try {
        rocksdb::PinnableSlice sliceBoundary;
        HistoryEntryView viewBoundary;
        if (!readEntrySliceForHistory(*m_upImpl->m_upDb, newDesc.m_u64Index, m_u64SnapshotIndex,
                                      &sliceBoundary) ||
            !parseEntryViewForHistory(sliceBoundary, &viewBoundary)) {
            return nullptr;
        }
        u64BoundaryTerm = viewBoundary.m_u64Term;
    } catch (const std::exception &) {
        return nullptr;
    }
    if (u64BoundaryTerm != newDesc.m_u64Term) {
        return nullptr;
    }
    // 证明记录条目必须为正且不晚于新边界/已应用检查点。
    if (u64ActivationIndex > newDesc.m_u64Index || u64ActivationIndex > lastApplied()) {
        return nullptr;
    }
    upPrepared->m_u64PreparedSnapshotIndex = m_u64SnapshotIndex;
    upPrepared->m_u64PreparedSnapshotTerm = m_u64SnapshotTerm;

    if (u64ActivationIndex > m_u64SnapshotIndex) {
        // ---- mint：仍保留的激活条目，严格历史证据 + 前置配置 verify（锁内）。 ----
        LogEntry entry;
        const std::optional<HistoricalApplyContext> optContext =
            historicalApplyContextLocked(u64ActivationIndex, &entry);
        if (!optContext.has_value() || entry.m_u64Index != u64ActivationIndex) {
            return nullptr;
        }
        const lineage_activation_pair::RawKey rawProof{
            lineage_activation_pair::KeyReadState::kPresent,
            std::string_view(upPrepared->m_strProof)};
        const lineage_activation_pair::RawKey rawWatermark{
            lineage_activation_pair::KeyReadState::kPresent,
            std::string_view(upPrepared->m_strWatermark)};
        if (lineage_activation_binding::verify(rawProof, rawWatermark, &entry, &*optContext) !=
            lineage_activation_binding::BindingVerdict::kMatchesRetainedEntry) {
            return nullptr;
        }
        upPrepared->m_bCarry = false;
        lkGuard.unlock();
        return upPrepared;
    }

    // ---- carry：激活条目已不在保留日志；只允许旧文件见证的完整 carry-forward ----
    if (m_u64SnapshotIndex == 0) {
        return nullptr;
    }
    // engaged 空串显式拒绝任何 carry。
    if (optRequiredCarryPath.has_value() && optRequiredCarryPath->empty()) {
        return nullptr;
    }
    // 与公开文件校验同口径：捕获旧原始键前，不得存在 inline body 或安装标记。
    if (!snapshotInlineBodyAndInstallMarkerAbsentLocked()) {
        return nullptr;
    }
    const uint64_t u64OldBoundaryIndex = m_u64SnapshotIndex;
    const uint64_t u64OldBoundaryTerm = m_u64SnapshotTerm;
    std::string strOldDescriptorRaw;
    std::string strOldWitnessRaw;
    if (!readBoundedSnapshotKeyLocked(kKeySnapshotFile, kMaxSnapshotFileDescriptorBytes,
                                      &strOldDescriptorRaw) ||
        !readBoundedSnapshotKeyLocked(kKeySnapshotActivationFileWitness,
                                      kMaxActivationFileWitnessBytes, &strOldWitnessRaw)) {
        return nullptr;
    }
    upPrepared->m_bCarry = true;
    upPrepared->m_strOldDescriptorRaw = std::move(strOldDescriptorRaw);
    upPrepared->m_strOldWitnessRaw = std::move(strOldWitnessRaw);
    upPrepared->m_u64OldBoundaryIndex = u64OldBoundaryIndex;
    upPrepared->m_u64OldBoundaryTerm = u64OldBoundaryTerm;
    lkGuard.unlock();
    // 旧文件全量校验锁外执行；显式路径选项在解析旧描述符后、打开文件之前比对。
    if (!verifyActivationFileWitnessCore(upPrepared->m_strOldDescriptorRaw,
                                         upPrepared->m_strOldWitnessRaw,
                                         upPrepared->m_strProof, upPrepared->m_strWatermark,
                                         u64OldBoundaryIndex, u64OldBoundaryTerm,
                                         optRequiredCarryPath)) {
        return nullptr;
    }
    return upPrepared;
}

bool RaftLog::publishPreparedActivationFileSnapshot(
    std::unique_ptr<PreparedActivationFileSnapshot> upPrepared) {
    if (upPrepared == nullptr || upPrepared->m_pOwner != this) {
        return false;
    }
    if (upPrepared->m_strDescriptorJson.empty() || upPrepared->m_strWitness.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    // owner + 同一稳定打开生命周期：Impl/DB 指针必须仍是 prepare 时的对象。
    if (static_cast<void *>(m_upImpl.get()) != upPrepared->m_pImpl ||
        m_upImpl->m_upDb == nullptr ||
        upPrepared->m_pDb != static_cast<void *>(m_upImpl->m_upDb.get())) {
        return false;
    }
    if (!snapshotKeyAbsentLocked(kKeySnapshotInstall)) {
        return false;
    }
    const SnapshotFileDescriptor &newDesc = upPrepared->m_desc;
    // 两代快照坐标都必须是 prepare 时捕获的同一现场（mint/carry 同一判据）。
    if (m_u64SnapshotIndex != upPrepared->m_u64PreparedSnapshotIndex ||
        m_u64SnapshotTerm != upPrepared->m_u64PreparedSnapshotTerm) {
        return false;
    }
    if (newDesc.m_u64Index == 0 || newDesc.m_u64Index <= m_u64SnapshotIndex ||
        newDesc.m_u64Index > m_u64CommitIndex || newDesc.m_u64Index != lastApplied()) {
        return false;
    }
    uint64_t u64BoundaryTerm = 0;
    try {
        rocksdb::PinnableSlice sliceBoundary;
        HistoryEntryView viewBoundary;
        if (!readEntrySliceForHistory(*m_upImpl->m_upDb, newDesc.m_u64Index, m_u64SnapshotIndex,
                                      &sliceBoundary) ||
            !parseEntryViewForHistory(sliceBoundary, &viewBoundary)) {
            return false;
        }
        u64BoundaryTerm = viewBoundary.m_u64Term;
    } catch (const std::exception &) {
        return false;
    }
    if (u64BoundaryTerm != newDesc.m_u64Term) {
        return false;
    }
    if (upPrepared->m_u64ActivationIndex > newDesc.m_u64Index ||
        upPrepared->m_u64ActivationIndex > lastApplied()) {
        return false;
    }
    if (!upPrepared->m_bCarry) {
        // mint：锁内重新推导 retained binding；任何状态变化都在写前失败。
        LogEntry entry;
        const std::optional<HistoricalApplyContext> optContext =
            historicalApplyContextLocked(upPrepared->m_u64ActivationIndex, &entry);
        if (!optContext.has_value() ||
            entry.m_u64Index != upPrepared->m_u64ActivationIndex) {
            return false;
        }
        const lineage_activation_pair::RawKey rawProof{
            lineage_activation_pair::KeyReadState::kPresent,
            std::string_view(upPrepared->m_strProof)};
        const lineage_activation_pair::RawKey rawWatermark{
            lineage_activation_pair::KeyReadState::kPresent,
            std::string_view(upPrepared->m_strWatermark)};
        if (lineage_activation_binding::verify(rawProof, rawWatermark, &entry, &*optContext) !=
            lineage_activation_binding::BindingVerdict::kMatchesRetainedEntry) {
            return false;
        }
    } else {
        // carry：只复核旧原始字节/坐标与 inline/marker 缺失；零旧文件扫描/读取。
        if (m_u64SnapshotIndex != upPrepared->m_u64OldBoundaryIndex ||
            m_u64SnapshotTerm != upPrepared->m_u64OldBoundaryTerm) {
            return false;
        }
        if (!snapshotInlineBodyAndInstallMarkerAbsentLocked()) {
            return false;
        }
        std::string strOldDescriptorRecheck;
        std::string strOldWitnessRecheck;
        if (!readBoundedSnapshotKeyLocked(kKeySnapshotFile, kMaxSnapshotFileDescriptorBytes,
                                          &strOldDescriptorRecheck) ||
            !readBoundedSnapshotKeyLocked(kKeySnapshotActivationFileWitness,
                                          kMaxActivationFileWitnessBytes, &strOldWitnessRecheck) ||
            strOldDescriptorRecheck != upPrepared->m_strOldDescriptorRaw ||
            strOldWitnessRecheck != upPrepared->m_strOldWitnessRaw) {
            return false;
        }
        if (m_u64CommitIndex < upPrepared->m_u64OldBoundaryIndex ||
            lastApplied() < upPrepared->m_u64OldBoundaryIndex) {
            return false;
        }
    }
    // 过期 latched 状态已在写前失败；existing locked writer 走同一 sync 批次，零文件扫描。
    std::optional<std::string> optWitness = std::move(upPrepared->m_strWitness);
    std::optional<std::string> optDescriptorJson = std::move(upPrepared->m_strDescriptorJson);
    SnapshotFileDescriptor desc = std::move(upPrepared->m_desc);
    return publishSnapshotFileLocked(std::move(desc), false, optWitness, optDescriptorJson);
}

bool RaftLog::verifyLocalActivationSnapshotFileWitness(std::string_view vProof,
                                                       std::string_view vWatermark) const {
    std::string strDescriptorRaw;
    std::string strWitnessRaw;
    uint64_t u64BoundaryIndex = 0;
    uint64_t u64BoundaryTerm = 0;
    {
        std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
        if (m_upImpl->m_upDb == nullptr ||
            !snapshotInlineBodyAndInstallMarkerAbsentLocked() ||
            !readBoundedSnapshotKeyLocked(kKeySnapshotFile, kMaxSnapshotFileDescriptorBytes,
                                          &strDescriptorRaw) ||
            !readBoundedSnapshotKeyLocked(kKeySnapshotActivationFileWitness,
                                          kMaxActivationFileWitnessBytes, &strWitnessRaw)) {
            return false;
        }
        u64BoundaryIndex = m_u64SnapshotIndex;
        u64BoundaryTerm = m_u64SnapshotTerm;
        if (u64BoundaryIndex == 0 || u64BoundaryTerm == 0 ||
            m_u64CommitIndex < u64BoundaryIndex || lastApplied() < u64BoundaryIndex) {
            return false;
        }
    }
    // 锁外严格解析/扫描；不做任何文件 IO 在锁内。
    if (!verifyActivationFileWitnessCore(strDescriptorRaw, strWitnessRaw, vProof, vWatermark,
                                         u64BoundaryIndex, u64BoundaryTerm)) {
        return false;
    }
    // 扫描后回到同一把锁复核实读字节与边界/提交/应用状态未变。
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_upDb == nullptr || !snapshotInlineBodyAndInstallMarkerAbsentLocked()) {
        return false;
    }
    std::string strDescriptorRecheck;
    std::string strWitnessRecheck;
    if (!readBoundedSnapshotKeyLocked(kKeySnapshotFile, kMaxSnapshotFileDescriptorBytes,
                                      &strDescriptorRecheck) ||
        !readBoundedSnapshotKeyLocked(kKeySnapshotActivationFileWitness,
                                      kMaxActivationFileWitnessBytes, &strWitnessRecheck) ||
        strDescriptorRecheck != strDescriptorRaw || strWitnessRecheck != strWitnessRaw) {
        return false;
    }
    return m_u64SnapshotIndex == u64BoundaryIndex && m_u64SnapshotTerm == u64BoundaryTerm &&
           m_u64CommitIndex >= u64BoundaryIndex && lastApplied() >= u64BoundaryIndex;
}

std::optional<RaftLog::SnapshotFileRecord> RaftLog::loadSnapshotFile() const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    std::string strValue;
    const rocksdb::Status status =
        m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeySnapshotFile, &strValue);
    if (status.IsNotFound()) {
        return std::nullopt;
    }
    if (!status.ok()) {
        throw std::runtime_error("Raft 快照描述符读取失败: " + status.ToString());
    }
    SnapshotFileRecord record;
    const Json js = parseJsonStrict(strValue, "SnapshotFileRecord");
    record.m_desc.m_strPath = js.value("path", std::string());
    record.m_desc.m_u64Bytes = js.value("bytes", uint64_t{0});
    record.m_desc.m_strSha256 = js.value("sha256", std::string());
    record.m_desc.m_u64Index = js.value("index", uint64_t{0});
    record.m_desc.m_u64Term = js.value("term", uint64_t{0});
    record.m_desc.m_u64CommitIndex = js.value("commit_index", uint64_t{0});
    if (js.contains("conf")) {
        // - 旧描述符无 conf：保留空串，由安装侧按当前配置保守处理。
        record.m_desc.m_strConfJson = canonicalJson(js.at("conf"));
    }
    if (record.m_desc.m_strPath.empty()) {
        return std::nullopt;  // 形状异常：当作没有描述符（调用方回退旧正文/失败）
    }
    return record;
}

std::optional<RaftLog::SnapshotInstallMarker> RaftLog::pendingSnapshotInstall() const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    std::string strValue;
    const rocksdb::Status status =
        m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeySnapshotInstall, &strValue);
    if (status.IsNotFound()) {
        return std::nullopt;
    }
    if (!status.ok()) {
        throw std::runtime_error("Raft 安装标记读取失败: " + status.ToString());
    }
    SnapshotInstallMarker marker;
    try {
        const Json js = parseJsonStrict(strValue, "SnapshotInstallMarker");
        marker.m_u64Index = js.value("index", uint64_t{0});
        marker.m_u64Term = js.value("term", uint64_t{0});
        marker.m_strSha256 = js.value("sha256", std::string());
        // - format:3 安装标记额外携带文件描述符（path/bytes/sha256）。缺失即旧正文安装。
        marker.m_desc.m_strPath = js.value("path", std::string());
        marker.m_desc.m_u64Bytes = js.value("bytes", uint64_t{0});
        marker.m_desc.m_strSha256 = marker.m_strSha256;
        marker.m_desc.m_u64Index = marker.m_u64Index;
        marker.m_desc.m_u64Term = marker.m_u64Term;
        if (js.contains("conf")) {
            marker.m_desc.m_strConfJson = canonicalJson(js.at("conf"));
        }
    } catch (const std::exception &) {
        // - 标记损坏：保守视为"安装未完成"，但无从判定索引/校验值。返回一个空索引
        // 标记让启动路径发现"标记存在但不可解析"并拒绝启动（fail-closed）。
        return SnapshotInstallMarker{};
    }
    return marker;
}

bool RaftLog::hasNoSnapshotEvidenceForRetainedStartup() const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    // 库未打开：失败关闭，绝不把空句柄当成“无快照证据”。
    if (m_upImpl->m_upDb == nullptr) {
        return false;
    }
    // 快照边界与正文原子持久化：非零边界本身就证明存在快照，无需读取正文。
    if (m_u64SnapshotIndex != 0 || m_u64SnapshotTerm != 0) {
        return false;
    }
    // 三个键各自一次四参 Get（默认 CF + PinnableSlice）；只判 IsNotFound，不解析、不复制。
    // 任何非 IsNotFound（IO/损坏）、异常或键存在都失败关闭。
    const auto fnKeyAbsent = [this](const char *szKey) -> bool {
        try {
            rocksdb::PinnableSlice sliceValue;
            const rocksdb::Status status = m_upImpl->m_upDb->Get(
                rocksdb::ReadOptions(), m_upImpl->m_upDb->DefaultColumnFamily(), szKey,
                &sliceValue);
            return status.IsNotFound();
        } catch (const std::exception &) {
            return false;
        } catch (...) {
            return false;
        }
    };
    return fnKeyAbsent(kKeySnapshot) && fnKeyAbsent(kKeySnapshotFile) &&
           fnKeyAbsent(kKeySnapshotInstall);
}

bool RaftLog::snapshotMatchesMarker(const SnapshotInstallMarker &marker) const {
    // - format:3：标记引用不可变文件，校验走文件 total_sha256（由调用方用描述符逐字节
    // 重算）；此处只校验"文件存在且大小与描述符一致"（O(1)，不读整份正文）。
    if (marker.isFile()) {
        std::error_code resEc;
        if (!fs::is_regular_file(marker.m_desc.m_strPath, resEc) || resEc) {
            return false;
        }
        std::error_code resSizeEc;
        const uint64_t u64Bytes = fs::file_size(marker.m_desc.m_strPath, resSizeEc);
        return !resSizeEc && u64Bytes == marker.m_desc.m_u64Bytes;
    }
    const auto optSnapshot = loadSnapshot();
    if (!optSnapshot.has_value()) {
        return false;
    }
    return sha256Hex(*optSnapshot) == marker.m_strSha256;
}

bool RaftLog::completeSnapshotInstall(uint64_t u64Index) {
    std::scoped_lock lkGuard(m_upImpl->m_mtx, m_upImpl->m_mtxApplied);
    // 故障注入点（第三个边界）：安装收尾这一步持久化失败但不崩溃
    //
    // - 命中时按落盘失败处理：标记保留、内存边界不前进，安装仍处未完成状态
    // 调用方据此走失败分支（不ACK），重启后仍据标记重入恢复。
    // - 生产构建恒不触发。
    if (failpointTriggered("snapshot_install_complete_persist_failed")) {
        logWarn("engine.raft_snapshot_install_complete_failed",
                {{"node_id", m_strNodeId}, {"error", "failpoint"}});
        return false;
    }
    // commit_index 与 last_applied 同步推进到安装索引并清除标记
    //
    // - 同一 sync 批次：成功返回后该次安装才算完成；崩在批次前则标记仍在，重启重入恢复。
    // - commit_index 只增不减：pending 期间可能已收过 AppendEntries 把 commit_index
    // 推高并持久化（apply 被挡但边界已落盘）；此处取它与安装索引的较大者，不得回退
    // 否则下一次心跳要从更低位重新推进（本身安全，但会做无谓的重放）。
    const uint64_t u64Commit = std::max(m_u64CommitIndex, u64Index);
    rocksdb::WriteBatch batch;
    batch.Put(kKeyCommitIndex, std::to_string(u64Commit));
    batch.Put(kKeyLastApplied, std::to_string(u64Index));
    batch.Delete(kKeySnapshotInstall);
    // P4 2B1a/2B1c：安装收尾同样清除 inline 与文件激活见证（安装来源不携带本机见证）。
    batch.Delete(kKeySnapshotActivationWitness);
    batch.Delete(kKeySnapshotActivationFileWitness);
    const rocksdb::Status status = m_upImpl->m_upDb->Write(syncOptions(), &batch);
    if (!status.ok()) {
        logWarn("engine.raft_snapshot_install_complete_failed",
                {{"node_id", m_strNodeId}, {"error", status.ToString()}});
        return false;
    }
    m_u64CommitIndex = u64Commit;
    m_u64LastApplied = u64Index;
    return true;
}

std::optional<std::string> RaftLog::loadSnapshot() const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    std::string strValue;
    const rocksdb::Status status =
        m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), kKeySnapshot, &strValue);
    if (status.IsNotFound()) {
        return std::nullopt;
    }
    if (!status.ok()) {
        throw std::runtime_error("Raft 快照读取失败: " + status.ToString());
    }
    return strValue;
}

bool RaftLog::verifyLocalActivationSnapshotWitness(std::string_view vProof,
                                                   std::string_view vWatermark) const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    // 公开入口只获取一次锁；锁定内核不取锁，写入方 carry 分支可直接复用。
    return verifyLocalActivationSnapshotWitnessLocked(vProof, vWatermark);
}

bool RaftLog::verifyLocalActivationSnapshotWitnessLocked(std::string_view vProof,
                                                         std::string_view vWatermark) const {
    // **调用方须已持 m_upImpl->m_mtx**：本函数不取锁，避免与写入方的同步批次嵌套。
    if (m_upImpl->m_upDb == nullptr) {
        return false;
    }
    try {
        // 0) 传入的原始成对字节先按预算拒绝，避免超限哈希/比较工作。
        if (vProof.size() > lineage_activation_pair::detail::kMaxProofBytes ||
            vWatermark.size() > lineage_activation_pair::detail::kMaxWatermarkBytes) {
            return false;
        }
        // 1) 见证键：四参 Get 到 PinnableSlice；缺失/IO/超限都在解析前失败关闭。
        rocksdb::PinnableSlice sliceWitness;
        const rocksdb::Status statusWitness = m_upImpl->m_upDb->Get(
            rocksdb::ReadOptions(), m_upImpl->m_upDb->DefaultColumnFamily(),
            kKeySnapshotActivationWitness, &sliceWitness);
        if (!statusWitness.ok() || sliceWitness.size() == 0 ||
            sliceWitness.size() > kMaxActivationWitnessBytes) {
            return false;
        }
        const std::string_view vWitness(sliceWitness.data(), sliceWitness.size());
        if (vWitness.find('\0') != std::string_view::npos ||
            !lineage_cv13::detail::withinContainerDepth(
                vWitness, lineage_activation_snapshot::kMaxSnapshotContainerDepth)) {
            return false;
        }
        const Json jsWitness = parseJsonStrict(vWitness, "activation snapshot witness");
        // 封闭字段集合：恰好六个键，缺一或多一都拒绝。
        if (!jsWitness.is_object() || jsWitness.size() != 6 ||
            !jsWitness.contains("version") || !jsWitness.contains("boundary_index") ||
            !jsWitness.contains("boundary_term") || !jsWitness.contains("snapshot_sha256") ||
            !jsWitness.contains("proof_sha256") || !jsWitness.contains("watermark_sha256")) {
            return false;
        }
        // 只接受写入方产生的规范字节（键升序、紧凑、严格 UTF-8）。
        const std::string strCanonicalWitness = canonicalJson(jsWitness);
        if (std::string_view(strCanonicalWitness) != vWitness) {
            return false;
        }
        const auto fnUnsigned = [](const Json &jsObject, const char *szKey, uint64_t *pOut) {
            const auto iterField = jsObject.find(szKey);
            if (iterField == jsObject.end() || !iterField->is_number_unsigned()) {
                return false;
            }
            *pOut = iterField->get<uint64_t>();
            return true;
        };
        uint64_t u64Version = 0;
        uint64_t u64BoundaryIndex = 0;
        uint64_t u64BoundaryTerm = 0;
        if (!fnUnsigned(jsWitness, "version", &u64Version) ||
            u64Version != kActivationWitnessVersion ||
            !fnUnsigned(jsWitness, "boundary_index", &u64BoundaryIndex) ||
            !fnUnsigned(jsWitness, "boundary_term", &u64BoundaryTerm) ||
            u64BoundaryIndex == 0 || u64BoundaryTerm == 0) {
            return false;
        }
        const auto fnDigest = [&jsWitness](const char *szKey, std::string *pOut) {
            const auto iterField = jsWitness.find(szKey);
            if (iterField == jsWitness.end() || !iterField->is_string()) {
                return false;
            }
            const std::string &strValue = iterField->get_ref<const std::string &>();
            if (!isHexSha256(strValue)) {
                return false;
            }
            *pOut = strValue;
            return true;
        };
        std::string strSnapshotSha;
        std::string strProofSha;
        std::string strWatermarkSha;
        if (!fnDigest("snapshot_sha256", &strSnapshotSha) ||
            !fnDigest("proof_sha256", &strProofSha) ||
            !fnDigest("watermark_sha256", &strWatermarkSha)) {
            return false;
        }
        // 2) 持久化的安装标记与 format:3 描述符必须**实际不存在**（四参 Get，只判状态）。
        const auto fnKeyAbsent = [this](const char *szKey) -> bool {
            rocksdb::PinnableSlice sliceValue;
            const rocksdb::Status status = m_upImpl->m_upDb->Get(
                rocksdb::ReadOptions(), m_upImpl->m_upDb->DefaultColumnFamily(), szKey,
                &sliceValue);
            return status.IsNotFound();
        };
        if (!fnKeyAbsent(kKeySnapshotInstall) || !fnKeyAbsent(kKeySnapshotFile)) {
            return false;
        }
        // 3) 实际持久化边界必须为正且与见证一致；本机 commit/applied 必须覆盖该边界。
        if (m_u64SnapshotIndex == 0 || m_u64SnapshotIndex != u64BoundaryIndex ||
            m_u64SnapshotTerm != u64BoundaryTerm) {
            return false;
        }
        if (m_u64CommitIndex < u64BoundaryIndex || lastApplied() < u64BoundaryIndex) {
            return false;
        }
        // 4) 内联正文：存在、有界，先判尺寸再复制；正文 SHA 必须与见证一致。
        rocksdb::PinnableSlice sliceBody;
        const rocksdb::Status statusBody = m_upImpl->m_upDb->Get(
            rocksdb::ReadOptions(), m_upImpl->m_upDb->DefaultColumnFamily(), kKeySnapshot,
            &sliceBody);
        if (!statusBody.ok() || sliceBody.size() == 0 ||
            sliceBody.size() > kMaxInlineSnapshotBytes) {
            return false;
        }
        const std::string strBody(sliceBody.data(), sliceBody.size());
        sliceBody.Reset();
        if (sha256Hex(strBody) != strSnapshotSha) {
            return false;
        }
        // 5) 从本地 format2 正文有界提取成对字节，并要求与传入的精确原始字节逐字节相同。
        const std::optional<lineage_activation_snapshot::InlinePair> optPair =
            lineage_activation_snapshot::inspectInlinePair(strBody, u64BoundaryIndex,
                                                           u64BoundaryTerm);
        if (!optPair.has_value()) {
            return false;
        }
        // 证明记录自身的激活条目必须为正，且**不晚于**快照边界（允许更早：如激活 4、边界 6）。
        const lineage_activation_pair::PairInspection recordInspection =
            lineage_activation_pair::inspect(
                lineage_activation_pair::RawKey{
                    lineage_activation_pair::KeyReadState::kPresent,
                    std::string_view(optPair->m_strProof)},
                lineage_activation_pair::RawKey{
                    lineage_activation_pair::KeyReadState::kPresent,
                    std::string_view(optPair->m_strWatermark)});
        if (recordInspection.m_eVerdict !=
                lineage_activation_pair::PairVerdict::kActivationPairShapeValid ||
            !recordInspection.m_optRecord.has_value()) {
            return false;
        }
        const uint64_t u64RecordEntryIndex = recordInspection.m_optRecord->m_u64EntryIndex;
        if (u64RecordEntryIndex == 0 || u64RecordEntryIndex > u64BoundaryIndex) {
            return false;
        }
        if (optPair->m_strProof.size() != vProof.size() ||
            std::string_view(optPair->m_strProof) != vProof ||
            optPair->m_strWatermark.size() != vWatermark.size() ||
            std::string_view(optPair->m_strWatermark) != vWatermark) {
            return false;
        }
        // 6) 两枚摘要必须同时匹配传入字节（与正文抽出的字节相同）。不做任何授权/资格重建。
        return sha256Hex(vProof) == strProofSha && sha256Hex(vWatermark) == strWatermarkSha;
    } catch (const std::exception &) {
        return false;  // 读取/解析/序列化异常：不猜测。
    }
}

// - 引导命令队列（最小骨架）

std::string RaftLog::adminQueueKey(uint64_t u64Seq) {
    return std::string(kRaftAdminQueuePrefix) + encodeUint64(u64Seq);
}

bool RaftLog::putAdminQueueEntry(uint64_t u64Seq, const std::string &strPayload) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    // - 与 Raft 日志同一持久化承诺：返回成功后队列项必须能在崩溃后存活，否则
    // "入队即视为管理操作已受理"就会丢失用户的吊销请求。
    const rocksdb::Status status =
        m_upImpl->m_upDb->Put(syncOptions(), adminQueueKey(u64Seq), strPayload);
    if (!status.ok()) {
        logWarn("engine.raft_admin_queue_put_failed",
                {{"node_id", m_strNodeId}, {"seq", u64Seq}, {"error", status.ToString()}});
        return false;
    }
    return true;
}

std::vector<std::pair<uint64_t, std::string>> RaftLog::listAdminQueueEntries(int nMaxCount) const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return listSeqEntriesForKey(*m_upImpl->m_upDb, kRaftAdminQueuePrefix, nMaxCount);
}

std::optional<std::string> RaftLog::getAdminQueueEntry(uint64_t u64Seq,
                                                      bool *pbReadError) const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return getKeyDistinguishingNotFound(*m_upImpl->m_upDb, adminQueueKey(u64Seq), u64Seq,
                                        "engine.raft_admin_queue_entry_get_failed", m_strNodeId,
                                        pbReadError);
}

bool RaftLog::removeAdminQueueEntry(uint64_t u64Seq) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    const rocksdb::Status status =
        m_upImpl->m_upDb->Delete(syncOptions(), adminQueueKey(u64Seq));
    if (status.IsNotFound()) {
        return true;
    }
    if (!status.ok()) {
        logWarn("engine.raft_admin_queue_remove_failed",
                {{"node_id", m_strNodeId}, {"seq", u64Seq}, {"error", status.ToString()}});
        return false;
    }
    return true;
}

// 队列诊断与失败归档族
//
// - 三个族（queue/status/archive）只在键前缀上不同，读写形状完全一致；都走 sync 落盘，
// 因为它们表达的是"本节点已持久化判定的运维事实"，不能因掉电而回退。

std::string RaftLog::adminQueueStatusKey(uint64_t u64Seq) {
    return std::string(kRaftAdminQueueStatusPrefix) + encodeUint64(u64Seq);
}

std::string RaftLog::adminQueueArchiveKey(uint64_t u64Seq) {
    return std::string(kRaftAdminQueueArchivePrefix) + encodeUint64(u64Seq);
}

bool RaftLog::putAdminQueueStatus(uint64_t u64Seq, const std::string &strPayload) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_bFailNextAdminQueueStatusPut) {
        m_upImpl->m_bFailNextAdminQueueStatusPut = false;  // 测试缝：只失败一次
        return false;
    }
    const rocksdb::Status status =
        m_upImpl->m_upDb->Put(syncOptions(), adminQueueStatusKey(u64Seq), strPayload);
    if (!status.ok()) {
        logWarn("engine.raft_admin_queue_status_put_failed",
                {{"node_id", m_strNodeId}, {"seq", u64Seq}, {"error", status.ToString()}});
        return false;
    }
    return true;
}

std::optional<std::string> RaftLog::getAdminQueueStatus(uint64_t u64Seq,
                                                       bool *pbReadError) const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return getKeyDistinguishingNotFound(*m_upImpl->m_upDb, adminQueueStatusKey(u64Seq), u64Seq,
                                        "engine.raft_admin_queue_status_get_failed", m_strNodeId,
                                        pbReadError);
}

std::vector<std::pair<uint64_t, std::string>> RaftLog::listAdminQueueStatuses(int nMaxCount) const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return listSeqEntriesForKey(*m_upImpl->m_upDb, kRaftAdminQueueStatusPrefix, nMaxCount);
}

bool RaftLog::putAdminQueueArchive(uint64_t u64Seq, const std::string &strPayload) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    const rocksdb::Status status =
        m_upImpl->m_upDb->Put(syncOptions(), adminQueueArchiveKey(u64Seq), strPayload);
    if (!status.ok()) {
        logWarn("engine.raft_admin_queue_archive_put_failed",
                {{"node_id", m_strNodeId}, {"seq", u64Seq}, {"error", status.ToString()}});
        return false;
    }
    return true;
}

std::optional<std::string> RaftLog::getAdminQueueArchive(uint64_t u64Seq,
                                                        bool *pbReadError) const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return getKeyDistinguishingNotFound(*m_upImpl->m_upDb, adminQueueArchiveKey(u64Seq), u64Seq,
                                        "engine.raft_admin_queue_archive_get_failed", m_strNodeId,
                                        pbReadError);
}

std::vector<std::pair<uint64_t, std::string>> RaftLog::listAdminQueueArchives(int nMaxCount) const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    return listSeqEntriesForKey(*m_upImpl->m_upDb, kRaftAdminQueueArchivePrefix, nMaxCount);
}

bool RaftLog::removeAdminQueueEntryAndStatus(uint64_t u64Seq) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_bFailNextAdminQueueRemove) {
        m_upImpl->m_bFailNextAdminQueueRemove = false;  // 测试缝：只失败一次
        return false;
    }
    // - 条目与诊断在同一 sync WriteBatch：不存在"条目已删、诊断还在"的中间态，
    // 因此序号复用不会读到陈旧诊断（diagnostics 与条目共享同一 seq 生命周期）。
    rocksdb::WriteBatch batch;
    batch.Delete(adminQueueKey(u64Seq));
    batch.Delete(adminQueueStatusKey(u64Seq));
    const rocksdb::Status status = m_upImpl->m_upDb->Write(syncOptions(), &batch);
    if (!status.ok()) {
        logWarn("engine.raft_admin_queue_remove_failed",
                {{"node_id", m_strNodeId}, {"seq", u64Seq}, {"error", status.ToString()}});
        return false;
    }
    return true;
}

void RaftLog::failNextAdminQueueStatusPutForTest() {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_bFailNextAdminQueueStatusPut = true;
}

bool RaftLog::ackAdminQueueFailure(uint64_t u64Seq, const std::string &strArchivePayload) {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (g_bFailNextAdminQueueAckForTest.exchange(false)) {
        return false;  // 测试缝：只失败一次
    }
    // - 归档（处置回执）、原条目、诊断三键同一 sync WriteBatch（§10.2）：原子性保证
    // "确认处置"不会留下任何半完成状态，重启后要么仍 blocked、要么已彻底归档。
    rocksdb::WriteBatch batch;
    batch.Put(adminQueueArchiveKey(u64Seq), strArchivePayload);
    batch.Delete(adminQueueKey(u64Seq));
    batch.Delete(adminQueueStatusKey(u64Seq));
    const rocksdb::Status status = m_upImpl->m_upDb->Write(syncOptions(), &batch);
    if (!status.ok()) {
        logWarn("engine.raft_admin_queue_ack_failed",
                {{"node_id", m_strNodeId}, {"seq", u64Seq}, {"error", status.ToString()}});
        return false;
    }
    return true;
}

void RaftLog::failNextAdminQueueAckForTest() {
    g_bFailNextAdminQueueAckForTest.store(true);
}

void RaftLog::failNextAdminQueueRemoveForTest() {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_bFailNextAdminQueueRemove = true;
}

uint64_t RaftLog::nextAdminQueueSeq() const {
    std::lock_guard<std::mutex> lkGuard(m_upImpl->m_mtx);
    // 大端序号键的字典序 == 数值序，因此"前缀内最后一个合法队列键"的序号即最大序号
    //
    // - 反向 SeekForPrev 避免全量扫描（队列可能有历史残留项）。
    // - 上界保留 prefix + 8×0xFF：它等于队列键的最大可能形态（seq=UINT64_MAX），
    // 因此任意序号的队列键都落在界内。若改用 prefix + "0"（0x30）之类的窄上界，序号首字节 ≥ 0x30
    // 的键会落到界外，SeekForPrev 找不到它们而把 seq 重置为 1、覆盖既有条目
    // 那是同一个丢数据缺陷的另一种触发方式，不能用来"排除兄弟族"。
    //
    // 兄弟族 admin_queue_status/、admin_queue_archive/ 与队列共享 "admin_queue" 字面，
    // 但第 12 字节是 '_'（0x5F）> 队列前缀里的 '/'（0x2F），本就排在上界之外，因此正常
    // 情况下 SeekForPrev 直接命中最大队列键。真正的风险是"上界内出现一个非队列键"
    // （前缀常量的形态被改动、或有人往 queue 前缀下写了诊断/标记键）：旧实现解析失败即
    // 返回 1，那会让第二条入队命令覆盖 seq=1。所以命中后一律校验"前缀 + 恰好 8 字节"，
    // 不合法就按"族前缀之前"回退继续找，绝不把解析失败当成"没有队列键"。
    const size_t nPrefixLen = std::strlen(kRaftAdminQueuePrefix);
    std::unique_ptr<rocksdb::Iterator> upIter(
        m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions()));
    upIter->SeekForPrev(std::string(kRaftAdminQueuePrefix) +
                        std::string(8, static_cast<char>(0xFF)));
    while (upIter->Valid()) {
        const std::string strKey = upIter->key().ToString();
        uint64_t u64Seq = 0;
        if (parseAdminQueueKey(strKey, u64Seq)) {
            return u64Seq + 1;
        }
        if (strKey.compare(0, nPrefixLen, kRaftAdminQueuePrefix) < 0) {
            break;  // 已退到队列前缀之前：前缀内没有合法队列键
        }
        // 命中的是 "admin_queue_<族名>/<…>"
        // 形态的兄弟族键（或其它带分隔的残键）跳到该族前缀之前（严格更小的位置
        //
        // - 循环必然终止），下一轮要么命中队列键、要么命中另一个族。
        // - 每个族最多多一次 SeekForPrev，不退化成逐键前扫。
        const size_t nSlash = strKey.find('/', nPrefixLen);
        if (nSlash == std::string::npos) {
            upIter->Prev();  // 无分隔的残键：退一个键继续（位置仍严格前移）
            continue;
        }
        upIter->SeekForPrev(strKey.substr(0, nSlash));
    }
    return 1;
}

}  // namespace engine
}  // namespace sp
