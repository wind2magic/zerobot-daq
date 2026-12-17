#pragma once

/**
 * @file raftlog.h
 * @brief Raft 日志与持久化状态的读写。
 *
 * 依据 `docs/store-architecture.md` §2/§5 与 `docs/store-design.md` §3。持久化 currentTerm、
 * votedFor、日志条目、快照元数据与成员配置；日志条目是状态机的唯一输入。
 *
 * 约束：
 *   - 所有条目落盘后才可对外声称已接受：AppendEntries 成功响应意味着已持久化，否则崩溃后
 *     会丢失已承诺的日志。
 *   - 任期、投票、日志、快照与边界都是已承诺状态，一律 sync 写；磁盘失败向上传播，调用方
 *     不得认为边界已推进。
 *   - 本库与状态机同一实例目录但相互独立，队列、诊断与归档键都留在这里：不参与 Raft 复制，
 *     不进快照导出与恢复。
 */

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rocksdb/db.h>

#include "common/config.h"
#include "engine/snapshotfile.h"

namespace sp {
namespace engine {

class RaftNode;
namespace lineage_evidence_fixture {
class PreparedActivationFileSnapshotHarness;
}  // namespace lineage_evidence_fixture

/** @brief 日志条目：term、index 与载荷（状态机命令的序列化形式）。 */
struct LogEntry {
    uint64_t m_u64Term = 0;
    uint64_t m_u64Index = 0;
    std::string m_strPayload;
};

/**
 * @brief Raft 成员配置的持久化快照，投票集与 learner 集。
 *
 * - `m_u64ConfIndex` 是产生该配置的日志索引，0 表示由 CLUSTER_NODES 播种。
 * - `m_u64CommittedIndex` 是该配置已提交的索引，0 表示播种后尚未发生过变更。
 */
struct RaftConfState {
    uint64_t m_u64ConfIndex = 0;
    uint64_t m_u64CommittedIndex = 0;
    std::vector<std::string> m_vVoters;
    std::vector<std::string> m_vLearners;
    // 键不存在（旧库首次启动）时为 false；由 seedConfState 播种后变 true。
    bool m_bSeeded = false;
};

/** @brief 成员配置的稳定 JSON 表示，快照描述符与 Raft 库共用。 */
std::string encodeConfStateJson(const RaftConfState &state);
/**
 * @brief 解析成员配置 JSON 并做形状校验。
 * @param pstrError [out] 可选失败原因。
 * @return voters 非空、每项非空、无重复才返回 true。
 */
bool parseConfStateJson(std::string_view vJson, RaftConfState *pState, std::string *pstrError);

/**
 * @brief 引导命令队列的键前缀，键为前缀加大端 uint64 序号。
 *
 * 队列与 Raft 日志同库（`raft/`），但不参与快照导出与恢复，也不参与 Raft 复制；因此本节点
 * 的快照 restore 与日志压缩都不会碰它。
 */
inline constexpr char kRaftAdminQueuePrefix[] = "admin_queue/";

/**
 * @brief 队列诊断与失败归档的键前缀（§10.1/§10.2），键为前缀加大端 uint64 序号。
 *
 * - 与队列同库（`raft/`）：不写 MetaState、不参与 Raft 复制、不进快照导出与恢复。
 * - 诊断由本节点消费器在确定性业务失败或无法解析时写入（sync 落盘），含序号、admin_op_id、
 *   动作、脱敏目标、失败码与必要结果，不复制命令中的凭据正文。
 * - 归档由离线处置入口（inspect-admin-queue / ack-admin-queue-failure）在确认失败时写入，
 *   与源条目一起构成「该失败已被人工处置」的凭证。
 */
inline constexpr char kRaftAdminQueueStatusPrefix[] = "admin_queue_status/";
inline constexpr char kRaftAdminQueueArchivePrefix[] = "admin_queue_archive/";

/**
 * @brief 单轮 AppendEntries 携带日志载荷的累计字节预算：1 MiB。
 *
 * - 64 条大命令（长 manifest、批量标注 JSONL）可产生数 MiB 的单条消息，与 100 ms 的
 *   `kRaftRpcTimeoutMs` 常规截止冲突：慢链路传不完即超时，Leader 视对端不可达。
 * - 1 MiB 序列化在 5 ms 以内、一次 sync 在数十 ms 内可完成，给每轮复制耗时一个稳定上界。
 * - 与条数上限 64 取先命中者；首条超预算仍必须携带，否则复制死锁。
 */
inline constexpr uint64_t kAppendEntriesByteBudget = 1ULL << 20;

/**
 * @brief Raft 持久化状态：term、投票、日志、成员配置与快照边界。
 *
 * 用 RocksDB 单独一个库存放（与状态机同一实例目录），不自研 WAL。
 */
class RaftLog {
public:
    RaftLog(Config pConfig, const std::string &strNodeId);
    ~RaftLog();
    RaftLog(const RaftLog &) = delete;
    RaftLog &operator=(const RaftLog &) = delete;

    /** @brief 打开 Raft 库；旧数据目录缺少配置条目索引键时在此补齐一次。 */
    void open();
    /**
     * @brief 只读打开，仅当 `raft/` 已存在时可用，不创建目录或 DB、不写任何键。
     *
     * @note 目录不存在或数据库损坏一律抛出，由调用方报「检测未完成」；不建库后报健康。
     */
    void openReadOnly();
    void close();

    /**
     * @brief 日志体检结果：条目索引连续性、边界自洽性与首个缺失索引。
     *
     * 只迭代，不修改任何状态。
     */
    struct LogContinuityReport {
        bool m_bComplete = false;     // 迭代跑完（扫描出错 → false）
        bool m_bContiguous = false;   // (snapshot_index, last_index] 内无空洞且起止一致
        bool m_bBoundsSane = false;   // snapshot_index <= last_applied <= commit_index <= last_index
        uint64_t m_u64Entries = 0;
        uint64_t m_u64FirstIndex = 0;
        uint64_t m_u64LastIndex = 0;
        uint64_t m_u64MissingIndex = 0;  // 首个缺失索引（0 表示无）
        std::string m_strError;          // m_bComplete=false 时的原因
    };
    /** @brief 只读体检当前日志；`m_bComplete` 为 false 时调用方须报「检测未完成」。 */
    LogContinuityReport inspectLogContinuity() const;

    /**
     * @brief 已提交条目 `u64EntryIndex` 的**只读**历史施加上下文（P4 Stage B1.1，无运行时消费者）。
     *
     * 供将来在 apply 时取得「该条目生效**之前**的成员配置」。本切片只解析既有日志与既有
     * 持久化配置，**不**写任何键、不改提交/日志/复制/回放行为，也不分配状态码。
     *
     * 判定顺序（任一步不满足即 `std::nullopt`，绝不回退到"当前 live 配置"）：
     * 1. 库必须已打开；`u64EntryIndex != 0`，且必须是**仍保留**的精确条目
     *    （`u64EntryIndex > snapshotIndex` 且能读到该键）；超过**持久化** commitIndex 也不可用。
     * 2. 持久化安装标记不得存在；标记读取失败同样不可用。
     * 3. 从 `u64EntryIndex - 1` 起**逐条连续**向前走（缺口、读失败、非候选解析失败都不可用），
     *    直到遇到索引处**完整**且 `conf_index` 严格等于该物理条目的 `raft_conf`；
     *    或走到快照边界。
     * 4. 找不到保留的前置配置时，**仅当**持久化配置明确播种且 index=committed_index=0、
     *    且 `snapshotIndex == 0` 才采用它；否则不可用。
     *
     * 预算：最多回看 4096 条、累计载荷（含目标条目）≤ 8 MiB；超出即不可用（不跳过、不截断）。
     * 上下文条目的 term 取自**目标条目本身**；成员配置按已提交口径返回
     * （index = conf_index, committed_index = conf_index），不采用"条目之后"的 live 配置。
     *
     * @note 压缩到快照边界之后、且前缀里没有保留配置时**不可用**；快照锚点由后续阶段补充。
     */
    struct HistoricalApplyContext {
        uint64_t m_u64EntryIndex = 0;
        uint64_t m_u64EntryTerm = 0;
        RaftConfState m_predecessorConf;  // 已提交口径：index == committed_index == conf_index
    };
    std::optional<HistoricalApplyContext> historicalApplyContext(uint64_t u64EntryIndex) const;
    /**
     * @brief 已提交条目的一次**自有**观测：原始 LogEntry 与既有历史前置配置（B3.4a）。
     *
     * - 与 `historicalApplyContext` **同一次**互斥量获取、同一套目标读取与前缀算法；
     * - `m_entry` 是从**同一个**目标 pinned 视图取得的精确 term/index/payload 副本
     *   （不重新解析、不做业务 JSON 假设）；
     * - `m_context` 与旧接口结果逐项相同（含 index-0 播种的临时口径、锚点携带、安装标记/
     *   压缩/缺口/预算的 fail-closed 语义）。
     *
     * @note 仍只是**只读本地观测**：不证明来源、不排除 ABA、不保证跨库一致，也没有生产消费者。
     */
    struct HistoricalApplyEvidence {
        LogEntry m_entry;
        HistoricalApplyContext m_context;
    };
    std::optional<HistoricalApplyEvidence> historicalApplyEvidence(
        uint64_t u64EntryIndex) const;

    // ---- 持久化元数据 ----
    uint64_t currentTerm() const { return m_u64CurrentTerm; }
    /** @brief 推进任期并落盘；每次调用一次 fsync。 */
    void setCurrentTerm(uint64_t u64Term);
    std::string votedFor() const { return m_strVotedFor; }
    /** @brief 记录本轮投票并落盘；每次调用一次 fsync。 */
    void setVotedFor(const std::string &strCandidateId);
    /**
     * @brief 一次状态迁移同时更新任期与投票。
     *
     * 单次 persistMeta（一个 WriteBatch 加 sync），把「涨任期、清或置投票」从两次 fsync 减为
     * 一次。键格式与语义不变，崩溃原子性与分别调用两个 setter 相同。
     */
    void setTermAndVote(uint64_t u64Term, const std::string &strVotedFor);

    // ---- 成员配置 ----
    /** @brief 读当前持久化配置；从未播种时 `m_bSeeded` 为 false，不伪造投票集。 */
    RaftConfState confState() const;
    /**
     * @brief 仅在键不存在时写入播种配置（voters/learners 转成 conf_index=committed_index=0）
     *        并落盘。
     *
     * - 形状与 saveConfState 完全一致（同一编码与键、同一 sync 写），不新增磁盘字段；角色
     *   只体现在既有 `voters`/`learners` 两个数组里，RaftLog 不保存任何角色标记。
     * - 校验在写前完成：voters 非空、每项非空且不重复；learners 每项非空且不重复，且与
     *   任一 voter 不相交（与 parseConfStateJson 的判据一致）。校验失败返回 false 且不写盘，
     *   也不产生内存状态；合法输入原样持久化，不做排序/去重等规范化。
     * - 已持久化的配置是唯一权威：键已存在时无论传入角色集如何都不改动并返回 true，因此
     *   重启后不被新的环境变量覆盖（播种只发生一次）。
     * @param vVoters  非空、唯一、非空 ID 的投票集。
     * @param vLearners 可缺省的 learner 集；默认空（等价于原单参数行为）。
     * @return 落盘成功返回 true；键已存在返回 true（不改动）；参数非法或落盘失败返回 false。
     */
    bool seedConfState(const std::vector<std::string> &vVoters,
                       const std::vector<std::string> &vLearners = {});
    /** @brief 写完整配置，供成员变更使用；调用方保证 conf_index 单调。 */
    bool saveConfState(const RaftConfState &state);

    /** @brief 持久化成员变更 `admin_op_id` 去重记录（有界 FIFO）。 */
    struct MembershipHandoffEntry {
        std::string m_strAdminOpId;
        std::string m_strPayloadDigest;
        uint64_t m_u64AssignedConfIndex = 0;
        uint64_t m_u64Seq = 0;
    };
    std::optional<MembershipHandoffEntry> lookupMembershipHandoff(
        const std::string &strAdminOpId) const;
    bool recordMembershipHandoff(const std::string &strAdminOpId,
                                 const std::string &strPayloadDigest,
                                 uint64_t u64AssignedConfIndex);

    // ---- 配置条目索引（降级阻断判据的诊断面）----
    // 降级判据必须回答「日志里是否还有未压缩的配置条目」。逐条扫描
    // (snapshot_index, last_index] 的成本随日志长度线性增长，因此 RaftLog 在写日志的同一
    // sync 批次里维护「仍存在的配置条目索引」（载荷含 raft_conf 的条目），诊断只比较最高
    // 索引与快照边界：blocked 等价于 maxConfEntryIndex() > snapshotIndex()。
    //
    // - 与逐条扫描语义一致：追加冲突、truncateFrom、快照压缩与快照安装丢弃后缀都会在同一
    //   批次里同步清理索引。
    // - 返回 0 表示日志中没有配置条目。
    // - 旧数据目录（没有索引键）由 open() 补齐一次；只读打开时只在内存里补齐，此后写路径
    //   持续维护，诊断不再扫描日志。
    // - 索引带「水位任期」：打开库时校验水位之前的日志前缀未被别的版本改写
    //   （verifyConfEntryTrackingLocked）。校验不过就退回全量补扫，不因信任过期索引而漏判。
    uint64_t maxConfEntryIndex() const;

    // 测试缝：日志条目读取计数（点读与索引补齐扫描各计一次），用于断言降级判据的成本不随
    // 日志长度增长。计数是进程级的，因为 inspect-state 在内部自建 RaftLog。生产不读该值。
    static void resetEntryReadCounterForTest();
    static uint64_t entryReadCounterForTest();
    /** @brief 把测试数据确定性地写入 SST，用真实 block read 字节数验证大值隔离。 */
    bool flushForTest();
    /** @brief 单次测试缝：真实同步 Write 前返回 false 或抛异常，均不得更新日志缓存。 */
    void setAppendBeforePersistForTest(std::function<bool()> fnHook);

    // ---- 日志操作 ----
    /**
     * @brief 追加条目，先截断冲突后缀，再与可选提交边界同批落盘。
     * @param u64CommitIndex 已验证的提交前缀，0 表示不推进提交边界。
     * @return 是否成功持久化。
     * @note 调用方必须先验证 PrevLogIndex/Term，并把提交边界限制在本次消息确认的前缀内。
     */
    bool append(const std::vector<LogEntry> &vEntries, uint64_t u64CommitIndex = 0);
    /**
     * @brief 取 [u64FromIndex, ...) 的条目。
     * @param nMaxCount     条数上限，与字节预算取先命中者。
     * @param u64ByteBudget 累计 payload 字节上限，用于约束单条 AppendEntries 的序列化与持久化
     *                      耗时上界，使其与 100 ms 的 Raft 截止相容。
     * @return 至少 1 条：首条即超预算也必须发，否则 nextIndex 永不前进、复制死锁；Raft 没有
     *         「拒绝过大命令」的协议语义。
     */
    std::vector<LogEntry> entriesFrom(uint64_t u64FromIndex, int nMaxCount,
                                      uint64_t u64ByteBudget = kAppendEntriesByteBudget) const;
    std::optional<LogEntry> entryAt(uint64_t u64Index) const;
    /** @brief 最后一条日志的 index；空日志返回快照边界。 */
    uint64_t lastIndex() const;
    /** @brief 最后一条日志的 term；空日志返回快照任期。 */
    uint64_t lastTerm() const;
    /** @brief 取指定 index 的 term，用于一致性检查；越界或已压缩返回 `std::nullopt`。 */
    std::optional<uint64_t> termAt(uint64_t u64Index) const;
    /** @brief 删除 index 及之后的条目，用于 Leader 冲突回退。 */
    bool truncateFrom(uint64_t u64Index);

    // ---- 快照 ----
    uint64_t snapshotIndex() const { return m_u64SnapshotIndex; }
    uint64_t snapshotTerm() const { return m_u64SnapshotTerm; }
    /**
     * @brief 已提交索引。
     *
     * 必须持久化，重启后才能重放「快照之后已提交」的日志条目；不持久化时每次重启都会把
     * 上一个快照之后的所有提交静默丢掉。
     */
    uint64_t commitIndex() const { return m_u64CommitIndex; }
    /** @brief 持久化提交索引；失败时调用方不得认为边界已推进。 */
    bool setCommitIndex(uint64_t u64CommitIndex);
    /**
     * @brief 已应用索引：状态机已吃进的最后一条日志序号，随每次 apply 持久化。
     *
     * 重启必须从它之后重放。从快照边界重放会把已应用的条目再施加一遍，覆盖更新后的状态，
     * 并让后续条目因前置条件失效被丢弃（表现为已发布版本回退成草稿）。
     */
    uint64_t lastApplied() const { return m_u64LastApplied.load(std::memory_order_acquire); }
    /** @brief 单次测试缝：在 last_applied 同步写入之前阻塞，验证复制不依赖该写入。 */
    void setLastAppliedBeforePersistForTest(std::function<void()> fnHook);
    /** @brief 持久化已应用索引；失败时状态机边界与磁盘分叉，调用方须按失败处理。 */
    bool setLastApplied(uint64_t u64LastApplied);
    bool saveSnapshot(const std::string &strSnapshotJson, uint64_t u64Index, uint64_t u64Term);
    /**
     * @brief **显式局部路径**：保存快照正文，并同批写入本机可证的历史锚点（B1.2，无运行时消费者）。
     *
     * - 与 `saveSnapshot` 写同一批键（正文 / snapshot_index / snapshot_term / 压缩 / 清
     *   `snapshot_file`），额外写入版本化本机键 `snapshot_history_anchor_v1`。
     * - 锚点由**本机日志**推导：必须是 `<= u64Index` 的最近一条已提交完整 `raft_conf`，或
     *   既有可信锚点经无缺口遍历携带而来；不采用 index-0 播种配置（可能是临时 learner 播种），
     *   也不采用旧正文里的成员信息或收到的描述符。
     * - 前置条件：库已打开、无待完成安装、`u64Index > 旧 snapshotIndex`、
     *   `u64Index <= 持久化 commitIndex` 且 `u64Index == 持久化 lastApplied`，且 `u64Index`
     *   处仍有保留条目并与其任期一致。
     * - 推导/校验不可用时**在写盘与压缩之前**返回 false，保持旧状态不变。
     * - 旧路径（`saveSnapshot` / `saveSnapshotForInstall` / `saveSnapshotFile`）成功语义不变，
     *   不做任何扫描求锚点；它们在同一批次里删除该锚点键，避免陈旧锚点被误用。
     * - 不涉及快照传输/格式/RaftNode 接线；跨版本、跨主机的可转移性仍未验证。
     */
    bool saveSnapshotWithHistoricalAnchor(const std::string &strSnapshotJson, uint64_t u64Index,
                                          uint64_t u64Term);
    /**
     * @brief P4 2B1a opt-in：保存**本地 format2 内联快照正文**并在同一 sync 批次写入激活见证。
     *
     * 调用方前置条件（本方法无法自行证明）：
     * - `strSnapshotJson` 必须是**同一 RaftLog/同一 MetaState** 在**独占且稳定**的捕获窗口内
     *   生成的精确内联 format:2 正文；不得拼接、跨库合并、复用远端字节或 format:3 描述符。
     * - 捕获点必须正好是 `u64Index`（`lastApplied`），且 `u64Term` 是该保留条目真实任期。
     * - 本方法是 opt-in 测试/离线路径；没有生产消费者，也不构成授权或跨库隔离承诺。
     *
     * 判据（全部在既有 `m_upImpl->m_mtx` 内、写盘之前完成）：
     * - 无持久化安装标记；`u64Index > 0` 且严格大于旧 snapshotIndex；
     *   `u64Index == lastApplied()` 且 `u64Index <= 持久化 commitIndex`。
     * - 正文有界且是严格 format:2，`commit_index == u64Index`、`term == u64Term`；
     *   正文内恰好含形状有效的原始 proof + 水位 13 成对字节。
     * - 证明记录自带的**激活条目索引**（`m_optRecord->m_u64EntryIndex`，可早于边界）必须为正、
     *   不晚于 `u64Index`/`lastApplied()`。
     *   - 若该索引 > 当前 snapshotIndex（仍保留）：用既有锁定历史助手对**该激活索引**取**一次**
     *     证据，并以 `lineage_activation_binding::verify` 只比较**历史前置配置**（绝不采用快照
     *     边界的 live conf）；证据不可用绝不回退。
     *   - 若该索引 <= 现有正 snapshotIndex（已被既有快照压缩）：只允许 carry-forward——用与公开
     *     校验入口同一份**锁定内核**（调用方已持锁、不嵌套取锁）校验既有见证/正文/边界/摘要/
     *     标记与描述符缺失，并与**从新快照镜像抽出的精确原始成对字节**逐字节比对；伪造 pair、
     *     缺失/脏见证、零/缺口/更新收据一律拒绝。
     * - 快照边界 N 的真实保留条目必须独立点读成功，其任期必须等于 `u64Term`；激活索引==N 时
     *   直接复用该目标条目任期。
     * - 见证记录 `snapshot_activation_witness_v1` 为封闭规范字节（version=1、边界索引/任期、
     *   正文/proof/水位三个 SHA-256），与正文/边界/压缩同一 sync WriteBatch 落盘。
     * - 该路径不写历史锚点（同批删除，避免陈旧锚点）；普通/旧路径、format:3 与安装路径同批删除见证。
     * @return 校验、推导或落盘任一失败均返回 false，且不写任何键。
     */
    bool saveSnapshotWithActivationWitness(const std::string &strSnapshotJson, uint64_t u64Index,
                                           uint64_t u64Term);
    std::optional<std::string> loadSnapshot() const;

    // ---- format:3 文件式快照描述符 ----
    // Raft 库保存的不再是整份正文，而是文件描述符（路径、长度、total_sha256）加边界。
    // 与旧正文路径共存：安装与加载优先用文件描述符，没有才回退 loadSnapshot 读旧正文。
    // 安装标记仍与快照边界、冲突日志截断在同一 sync WriteBatch 里写。
    struct SnapshotFileRecord {
        SnapshotFileDescriptor m_desc;  // 含 m_u64CommitIndex（头部记录的提交边界）
    };
    /**
     * @brief 保存文件描述符；安装时与边界、冲突后缀处理、安装标记同一 sync 批次。
     * @param bMarkInstall 为 true 时若描述符未携带 commit_index（0），先读文件头部回填。
     */
    bool saveSnapshotFile(SnapshotFileDescriptor desc, bool bMarkInstall);
    /**
     * @brief P4 2B1c opt-in：校验本地不可变 format:3 文件并同批发布文件激活见证。
     *
     * 调用方前置条件（本方法无法自行证明）：
     * - `desc.m_strPath` 指向调用方**独占持有**的本地不可变文件（staging lease 必须覆盖本调用
     *   的扫描与发布全程）；不声称能排除对抗性文件系统或其他外部写者。
     * - 文件/描述符来自本地可信导出；本方法不证明 provenance、授权或跨库隔离。
     * - 调用方必须显式提供 `commit_index`（非零且等于边界）；本路径**不**回退读文件头。
     * - 无生产调用者，也不接入启动、自动快照或格式转换。
     *
     * 判据（无文件 IO 在 `m_upImpl->m_mtx` 内）：
     * - 先在锁外扫描新文件，必须得到形状有效的原始 proof + 水位 13 成对字节；描述符必须通过
     *   有界严格解析（path/size/sha256/coords/可选 conf）。
     * - 锁内：无安装标记；边界 `N` 正、严格前进、`N == lastApplied() <= commitIndex`；用既有
     *   保留条目助手核对 `N` 的真实任期；证明记录条目索引为正且 `<= N`。
     * - 激活条目仍在保留日志中（索引 > 旧 snapshotIndex）时，必须走严格历史证据 + 前置配置
     *   `verify`，不可用绝不回退。
     * - 激活条目已 <= 旧正 snapshotIndex 时，只允许用旧**文件**见证完整 carry-forward：捕获前
     *   与旧文件扫描后都要求无 inline body/安装标记（与公开文件校验同口径）；锁内捕获旧原始
     *   描述符/见证/边界，锁外扫描旧文件并校验与新 pair 完全一致，再在最终同一把锁内复核原始
     *   字节与 Raft 状态后才发布；绝不跨格式回退到 inline 见证。
     * - 新见证键 `snapshot_activation_file_witness_v1` 为封闭规范字节（文件专用 version=1、
     *   边界、显式 total-file digest domain、descriptor/proof/watermark 摘要），与描述符/边界/
     *   压缩同批落盘；同批删除 inline body、历史锚点与 inline 见证。
     * @return 任一校验/扫描/落盘失败均返回 false，且不写任何键。
     */
    bool saveSnapshotFileWithActivationWitness(SnapshotFileDescriptor desc);
    /** @brief 读取当前持久化的快照文件描述符；没有则返回 `std::nullopt`。 */
    std::optional<SnapshotFileRecord> loadSnapshotFile() const;
    /**
     * @brief P4 2B1c opt-in：按传入精确原始成对字节校验本机**文件**激活见证（只读）。
     *
     * 只做本地字节/文件一致性判定，**不**证明 provenance、不重建授权/资格、不代表跨库隔离。
     * - 锁内只做 RocksDB 读取并捕获有界原始描述符/见证与持久化边界；**不做文件 IO**。
     * - 锁外严格解析描述符/见证并 `inspectFilePair` 全量扫描：见证边界/任期、显式 total-file
     *   digest domain、`descriptor_sha256` 对精确原始描述符字节、`file_sha256` 对描述符 total
     *   sha、proof/watermark 摘要与传入字节，以及文件抽出的成对字节都必须一致。
     * - 要求无 inline body、无安装标记；描述符/见证缺失、畸形、超限或任何摘要不符均 false。
     * - 扫描后回到锁内复核原始描述符/见证字节与边界/commit/applied 未变；变化即拒绝。
     * - 仅 opt-in 测试路径，无生产消费者；不声称排除对抗性文件系统或其他外部写者。
     */
    bool verifyLocalActivationSnapshotFileWitness(std::string_view vProof,
                                                  std::string_view vWatermark) const;
    /**
     * @brief P4 2B1a opt-in：按传入的**精确原始成对字节**校验本机内联激活见证（只读）。
     *
     * 只做本地字节一致性判定，**不**证明 provenance、不重建授权/当前资格、不代表跨库隔离：
     * - 见证键必须存在、有界、规范且字段封闭（version=1、边界索引/任期、正文/proof/水位摘要）；
     * - 实际持久化边界必须 >0 且与见证一致；安装标记与 format:3 描述符必须**实际不存在**；
     * - 持久化 commitIndex/lastApplied 必须覆盖边界；
     * - 内联正文字节 SHA-256 必须与见证一致，正文必须通过有界 format:2 提取，抽出的一对原始
     *   字节与传入 `vProof`/`vWatermark` **逐字节相同**，且两枚摘要与见证一致；证明记录的
     *   激活条目索引必须为正且既不晚于快照边界、也不晚于已应用检查点。
     *
     * 见证缺失、损坏、读取失败或任何不一致一律 false，不猜测、不回退。仅供 opt-in 测试路径。
     * 本入口只获取一次 `m_upImpl->m_mtx` 并调用锁定内核；写入方的 carry 分支复用同一内核，
     * 绝不嵌套取锁。
     */
    bool verifyLocalActivationSnapshotWitness(std::string_view vProof,
                                              std::string_view vWatermark) const;
    /**
     * @brief P4 阶段 2A：保留证明重启的**原始存在性**否定检查（只读，无解析/复制/写盘）。
     *
     * 判据全部在既有 `m_upImpl->m_mtx` 内完成：
     * - 持久化快照边界必须为 0（`snapshot_index == snapshot_term == 0`）；非零即存在快照。
     * - `snapshot`（内联正文）、`snapshot_file`（描述符）与 `snapshot_install_marker`
     *   三个键都必须 `IsNotFound`。每个键单独一次四参 `Get` 到 `PinnableSlice`，只判状态，
     *   不解析、不复制正文。
     * - 库未打开、任一键非 `IsNotFound`（含 IO/损坏）或读取抛异常一律返回 false（失败关闭）。
     *
     * 不改变任何格式/标记/旧正文语义，也不产生磁盘写入。
     * @note 仅用于保留证明启动的前置/启动后核对；不是通用快照健康检查。
     */
    bool hasNoSnapshotEvidenceForRetainedStartup() const;

    // ---- 引导命令队列（管理命令队列的最小骨架） ----
    // 队列项与 Raft 日志同库（raft/）、独立键空间，不参与日志复制与压缩，也不进快照导出与
    // 恢复：本节点的快照恢复（restore 整体替换 MetaState）与日志压缩都不会碰它，这是「引导
    // 命令经队列落盘、启动后提交」成立的前提。本类只提供键读写 API。
    static std::string adminQueueKey(uint64_t u64Seq);
    /**
     * @brief 写入一条队列项。
     * @param u64Seq 序号由调用方生成，须唯一。
     * @return 是否 sync 落盘成功；报告成功后该管理操作不得因崩溃丢失，与 Raft 日志同一
     *         持久化承诺。
     */
    bool putAdminQueueEntry(uint64_t u64Seq, const std::string &strPayload);
    /** @brief 按序号升序列出队列项（前缀扫描，最多 nMaxCount 条）。 */
    std::vector<std::pair<uint64_t, std::string>> listAdminQueueEntries(int nMaxCount) const;
    /**
     * @brief 读单条队列项，供离线处置入口按 seq 精确定位；不存在返回 `std::nullopt`。
     * @param pbReadError [out] 区分「键不存在」（false）与「读失败」（true）。
     * @note 不能把读失败当不存在：离线处置会把读不到的内容当成早已 ACK 并报告成功。
     */
    std::optional<std::string> getAdminQueueEntry(uint64_t u64Seq,
                                                  bool *pbReadError = nullptr) const;
    /** @brief 下一个可用队列序号，即现有最大序号加 1（空队列为 1）；引导入队前调用。 */
    uint64_t nextAdminQueueSeq() const;
    /** @brief 删除已提交的队列项；不存在视为成功，重复删除幂等。 */
    bool removeAdminQueueEntry(uint64_t u64Seq);

    // ---- 队列诊断与失败归档（§10.1/§10.2）----
    // 键布局，供离线处置入口 inspect-admin-queue / ack-admin-queue-failure 直接读取：
    //   admin_queue_status/<大端 seq>  = 诊断 JSON：{"format":1,"seq":N,"admin_op_id",
    //       "action","target"(脱敏白名单派生),"state":"blocked|anomaly","code","message",
    //       "response"(白名单键),"attempts","first_seen_ms","updated_at_ms","node_id"}
    //   admin_queue_archive/<大端 seq> = 失败归档 JSON（处置入口写入，同样不复制凭据）。
    // 两者都只存在于本节点 Raft 库：不写 MetaState、不复制、不随业务快照迁移。
    static std::string adminQueueStatusKey(uint64_t u64Seq);
    static std::string adminQueueArchiveKey(uint64_t u64Seq);
    /**
     * @brief 写入诊断（sync）。
     * @return false 时调用方必须保留原队列项并保持未就绪：诊断只是「本节点已判定该条失败」
     *         的持久化证据，失败不得反向解锁消费。
     */
    bool putAdminQueueStatus(uint64_t u64Seq, const std::string &strPayload);
    /** @brief 读诊断；`pbReadError` 语义同 getAdminQueueEntry。 */
    std::optional<std::string> getAdminQueueStatus(uint64_t u64Seq,
                                                   bool *pbReadError = nullptr) const;
    std::vector<std::pair<uint64_t, std::string>> listAdminQueueStatuses(int nMaxCount) const;
    /** @brief 写失败归档（离线处置入口调用，sync）；与队列同库，不进快照。 */
    bool putAdminQueueArchive(uint64_t u64Seq, const std::string &strPayload);
    /** @brief 读失败归档；`pbReadError` 语义同 getAdminQueueEntry。 */
    std::optional<std::string> getAdminQueueArchive(uint64_t u64Seq,
                                                    bool *pbReadError = nullptr) const;
    std::vector<std::pair<uint64_t, std::string>> listAdminQueueArchives(int nMaxCount) const;
    /**
     * @brief 成功消费后的原子清理（§10.1）：同一 sync WriteBatch 内删除队列项与诊断键。
     *
     * 分两次写会留下「条目已删、诊断还在」的中间态：序号会复用（nextAdminQueueSeq 取现存
     * 最大加 1），陈旧诊断会让新条目被误判为 blocked。
     */
    bool removeAdminQueueEntryAndStatus(uint64_t u64Seq);
    /**
     * @brief 确认一次失败处置（§10.2）：归档结果、移除原条目、移除诊断在同一 sync
     *        WriteBatch 内完成。
     *
     * 三者在崩溃或写失败时要么全部生效、要么全部不变，不会出现「归档了但条目还堵着」或
     * 「条目删了但归档没写」。返回 false 时三个键都没有改动，调用方不得报告已确认。
     */
    bool ackAdminQueueFailure(uint64_t u64Seq, const std::string &strArchivePayload);
    /** @brief 测试缝：令下一次失败确认处置整批落盘失败一次。生产不调用。 */
    static void failNextAdminQueueAckForTest();

    /** @brief 测试缝：令下一次诊断落盘失败一次。生产不调用。 */
    void failNextAdminQueueStatusPutForTest();
    /** @brief 测试缝：令下一次队列删除失败一次。生产不调用。 */
    void failNextAdminQueueRemoveForTest();

    // ---- 快照安装协议：持久化安装标记 + 可重入恢复 ----
    // 安装标记记录「一次快照安装已持久化正文与边界，但状态机尚未确认完成」。索引与任期用于
    // 重建内存边界，sha256 用于在启动恢复前校验快照正文未被损坏。
    // format:3 时 m_desc 非空，标记引用的是已校验的不可变文件，校验走 total_sha256 而不是
    // 整份正文的 sha256；m_strSha256 保留给旧 v2 正文路径。
    struct SnapshotInstallMarker {
        uint64_t m_u64Index = 0;
        uint64_t m_u64Term = 0;
        std::string m_strSha256;
        SnapshotFileDescriptor m_desc;  // 空 path = 旧正文安装
        bool isFile() const { return !m_desc.m_strPath.empty(); }
    };
    /**
     * @brief 持久化安装第一步：快照正文、snapshot_index/term、冲突后缀处理与安装标记写进
     *        同一 sync 批次。
     *
     * 返回后无论是否崩溃，Raft 库里都有一份自洽的可恢复依据。与 saveSnapshot 的区别是额外
     * 写标记，因此调用方必须随后完成 completeSnapshotInstall，或由启动路径重入恢复。
     */
    bool saveSnapshotForInstall(const std::string &strSnapshotJson, uint64_t u64Index,
                                uint64_t u64Term);
    /** @brief 读取未完成的安装标记；没有则返回 `std::nullopt`。 */
    std::optional<SnapshotInstallMarker> pendingSnapshotInstall() const;
    /** @brief 校验当前持久化的快照正文与标记内的 sha256 一致，用于启动恢复前置检查。 */
    bool snapshotMatchesMarker(const SnapshotInstallMarker &marker) const;
    /**
     * @brief 安装收尾：commit_index 与 last_applied 推进到安装索引、清除安装标记，同一
     *        sync 批次。
     *
     * 成功返回后该次安装才算完成。
     */
    bool completeSnapshotInstall(uint64_t u64Index);

private:
    /**
     * @brief P4 2C2a 私有 prepare token（完整定义在头文件，仅供友元/未来 RaftNode 使用）。
     *
     * - 绑定 `RaftLog` 实例与 prepare 时的 Impl/DB 指针，finalize 要求同一稳定打开生命周期。
     * - 只由 `prepareActivationFileSnapshotPublication` 构造；无公开字段 setter、无成功标志
     *   可由调用方伪造。
     * - 保存成功 prepare 后的一切字节/坐标，finalize 只做锁内复核与既有同步批次发布。
     */
    struct PreparedActivationFileSnapshot {
        RaftLog *m_pOwner = nullptr;
        void *m_pImpl = nullptr;
        void *m_pDb = nullptr;
        SnapshotFileDescriptor m_desc;
        std::string m_strDescriptorJson;
        std::string m_strWitness;
        std::string m_strProof;
        std::string m_strWatermark;
        uint64_t m_u64ActivationIndex = 0;
        uint64_t m_u64PreparedSnapshotIndex = 0;
        uint64_t m_u64PreparedSnapshotTerm = 0;
        bool m_bCarry = false;
        std::string m_strOldDescriptorRaw;
        std::string m_strOldWitnessRaw;
        uint64_t m_u64OldBoundaryIndex = 0;
        uint64_t m_u64OldBoundaryTerm = 0;
        PreparedActivationFileSnapshot() = default;
        PreparedActivationFileSnapshot(const PreparedActivationFileSnapshot &) = delete;
        PreparedActivationFileSnapshot &operator=(const PreparedActivationFileSnapshot &) = delete;
        PreparedActivationFileSnapshot(PreparedActivationFileSnapshot &&) = default;
        PreparedActivationFileSnapshot &operator=(PreparedActivationFileSnapshot &&) = default;
    };
    /**
     * @brief 私有 prepare：验证新文件/成对字节、构建描述符/见证并捕获锁内状态；**从不写键**。
     * @param optRequiredCarryPath 显式 carry 路径选项（仅 carry 分支生效）：
     *        - `nullopt`：既有 owned-file 模式；
     *        - engaged 空串：拒绝任何 carry；
     *        - engaged 非空：解析旧描述符后、**打开旧文件之前**要求路径精确匹配。
     * @return move-only token；任何不支持/不一致/扫描失败返回 nullptr。
     * @note 不声称排除外部写者/文件系统对抗或 ABA；调用方必须在 scan→finalize 期间保持
     *       文件字节不可变，并持有本地独占租约。
     */
    std::unique_ptr<PreparedActivationFileSnapshot> prepareActivationFileSnapshotPublication(
        SnapshotFileDescriptor desc,
        std::optional<std::string_view> optRequiredCarryPath = std::nullopt);
    /**
     * @brief 私有 finalize：消费 prepare token；锁内复核 owner/稳定打开生命周期/无 marker/
     *        精确 checkpoint/term/边界/两代快照坐标/retained 或 carry 原始字节后，调用既有
     *        同步批次发布。**零文件扫描/读取、零外部回调**；过期 latched 状态在写前失败。
     */
    bool publishPreparedActivationFileSnapshot(
        std::unique_ptr<PreparedActivationFileSnapshot> upPrepared);
    friend class lineage_evidence_fixture::PreparedActivationFileSnapshotHarness;
    friend class RaftNode;

    /** @brief 从已打开的 RocksDB 载入任期、投票与各边界（只读 Get），不要求持锁。 */
    void loadPersistedMeta();
    void persistMeta();
    // 以下内部辅助均要求调用方已持有 m_mtx。
    bool saveConfStateLocked(const RaftConfState &state);
    bool setCommitIndexLocked(uint64_t u64CommitIndex);
    // 写快照正文、边界与冲突后缀处理，可选写入安装标记。
    bool writeSnapshotLocked(const std::string &strSnapshotJson, uint64_t u64Index,
                             uint64_t u64Term, bool bMarkInstall);
    // 同上，但把调用方给定的历史锚点记录（可为空：删除锚点键）写进同一 sync 批次。
    bool writeSnapshotLocked(const std::string &strSnapshotJson, uint64_t u64Index,
                             uint64_t u64Term, bool bMarkInstall,
                             const std::optional<std::string> &optAnchorJson);
    /**
     * @brief 主写路径：额外把 opt-in 激活见证写进同一 sync 批次（为空则**删除**见证键）。
     *
     * 所有普通/旧路径、安装路径与 format:3 路径都必须经过“删除见证”的分支，避免陈旧见证
     * 被后续读取误用。见证写入仅由 `saveSnapshotWithActivationWitness` 提供。
     */
    bool writeSnapshotLocked(const std::string &strSnapshotJson, uint64_t u64Index,
                             uint64_t u64Term, bool bMarkInstall,
                             const std::optional<std::string> &optAnchorJson,
                             const std::optional<std::string> &optActivationWitness);
    /**
     * @brief `verifyLocalActivationSnapshotWitness` 的锁定内核：**调用方须已持 `m_upImpl->m_mtx`**。
     *
     * 不在内部取锁（避免嵌套），不写盘、不改内存；公开入口只负责一次加锁后调用它。
     */
    bool verifyLocalActivationSnapshotWitnessLocked(std::string_view vProof,
                                                    std::string_view vWatermark) const;
    /**
     * @brief 既有的 format:3 发布内核：**须持 `m_upImpl->m_mtx`**。
     *
     * 描述符字符串可由调用方预先生成（`optDescriptorJson`）以复用于见证摘要；为空时在锁内
     * 用同一序列化函数生成。见证为空会**删除**文件见证键（普通/安装路径语义）。
     */
    bool publishSnapshotFileLocked(SnapshotFileDescriptor desc, bool bMarkInstall,
                                   const std::optional<std::string> &optActivationFileWitness,
                                   const std::optional<std::string> &optDescriptorJson);
    /** @brief 生成持久化描述符的确定性 JSON；conf 非法/序列化失败返回 `std::nullopt`。 */
    std::optional<std::string> buildSnapshotFileDescriptorJson(
        const SnapshotFileDescriptor &desc) const;
    /** @brief **须持 `m_mtx`**：读取一个键的有界原始字节；缺失/错误/超限都返回 false。 */
    bool readBoundedSnapshotKeyLocked(const char *szKey, std::size_t nMaxBytes,
                                      std::string *pOut) const;
    /** @brief **须持 `m_mtx`**：键必须 `IsNotFound`（任何读取错误都返回 false）。 */
    bool snapshotKeyAbsentLocked(const char *szKey) const;
    /** @brief **须持 `m_mtx`**：inline body 与安装标记都必须不存在（文件见证核对用）。 */
    bool snapshotInlineBodyAndInstallMarkerAbsentLocked() const;
    /**
     * @brief 从本机证据推导 `u64Boundary` 处的历史锚点记录（不含正文 SHA，由调用方补）。
     *
     * 要求已持 `m_mtx`；只读，不写盘、不改内存状态。返回 `std::nullopt` 表示不可证。
     */
    std::optional<RaftConfState> deriveHistoricalAnchorLocked(uint64_t u64Boundary) const;
    /**
     * @brief 读取并校验既有的可信本机锚点（须与持久化边界、内联正文一致）。
     *
     * 要求已持 `m_mtx`；`u64ExpectedBoundary` 必须等于当前持久化的 `snapshotIndex`，
     * 锚点的索引/任期/SHA256/已提交配置都要与磁盘一致，否则返回 false。
     */
    bool readVerifiedHistoricalAnchorLocked(uint64_t u64ExpectedBoundary,
                                            RaftConfState *pConf) const;
    /**
     * @brief **须持 `m_mtx`**：历史施加上下文的核心算法（目标读取 + 前缀走查）。
     *
     * @param pEntry 非空时，在**同一次**目标 pinned 读取上复制一份精确 LogEntry；
     *               为空时（旧的只取上下文路径）目标载荷**不复制**且立即释放。
     * @note 只在需要证据时复制目标载荷，且复制发生在既有大小上限判定之后、
     *       目标 slice 仍有效期间；不第二次 `Get` 目标键。
     */
    std::optional<HistoricalApplyContext> historicalApplyContextLocked(uint64_t u64EntryIndex,
                                                                     LogEntry *pEntry) const;
    std::optional<LogEntry> entryAtLocked(uint64_t u64Index) const;
    // lastIndex() 的无锁版本；已持 m_mtx 的路径不得重入 lastIndex。
    uint64_t lastIndexLocked() const;
    // 把「仍存在的配置条目索引」补齐到日志末尾：已建立索引时只扫覆盖水位之后的尾部（正常
    // 运行时零条），旧数据目录首次补齐全量。只读打开不改动磁盘，仅在内存里生效。
    void ensureConfEntryTrackingLocked() const;
    // 打开库时校验索引与水位任期仍对应日志前缀；不一致（别的版本在关闭期间改写或截断过
    // 日志）就作废索引，交给 ensure 全量补扫。
    void verifyConfEntryTrackingLocked() const;
    // 日志索引处的任期；水位恰为快照边界时取快照任期。
    uint64_t confCoveredTermLocked(uint64_t u64Index) const;
    /**
     * @brief 同步落盘写选项（sync=true）。
     *
     * 任期、投票、日志与快照都是已承诺状态，掉电不得丢失，磁盘失败必须向上传播。
     */
    rocksdb::WriteOptions syncOptions() const;
    bool putSync(const std::string &strKey, const std::string &strValue);

    struct Impl;
    std::unique_ptr<Impl> m_upImpl;
    Config m_config;
    std::string m_strNodeId;
    uint64_t m_u64CurrentTerm = 0;
    std::string m_strVotedFor;
    RaftConfState m_confState;
    uint64_t m_u64SnapshotIndex = 0;
    uint64_t m_u64SnapshotTerm = 0;
    uint64_t m_u64CommitIndex = 0;
    std::atomic<uint64_t> m_u64LastApplied{0};
};

}  // namespace engine
}  // namespace sp
