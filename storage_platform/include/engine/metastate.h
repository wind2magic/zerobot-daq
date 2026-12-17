#pragma once

/**
 * @file metastate.h
 * @brief Raft 日志驱动的 RocksDB 状态机。
 *
 * Column Family：meta、placement、chunks、tasks、idempotency、chunkrefs。只有本状态机可以
 * 推进对象可见性、副本列表与删除墓碑（`docs/store-design.md` §3）；ChunkStore 的本地文件
 * 状态不能单独使对象变为 committed。
 *
 * 约束：
 *   - 写操作一律经 apply() 施加 Raft 日志条目；读操作直接读 RocksDB，不经过 Raft。
 *   - apply 必须确定性：给定相同日志序列，所有节点状态一致；apply 内不读时钟与配置。
 *   - 值编码用 JSON（复用 `common/jsonutil`），键布局见 `engine/keycodec.h`。
 *   - 关键写入失败表示所声明的状态未持久化，调用方不得据此认为已提交。
 */

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/config.h"
#include "common/jsonutil.h"
#include "engine/chunkgctask.h"
#include "engine/raftlog.h"
#include "engine/snapshotfile.h"
#include "engine/types.h"

namespace rocksdb {
class ColumnFamilyHandle;
class WriteBatch;
}  // namespace rocksdb

namespace sp {
namespace engine {

// 前向声明：P4 2C2b 的**测试专用**快照导出夹具（定义在测试 TU）。仅授予调用私有
// `finishUniqueActivationSnapshotExportForTest` 的权限；不新增任何公开访问器或运行期接线。
namespace lineage_evidence_fixture {
class AutomaticActivationSnapshotHarness;
}  // namespace lineage_evidence_fixture

struct ReadSnapshotState;

/**
 * @brief 单次请求内跨多个 meta 键族的只读一致视图。
 *
 * 捕获同一个 RocksDB Snapshot 与 DB 的 shared ownership；在请求期间逐键/逐前缀读取，
 * 不持全局 `m_mtx`，也不阻塞通用写入。句柄生命周期受 MetaState close 的读门控保护：
 * close 会等所有快照读结束后才删除 CF 句柄。不可复制，可移动。
 *
 * **生命周期要求**：调用方必须在 `MetaState::close()` 之前销毁、重置或移出本句柄。
 * 在同一个线程上持句柄调用 close 会等待自己而死锁；跨线程 close 也会阻塞到句柄销毁。
 *
 * 分页不承诺跨 HTTP 请求的同一快照：每页各自捕获新快照，游标只绑定项目/计划/版本/
 * 摘要与上一页最后扫描键。
 */
class MetaStateReadSnapshot {
public:
    enum class LookupStatus { kAbsent, kOk, kError };
    struct Entry {
        std::string m_strKey;
        std::string m_strValue;
    };
    struct Page {
        bool m_bOk = false;
        bool m_bTruncated = false;
        std::vector<Entry> m_vEntries;
    };

    MetaStateReadSnapshot() = default;
    ~MetaStateReadSnapshot();
    MetaStateReadSnapshot(const MetaStateReadSnapshot &) = delete;
    MetaStateReadSnapshot &operator=(const MetaStateReadSnapshot &) = delete;
    MetaStateReadSnapshot(MetaStateReadSnapshot &&) noexcept;
    MetaStateReadSnapshot &operator=(MetaStateReadSnapshot &&) noexcept;

    bool valid() const;
    /** @brief 捕获快照时的本地恢复代次；用于检测请求期间发生的整体恢复。 */
    uint64_t restoreEpoch() const;
    uint64_t commitIndex() const;
    uint64_t term() const;
    /** @brief 单键点读；区分不存在、成功与读取错误。 */
    LookupStatus get(const std::string &strCf, const std::string &strKey,
                     std::string &strValue) const;
    /** @brief 有界前缀扫描；`m_bTruncated` 表示还有下一条未读。 */
    Page scan(const std::string &strCf, const std::string &strPrefix,
              const std::string &strAfterKey, std::size_t nMaxEntries) const;

private:
    friend class MetaState;
    explicit MetaStateReadSnapshot(std::shared_ptr<ReadSnapshotState> upState);
    std::shared_ptr<ReadSnapshotState> m_upState;
};

/** @brief 元数据状态机：对象、块、节点、任务、幂等与索引记录的唯一写入方。 */
class MetaState {
public:
    MetaState(Config pConfig, const std::string &strNodeId);
    ~MetaState();
    MetaState(const MetaState &) = delete;
    MetaState &operator=(const MetaState &) = delete;

    /** @brief 打开或创建数据库与全部列族，并载入内存镜像。 */
    void open();
    /**
     * @brief 只读打开。
     *
     * 数据库或目录不存在、CF 缺失、数据库损坏一律抛出。不创建目录与 CF、不写任何键、
     * 不做迁移：检测工具必须在只读现场工作，失败要显式报「检测未完成」，而不是静默建库后
     * 返回全零健康报告。
     */
    void openReadOnly();
    void close();
    bool opened() const;

    /**
     * @brief 捕获本请求的只读一致视图：同一个 RocksDB Snapshot + DB 共享所有权。
     *
     * 调用方可在返回句柄上跨键族点读/有界扫描，期间不持全局锁、不阻塞写入。
     * 捕获时持 `m_mtx` 一次，保证 CF 句柄与 DB 同生命周期；close 会等待快照读结束
     * 后再删除 CF 句柄。**调用方必须在 close 前销毁/重置句柄**；同线程持句柄调用
     * close 会等待自己而死锁。库未打开或正在关闭时返回无效句柄。
     */
    MetaStateReadSnapshot beginReadSnapshot();

    // ---- 读取（不经过 Raft） ----

    std::optional<NodeRecord> getNode(const std::string &strNodeId);
    std::vector<NodeRecord> listNodes();

    std::optional<ObjectRecord> getObject(const std::string &strObjectId);
    /** @brief 全部对象记录，键前缀 `object/`，供修复巡检使用。 */
    std::vector<ObjectRecord> listObjects();
    // 独立的块引用记录（文档键布局 object/<id>/chunk/<index>，§2 与对象记录并存）。
    // 返回 ChunkRef JSON 值列表；当前写入路径把块列表内嵌在对象记录里，但键布局允许两者
    // 并存，GC 的引用判定必须覆盖它们，否则这类数据会被当成孤儿回收。
    std::vector<std::string> listObjectChunkRefs();
    std::optional<ChunkRecord> getChunk(const std::string &strChunkId);
    std::optional<TaskRecord> getTask(const std::string &strTaskId);
    std::vector<TaskRecord> listTasks(TaskState eState, int nLimit);

    /** @brief 幂等结果，由（租户, 幂等键）唯一决定；返回 (status, response)。 */
    std::optional<std::pair<int, std::string>> getIdempotency(const std::string &strTenant,
                                                             const std::string &strKey);
    /**
     * @brief 幂等记录整体，含 fingerprint 与 created_at_ms。
     *
     * 回放前比对请求指纹需要这两个字段，而 getIdempotency 只回 status 与 response
     * （`lerobot-annotation-design` §3.1 已知差异 1）。
     */
    std::optional<Json> getIdempotencyRecord(const std::string &strTenant,
                                             const std::string &strKey);

    // 数据包元数据与版本（JSON 文本，与既有 HTTP 契约字段一致）。
    std::optional<std::string> getPackageMeta(const std::string &strPackageId);
    // 只返回「包元数据」记录（键以 "/meta" 结尾）。版本键形如
    // package/<seg>/version/<be64>，不含 "/meta" 后缀，因此不会被误命中——这正是修复
    // §5.2 的外层 O(V²)（旧 listPackageMeta 把版本记录也当包返回）的关键。
    std::vector<std::string> listPackageMetaOnly();
    // 带错误信号的同一枚举（键过滤与 listPackageMetaOnly 完全一致）：只读检测必须能区分
    // 「没有包」与「读不到」——把读失败当成「没有包」会输出全零健康报告。失败时清空 vOut
    // 并返回 false，不返回部分结果：调用方不得把残缺集合当成完整盘点。
    bool listPackageMetaOnlyChecked(std::vector<std::string> &vOut);
    void putPackageMeta(const std::string &strPackageId, const std::string &strJson);
    std::optional<std::string> getPackageVersion(const std::string &strPackageId,
                                                 uint64_t u64Version);
    std::vector<std::string> listPackageVersions(const std::string &strPackageId);
    /** @brief 带错误信号的版本枚举；失败时清空输出，调用方不得把残缺版本集当成完整集合。 */
    bool listPackageVersionsChecked(const std::string &strPackageId,
                                    std::vector<std::string> &vOut);

    // ---- 项目记录（与 package/ 键空间分离） ----
    // 键 project/<len:project_id>，值 JSON 与原 package/<id>/meta 中的项目记录一致
    // （{"project_id":…,"project_name":…}）。运行时没有任何路径写项目记录，只有离线引导
    // （bootstrapCreateProject）与启动迁移会写。
    std::optional<std::string> getProject(const std::string &strProjectId);
    std::vector<std::string> listProjects();
    bool putProject(const std::string &strProjectId, const std::string &strJson);
    /**
     * @brief 带回退的项目记录读取。
     *
     * 过渡期用：运行中安装旧快照可能把旧键带回来，而迁移不重跑。新键优先；仅当新键缺失时
     * 才回退旧键 `package/<id>/meta`，且旧键值必须通过 isProjectRecordJson 判定（含
     * project_name 且无 package_id）；否则该键已是数据包记录，不能当项目记录返回。过渡期
     * 结束后可移除旧键分支。
     */
    std::optional<std::string> getProjectRecord(const std::string &strProjectId);
    // 判定某 JSON 值是否为项目记录：含 project_name 且无 package_id。迁移的幂等性完全建立在
    // 这个判据上（包记录含 package_id，绝不会被误搬）。
    static bool isProjectRecordJson(const std::string &strJson);

    /**
     * @brief 升级迁移的结果。
     *
     * `m_bOk` 为 false 表示扫描或落盘失败，且未做任何更改。
     */
    struct ProjectMigrationResult {
        bool m_bOk = false;                      // 扫描/落盘成功；false 表示未做任何更改
        std::vector<std::string> m_vProjectIds;  // 判定为项目记录的 project_id（字典序）
        uint64_t m_u64Migrated = 0;              // 实际搬迁条数（dry-run 恒为 0）
    };
    /**
     * @brief 升级迁移：扫 meta CF 的 `package/` 前缀，逐值判定，把项目记录搬到
     *        `project/<id>` 并删旧键。
     * @param bDryRun 为 true 时只列出将迁移的记录，不写。
     * @return 迁移结果；全部写入放进同一个 WriteBatch（applyBatch），要么全搬完、要么一条
     *         不动。
     * @note 幂等：再跑一遍时旧键已不存在，扫描为空、零写入。不经 Raft：未知 op 会被旧二进制
     *       静默吞掉，造成确定性分叉。
     */
    ProjectMigrationResult migrateProjectKeys(bool bDryRun = false);

    std::optional<std::string> getToken(const std::string &strDigest);
    /** @brief 全部令牌记录，供引导工具列示；记录含 project_id 与 can_write。 */
    std::vector<std::string> listTokens();

    // 上传会话（含分片元数据）：整体以 JSON 存于一个键，分片内容本身在 ChunkStore。
    bool putUploadSession(const std::string &strProjectId, const std::string &strUploadId,
                          const std::string &strJson);
    std::optional<std::string> getUploadSession(const std::string &strProjectId,
                                                const std::string &strUploadId);
    std::vector<std::string> listUploadSessions(const std::string &strProjectId);
    /** @brief 全部项目的上传会话，供维护循环扫描过期会话。 */
    std::vector<std::string> listAllUploadSessions();

    // 转换任务：完整 JSON（含 project_id、进度与结果）存于 meta CF 的 task/<id>。任务与区块
    // 修复共用 task/ 前缀，但载荷形态不同：修复任务走 TaskRecord，转换任务走本 JSON。
    // claim 经 Raft 提交，保证只有一个 Worker 领取。
    std::vector<std::string> listConversions();
    /** @brief 转换任务键前缀，供 scan 使用；单键拼装用 keycodec.h 的 keyConversion。 */
    static std::string conversionPrefix();
    void putConversion(const std::string &strTaskId, const std::string &strJson);
    std::optional<std::string> getConversion(const std::string &strTaskId);

    // ---- 二级索引 ----
    // 键 pkgidx/<seg(project)>/<seg(package)> 与 convidx/<seg(project)>/<seg(task)>，值恒为空
    // 串。纯附加、可降级：旧二进制不读不写；写路径与主记录同一 WriteBatch（applyBatch），
    // 崩溃或重放不会让主记录与索引分叉。
    //
    // 不变量：
    //   - 包记录的 project_id 不可变（没有迁移项目的命令），索引键里的 project 段一旦写入
    //     即终生有效，无需在版本写入路径上重复写。
    //   - 转换任务的 project_id 由创建命令带入且此后不变。
    //
    // 设计约定：未来任何删除 package/<seg>/meta 或 task/conv/<seg> 的命令必须在同一批
    // rawDelete 对应索引键；当前没有这类删除路径。
    //
    // 分页入口按项目枚举包 ID，键序即包 ID 升序。strAfterId 是排他下界（空表示从头）；
    // 实现返回 limit+1 条以判定 hasMore，命中即截断到 limit。
    struct IdPage {
        std::vector<std::string> m_vIds;
        bool m_bHasMore = false;
        // 索引扫描读取失败：m_vIds 只是某个前缀的一段，不构成「没有更多」。消费者必须整体
        // 失败，绝不能把不完整的列表当成功结果返回给客户端。
        bool m_bError = false;
    };
    IdPage listPackageIdsByProject(const std::string &strProjectId, const std::string &strAfterId,
                                   int nLimit);
    IdPage listConversionIdsByProject(const std::string &strProjectId,
                                      const std::string &strAfterId, int nLimit);
    /** @brief 测试缝：直接走索引分页、跳过主记录回退，用于验证扫描错误经 m_bError 上报。 */
    IdPage listPackageIndexPageForTest(const std::string &strProjectId,
                                       const std::string &strAfterId, int nLimit);
    /**
     * @brief 全部转换任务索引键（仅键，无正文）。
     * @return (project, task) 对，按键序即先 project 后 task 升序。
     */
    std::vector<std::pair<std::string, std::string>> listAllConversionIndexEntries();
    /** @brief 索引前缀是否为空，用于回退判定：索引空而主记录非空则走旧路径并告警。 */
    bool packageIndexEmpty();
    /** @brief 转换索引前缀是否为空，论证同 packageIndexEmpty。 */
    bool conversionIndexEmpty();
    // ---- 派生索引完整性 ----
    // package 与 conversion 分别维护：不能用全局、项目或某个前缀「非空」证明完整，同一项目
    // 内的新写入同样能制造部分索引。每次整体恢复（v2/v3）先把两者置为未知，绝不继承恢复前
    // 的本地状态；只有在安装 pending 期间由恢复后的主记录确定性重建全部成功后，才随恢复
    // 成功一起发布。未证实完整时消费者走主记录回退（listPackageIdsByProject、
    // listConversionIdsByProject、listAllConversionIndexEntries）。
    bool packageIndexComplete() const;
    bool conversionIndexComplete() const;
    /**
     * @brief 确定性重建两族索引：先删前缀旧键，再按主记录重写，分批 WriteBatch。
     * @return 重建的索引条数；失败返回 -1 并保持「完整性未知」。
     * @note 幂等、自愈分叉。键是主记录的纯投影，不使用时间、随机数与节点配置，不推进任何
     *       对象可见性。异常主记录必须报错，绝不静默跳过得出「完整」。启动路径失败只记日志：
     *       不阻止启动，读取有回退。
     */
    int64_t rebuildIndexes();
    /**
     * @brief 自重建与 §5.2 起累计的主记录扫描条目计数，用于断言 purge 复杂度从 O(V²) 降到
     *        O(P+V)。仅用于测试，不影响生产语义。
     */
    uint64_t scanEntryCount() const;
    void resetScanEntryCount();

    // ---- 批量原子写：多键业务更新必须一次落盘 ----

    /** @brief 待写入或删除的单个操作；同一批次内按顺序执行，一次 Write 原子落盘。 */
    struct RawWrite {
        std::string m_strCf;
        std::string m_strKey;
        std::string m_strValue;
        bool m_bDelete = false;
    };
    /** @brief 原子应用一批写；任一失败整体不提交并返回 false。 */
    bool applyBatch(const std::vector<RawWrite> &vWrites);

    // ---- 已应用命令版本水位 ----
    // 键 state/max_command_version 记录 apply 接受过的最高命令版本。写路径在本命令的业务
    // 写入同一 WriteBatch 内推进它，取 max(存量, 本命令 cv)，单调。它是运维回滚清单中
    // 「确认状态机持久化的最高 cv 不大于回滚目标版本」的唯一载体。旧 v2 快照缺该键时按基线
    // cv=1 处理。apply 内不读时钟与配置，确定性。
    /** @brief 标记一条命令开始施加；参数为该命令的 cv。 */
    void beginApplyCommand(uint64_t u64CommandVersion);
    /**
     * @brief 结束一条命令的施加并持久化水位。
     * @param bApplied 为 false（storage_failure 或 apply_halted）时不得推进水位。
     * @return true 表示水位已持久化，或本命令无需推进；false 表示单独补写水位失败，调用方
     *         不得确认该日志已施加。
     */
    bool finalizeApplyCommand(bool bApplied);
    /** @brief 已应用的最高命令版本；缺键按基线 cv=1，不把二进制支持版本当成已应用版本。 */
    uint64_t maxCommandVersion() const;

    // ---- P4 Stage B1.3：单次激活落盘的测试缝（无运行时消费者） ----
    /** @brief `persistFirstActivationForTest` 的结果分类。 */
    enum class ActivationFixtureResult {
        kStored,          // 首次写入成功（成对键已落盘）
        kReplayed,        // 同一身份重放：既有记录原样保留，未写盘
        kConflict,        // 身份/位置冲突：不得替换既有记录，未写盘
        kInvalid,         // 载荷或上下文不合法/不匹配：未写盘
        kStorageFailure,  // 成对写入失败（含注入），内存水位镜像不推进
    };
    /**
     * @brief 把一次已核验的 cv13 激活载荷与历史上下文成对落盘（仅测试缝，无生产接线）。
     *
     * - 载荷用 Stage A 编解码严格解析并以**规范再编码**作为确定性身份；物理条目索引/任期
     *   必须来自实际上下文（>0），`context.m_predecessorConf` 必须明确播种且
     *   `conf_index == committed_index < entry_index`，载荷的 `conf_index` 与角色集合必须与
     *   该历史上下文逐项一致（含排序/无重复/不交叠）。上下文只作匹配依据，不构成权限。
     * - 成对键：`lineage/activation/v1`（激活记录）与 `state/max_command_version`（既有水位键），
     *   同一把 MetaState 锁内读完两键后，至多一次 sync WriteBatch 同批写入。
     * - 重放：同一 `request_id` 在**同一实际索引+任期**、或**严格更晚的索引**且配置/内容相同 ⇒
     *   返回既有记录，不写盘。同一索引不同任期、更小索引、或不同身份/负载 ⇒ 冲突，不替换。
     * - 失败关闭：库未打开、存在未完成的 cv≠0 施加作用域、载荷/记录畸形、成对状态不自洽
     *   （类型错误、有证明但水位缺失或 ≥13 之外的矛盾、水位 13 却无证明、镜像不一致）一律
     *   不写盘。缺水位仅在没有证明且镜像为 0 时允许；水位 ≤11 允许首次建立证明；已有证明时
     *   水位必须精确为 13。**不**经 `beginApplyCommand`/`finalizeApplyCommand`。
     * - 写入失败（含 `m_bFailNextBatch` 注入）时两键都不落盘、内存水位镜像不推进；仅在真正
     *   发起 Write 时计一次 `m_u64BatchWrites`，写入成功后才推进镜像。
     * @note 本接口不提供鉴权、运行期权限或跨再激活的收据保留语义。
     */
    ActivationFixtureResult persistFirstActivationForTest(
        std::string_view vPayload, const RaftLog::HistoricalApplyContext &context);

    /** @brief 成对证据单键的读取状态（读取缝专用，不进入运行期路径）。 */
    enum class ActivationKeyReadState {
        kAbsent,     // 键不存在（RocksDB IsNotFound）
        kPresent,    // 键存在；m_strBytes 为其精确字节（**可为空串**）
        kTooLarge,   // 键存在但超过本键上限（proof 128 KiB / watermark 256）——不做截断
        kReadError,  // 读失败、库未打开，或读取路径抛异常——失败关闭，不返回字节
    };
    /** @brief 单键读取结果；m_strBytes 为**拥有型**副本，无悬挂视图。 */
    struct ActivationRawKey {
        ActivationKeyReadState m_eState = ActivationKeyReadState::kReadError;
        std::string m_strBytes;
    };
    /** @brief 成对证据读取结果（proof + 命令版本水位）。 */
    struct ActivationPairRead {
        ActivationRawKey m_proof;
        ActivationRawKey m_watermark;
    };
    /**
     * @brief 只读一次读取 `lineage/activation/v1` 与 `state/max_command_version` 的精确字节。
     *
     * - 两键在**同一** `m_upImpl->m_mtx` 临界区内点读（各自一次 point Get），因此返回的是同一
     *   受该互斥保护的写入序列下的成对快照；verified 写入方（persistFirstActivationForTest）
     *   与恢复路径都在该互斥下成对更新，故无需额外 RocksDB Snapshot。
     * - 不经过 `getGeneric`，也不回退内存水位镜像；只反映磁盘上的原始键。
     * - 库未打开（已 close）时两键均为 `kReadError`。open/close 不受 `m_upImpl->m_mtx` 串行化：
     *   **调用方必须排除并发的生命周期操作**（open/close），本接口不改生命周期语义。
     * - 大小判定在复制**之前**：超上限记 `kTooLarge`（不截断）；`IsNotFound` 记 `kAbsent`；其它
     *   failed status 或任何异常记 `kReadError`。存在但为空串仍记 `kPresent` + 空字节。
     * - 不做跨库保证、不构成权威/鉴权，也不声明与 Raft 日志的成对原子性。
     */
    ActivationPairRead readActivationPairEvidence() const;

    static RawWrite rawPut(const std::string &strCf, const std::string &strKey,
                           const std::string &strValue) {
        return RawWrite{strCf, strKey, strValue, false};
    }
    static RawWrite rawDelete(const std::string &strCf, const std::string &strKey) {
        return RawWrite{strCf, strKey, std::string(), true};
    }
    static const std::string &cfMeta();
    static const std::string &cfTasks();
    static const std::string &cfIdempotency();
    /** @brief 块族 CF（`chunk/`、`chunkgc/`、`chunkgen/`），避免调用方写裸串 `chunks`。 */
    static const std::string &cfChunks();
    /**
     * @brief 反向索引 CF，存 `chunkref/` 前缀，独立成 CF 以便单独 compaction（目标规模约
     *        4×10⁸ 条引用）。
     *
     * 新增 CF 后旧二进制无法直接打开本地 RocksDB（缺 CF 描述符）；回滚需恢复升级前备份，
     * 不能只切回旧快照。
     */
    static const std::string &cfChunkRefs();
    /** @brief 逐块代际水位键（chunks CF 的 `chunkgen/<chunk_id>`），供代际分配使用。 */
    static std::string keyChunkGeneration(const std::string &strChunkId);
    /**
     * @brief 上传会话键 `upload-session/<len:project>/<len:upload>`。
     *
     * 与 put/getUploadSession 同一布局；集中一处，因为状态机 apply 的批量写需要精确键。
     */
    static std::string keyUploadSession(const std::string &strProjectId,
                                        const std::string &strUploadId);
    /**
     * @brief Blob 归属键 `blob-owner/<seg(blob)>`，值 JSON 为
     *        {blob_id, project_id, package_id, version, owned_at}。
     *
     * 写入发生在发布 apply 的同一 WriteBatch 里，唯一性由状态机裁决；对象被回收时同批删除。
     */
    static std::string keyBlobOwner(const std::string &strBlobId);

    // ---- 反向索引功能标记（v1） ----
    // 索引维护由状态机内的功能标记门控：标记未提交前，所有版本的 apply 都不写索引键。标记
    // 存 meta CF 的 feature/chunkref_index，值 {"enabled":bool,"backfill_complete":bool}，
    // 随快照一起迁移——旧 v2 快照没有该标记，恢复后索引自然回到未就绪。
    bool chunkRefIndexEnabled();
    bool chunkRefIndexBackfillComplete();
    /**
     * @brief v1 兼容字段：标记启用且回填完成。
     *
     * 它不再是块层点查的门控。旧审计每轮从头扫描、遗漏来源，可以置位而索引并不完整
     * （§4.1）。保留给旧命令兼容与报表；点查判定必须用 chunkRefIndexV2Ready。
     */
    bool chunkRefIndexReady();
    /** @brief 写标记，幂等；apply 内调用，确定性。 */
    bool setChunkRefIndexFlag(bool bEnabled, bool bBackfillComplete);
    /**
     * @brief 标记值的编码，管理命令 apply 与状态机写路径共用的唯一实现。
     *
     * 两处共用同一个编码器，避免写标记与读标记的字段名漂移；漂移会让标记读不出来、被保守
     * 判定为未启用，功能静默失效。
     */
    static std::string encodeChunkRefIndexFlagValue(bool bEnabled, bool bBackfillComplete);

    // ---- 反向索引 schema v2（§4.1） ----
    // 标记存 meta CF 的 feature/chunkref_index_v2，值
    // {"enabled":bool,"generation":N,"backfill_complete":bool}。与 v1 分开：启用命令即
    // 「新派生写规则」的复制边界，完成标记只在该代次扫完全部权威来源后，由携带预期代次的
    // 命令置位。键缺失或损坏一律按未启用，保守方向，点查不得启用。
    struct ChunkRefIndexV2Flag {
        bool m_bEnabled = false;
        uint64_t m_u64Generation = 0;
        bool m_bBackfillComplete = false;
    };
    ChunkRefIndexV2Flag chunkRefIndexV2Flag();
    /**
     * @brief 点查门控：当前 schema 与代次均已启用且回填完成，代次 0 视为未启用。
     *
     * 旧 v1 的 backfill_complete 不参与本判定。
     */
    bool chunkRefIndexV2Ready();
    /**
     * @brief 派生写规则是否生效：v1 或 v2 任一启用即维护索引键。
     *
     * 两者共用同一个索引键空间；两个标记只决定可信的完成证明属于哪一代，不改变键布局。
     */
    bool chunkRefIndexWriteEnabled();
    /** @brief 写 v2 标记，幂等；apply 内调用，确定性。generation 单调不减由 apply 侧判定。 */
    bool setChunkRefIndexV2Flag(bool bEnabled, uint64_t u64Generation, bool bBackfillComplete);

    // ---- resumable_upload_assembly 功能标记（§6.1–§6.3） ----
    // 存 meta CF 的 feature/resumable_upload_assembly，值至少含 {"enabled":bool}；键缺失即
    // 未启用（旧 v2/v3 快照与全新库都落到旧语义这一保守方向）。启用命令是 cv=3 复制边界：
    // 边界之前重放旧日志维持历史语义（begin_assemble 无代次可用、到期只在维护循环裁决），
    // 边界之后装配所有权（epoch、租约、总期限）只由专用命令推进。
    bool resumableUploadAssemblyEnabled();
    /** @brief 写标记，幂等；apply 内调用，确定性。 */
    bool setResumableUploadAssemblyFlag(bool bEnabled);
    /** @brief 标记值的编码，唯一实现（见 encodeChunkRefIndexFlagValue 的说明）。 */
    static std::string encodeResumableUploadAssemblyFlagValue(bool bEnabled);

    // ---- safe_blob_gc 功能标记 ----
    // 存 meta CF 的 feature/safe_blob_gc，值至少含 {"enabled":bool}；键缺失即未启用（旧 v2
    // 快照与全新库都落到未启用这一保守方向）。随 v2/v3 全量快照原样迁移。
    bool safeBlobGcEnabled();
    /** @brief 写标记，幂等；apply 内调用，确定性。 */
    bool setSafeBlobGcFlag(bool bEnabled);
    /** @brief 标记值的编码，唯一实现（见 encodeChunkRefIndexFlagValue 的说明）。 */
    static std::string encodeSafeBlobGcFlagValue(bool bEnabled);

    // ---- conversion_cancel_resolution 功能标记（§3.1 第 3 条与 §9） ----
    // 存 meta CF 的 feature/conversion_cancel_resolution，值至少含 {"enabled":bool}；键缺失
    // 即未启用（旧 v2 快照与全新库都落到保守方向）。启用后 apply 以当前记录的
    // cancel_requested 裁决失败终态与租约回收；启用前重放旧日志维持历史语义。
    bool conversionCancelResolutionEnabled();
    /** @brief 写标记，幂等；apply 内调用，确定性。 */
    bool setConversionCancelResolutionFlag(bool bEnabled);
    /**
     * @brief 标记值的编码，唯一实现（见 encodeChunkRefIndexFlagValue 的说明）。
     *
     * 状态机写路径与管理命令 apply 的 RawWrite 共用同一个编码器，避免字段名漂移导致标记
     * 读不出来、被保守判定为未启用，进而让启用动作静默失效。
     */
    static std::string encodeConversionCancelResolutionFlagValue(bool bEnabled);

    // ---- credential_order_v1 功能标记 ----
    // 存 meta CF 的 feature/credential_order_v1，值至少含 {"enabled":bool}；键缺失即未启用
    // （旧快照与全新库都落回旧墙钟语义这一保守方向）。启用后一律按 Raft 顺序索引裁决撤销，
    // 旧墙钟水位只用于辨认 legacy 范围。读入口与在线、离线启用入口共用这一处解码。
    bool credentialOrderEnabled();

    // ---- admin_result_v1 功能标记（§9 第 8 条） ----
    // 存 meta CF 的 feature/admin_result_v1，值
    // {"enabled":bool,"activated_at_ms":N,"prior_failures_recorded":bool}；键缺失即未启用
    // （旧 v2/v3 快照与全新库都落到保守方向：确定性失败的缓存与审计按边界之前的历史行为
    // 不落盘）。标记随快照原样迁移，不新增 CF、不改快照格式。
    struct AdminResultFlag {
        bool m_bEnabled = false;
        // 边界时刻，取命令携带的 now_ms；apply 不读本机时钟。重复启用不移动它。
        int64_t m_i64ActivatedAtMs = 0;
    };
    AdminResultFlag adminResultFlag();
    /** @brief 复制边界是否已建立，即确定性失败是否落盘首结果与审计。 */
    bool adminResultEnabled();
    /**
     * @brief 标记值的编码，唯一实现（见 encodeChunkRefIndexFlagValue 的说明）。
     *
     * 状态机写路径与管理命令 apply 的 RawWrite 共用同一个编码器；字段名漂移会让标记读不
     * 出来、被保守判定为未启用，失败首结果落盘静默失效。
     */
    static std::string encodeAdminResultFlagValue(bool bEnabled, int64_t i64ActivatedAtMs);
    /** @brief 前缀存在性点查：一次 Seek 加常数次比较，成本与前缀内键数、仓库规模无关。 */
    bool hasKeyWithPrefix(const std::string &strCf, const std::string &strPrefix);
    /**
     * @brief 带错误信号的前缀存在性点查。
     * @param pbOk [out] false 表示迭代器出错。
     * @note 读不到绝不能当成不存在：引用判定（点查 GC 门控）必须能分辨两者，否则会删掉仍被
     *       引用的块。
     */
    bool hasKeyWithPrefixChecked(const std::string &strCf, const std::string &strPrefix,
                                 bool *pbOk);
    /**
     * @brief 从原始 JSON 解码对象记录，与 getObject、listObjects 同一解码规则。
     * @return 无法解码时返回 `std::nullopt`，调用方必须保留块、阻止回填完成并报告原因。
     * @note 审计按键值分页扫描时必须复用同一判定；两处各写一套会把「能不能解码」判出不同
     *       结论。
     */
    static std::optional<ObjectRecord> decodeObjectValue(const std::string &strJson);
    // 迭代计数测试缝与落盘失败注入，用于同批性与复杂度断言。
    void resetScanCounter();
    uint64_t scanCounter() const;
    uint64_t batchWriteCountForTest() const;
    void failNextBatchForTest();
    // 测试缝：令下一次单独补写命令版本水位（finalizeApplyCommand 的补写路径）失败一次，
    // 用于断言旧错误日志恢复在水位未落盘时不得确认已施加。生产不调用。
    void failNextCommandVersionWriteForTest();
    // 测试缝：令下一条带错误信号的按键值扫描（含 scanGenericWithKeysFrom 的续扫）读取失败
    // 一次，用于断言引用判定与保留期回收把「读不到」当作「不能判定」：保留数据、推迟回收、
    // 指标输出 NaN 而不是 0。生产不调用。
    void failNextScanForTest();
    // 测试缝：令下一条键匹配前缀的点读（readRaw）抛出存储读取失败异常一次，
    // 用于单副本读故障注入测试，验证 applyStorageFailureResult 阻止 lastApplied 推进。
    void failNextReadForTest(const std::string &strKeyPrefix);
    // 测试缝：令第 u64Call 次 hasKeyWithPrefixChecked（从 1 起）读取失败一次，用于断言
    // 点查引用判定在累计了前一条删除计划之后遇到读取失败时，整条命令不落盘、不推进水位。
    // 0 表示关闭；生产不调用。
    void failPrefixCheckOnCallForTest(uint64_t u64Call);
    // 测试缝：保持每次 hasKeyWithPrefixChecked 读取失败，直到再次调用并传 false。
    // 用于真实 Raft 重放循环里的"已提交但持续施加失败"窗口；生产不调用。
    void setFailPrefixChecksForTest(bool bFail);

    // ---- 通用键读写（账号、会话等新命名空间复用；调用方负责键布局） ----

    /** @brief 读通用键；`std::nullopt` 表示不存在。 */
    std::optional<std::string> getGeneric(const std::string &strCf, const std::string &strKey);
    /** @brief 同步落盘写通用键；返回是否成功，状态机写入失败必须可感知。 */
    bool putGeneric(const std::string &strCf, const std::string &strKey,
                    const std::string &strValue);
    /**
     * @brief 同一 CF 的多键原子写。
     *
     * 血缘的一批事实/实体/边/序号必须全有或全无；逐键 putGeneric 会留下半批状态。
     * 与单键写相同，apply 路径把命令版本水位并入同一 WriteBatch。
     */
    bool putGenericBatch(const std::string &strCf,
                         const std::vector<std::pair<std::string, std::string>> &vEntries);
    /** @brief 前缀内全部值，字典序。 */
    std::vector<std::string> scanGeneric(const std::string &strCf, const std::string &strPrefix);
    /** @brief 一个键值对；需要回写同一键时使用，如离线批量吊销会话（值里不含键）。 */
    struct RawEntry {
        std::string m_strKey;
        std::string m_strValue;
    };
    std::vector<RawEntry> scanGenericWithKeys(const std::string &strCf,
                                              const std::string &strPrefix);
    /**
     * @brief 带错误信号的按键值前缀枚举（§4.1）：遍历与 scanGenericWithKeys 相同，但
     *        RocksDB 迭代器出错时返回 false 并清空结果。
     *
     * 引用判定必须能区分「没有引用」与「读不到」；后者绝不能当成无引用，否则会删掉仍被
     * 引用的数据。
     */
    bool scanGenericWithKeysChecked(const std::string &strCf, const std::string &strPrefix,
                                    std::vector<RawEntry> &vOut);

    /**
     * @brief 一页前缀扫描结果，供幂等清扫续扫。
     *
     * `m_bTruncated` 为真表示因到达上限而提前停止、后面还有条目；调用方据此把游标推进到
     * 已扫到的最后一条，下一轮从该键续扫。
     */
    struct ScanPage {
        std::vector<RawEntry> m_vEntries;
        bool m_bTruncated = false;
        // 迭代器出错：已返回的条目可能不完整。保留期回收必须把它当「读不全」，跳过本轮并
        // 计入失败指标，而不是把读不到当成「没有可回收条目」，否则会把失败报成 0。
        bool m_bError = false;
    };
    /**
     * @brief 带起始键与条目上限的前缀扫描。
     * @param strAfterKey 排他起点；空表示从头。
     * @param nMaxEntries 本页条目上限。
     * @note 一次全量扫、无扫描上界时，nLimit 只限删除数不限扫描量。
     */
    ScanPage scanGenericWithKeysFrom(const std::string &strCf, const std::string &strPrefix,
                                     const std::string &strAfterKey, size_t nMaxEntries);
    // 维护循环专用的有界页面入口：只返回固定数量的上传会话、转换记录、转换索引与 GC
    // pending 键值。调用方必须用最后一个键续扫，不能把整个前缀物化到内存。
    ScanPage scanUploadSessionsFrom(const std::string &strAfterKey, size_t nMaxEntries);
    ScanPage scanConversionRecordsFrom(const std::string &strAfterKey, size_t nMaxEntries);
    ScanPage scanConversionIndexFrom(const std::string &strAfterKey, size_t nMaxEntries);
    ScanPage scanChunkGcPendingFrom(const std::string &strAfterKey, size_t nMaxEntries);

    // ---- 管理命令记录族（`adminop/` 去重、`admin_audit/` 审计） ----
    // 键布局统一由 keycodec 负责；这里集中两族的读写与有界续扫入口，保留期回收不必在引擎侧
    // 拼裸前缀，两族随快照往返也只需在这一处核对。续扫用排他起点与条目上限，绝不整库扫描：
    // 一次维护只处理有界批。
    std::optional<std::string> getAdminOpRecord(const std::string &strAdminOpId);
    std::optional<std::string> getAdminAuditRecord(const std::string &strAdminOpId);
    ScanPage scanAdminOpRecordsFrom(const std::string &strAfterKey, size_t nMaxEntries);
    ScanPage scanAdminAuditRecordsFrom(const std::string &strAfterKey, size_t nMaxEntries);
    // 两族的精确写入与删除：按 admin_op_id 定位单键。没有前缀删除入口，回收不得误删同族的
    // 其它记录。
    static RawWrite rawPutAdminOp(const std::string &strAdminOpId, const std::string &strValue);
    static RawWrite rawDeleteAdminOp(const std::string &strAdminOpId);
    static RawWrite rawPutAdminAudit(const std::string &strAdminOpId, const std::string &strValue);
    static RawWrite rawDeleteAdminAudit(const std::string &strAdminOpId);
    /** @brief 幂等冲突不覆盖首次审计，以（admin_op_id, fingerprint）落独立不可变键。 */
    static RawWrite rawPutAdminAuditConflict(const std::string &strAdminOpId,
                                             const std::string &strFingerprint,
                                             const std::string &strValue);
    /** @brief 回收留痕，独立族 `admin_reclaim/<kind>/<index>`，不被两族回收扫描命中。 */
    static RawWrite rawPutAdminReclaimSummary(const std::string &strKind, uint64_t u64ApplyIndex,
                                              const std::string &strValue);

    // ---- 有界 Seek 分页（§4.1） ----
    // 真分页：Seek 到 strStartKey（默认含端，可切换为排他；空串表示前缀首键）后按下标
    // 逐条读取，同时限定条目数、累计读取字节与迭代器错误。审计与回填据此在有限静态数据集上推进游标，既不先全量
    // listObjects 或扫描成 vector 再截断，也不会把读不到当成没有更多键。
    /**
     * @brief 一页有界扫描结果。
     *
     * `m_bOk` 为 false 表示迭代器出错或严格模式下首条记录超预算：结果不完整/不可接受，
     * 调用方必须保留块、阻止完成并报告原因。`m_bOversizedFirst` 区分二者。
     */
    struct BoundedScanResult {
        std::vector<RawEntry> m_vEntries;
        bool m_bHasMore = false;   // 达到上限且后面还有条目（需要继续 Seek）
        uint64_t m_u64BytesRead = 0;
        bool m_bOk = false;
        // 严格字节模式下，首条记录本身超过预算：本页为空、游标不得前进，且不能当成
        // "前缀已扫尽"（m_bOk 同时为 false 以强制调用方区分读取失败/超限与 EOF）。
        bool m_bOversizedFirst = false;
    };
    /**
     * @brief 有界 Seek 分页；默认保持历史语义（起点含端、首条超预算仍接受）。
     *
     * @param bStartKeyExclusive 为真时把 strStartKey 当排他游标：跳过恰好等于它的键。
     * @param bStrictBytes       为真时在复制键值之前用 RocksDB Slice 长度判断预算；首条
     *                           记录本身超预算时返回空页、m_bOversizedFirst=true、不前进。
     *                           默认 false，保持既有调用方的 inclusive/首条接受行为。
     */
    BoundedScanResult scanPrefixBounded(const std::string &strCf, const std::string &strPrefix,
                                        const std::string &strStartKey, size_t nMaxEntries,
                                        uint64_t u64MaxBytes,
                                        bool bStartKeyExclusive = false,
                                        bool bStrictBytes = false);

    /**
     * @brief 本地恢复代次；每次成功的快照恢复后自增。
     *
     * 本地游标不是复制完成证据：安装快照或从快照恢复会改变索引的权威内容，审计必须废弃进度
     * 重新开始。该计数是纯本地量，不进状态机、不随快照迁移，供审计比对「游标是否跨越了一次
     * 恢复」。
     */
    uint64_t restoreEpoch() const;

    // ---- 写入（经 Raft apply 回调；必须确定性） ----
    /**
     * @brief 写对象记录。
     * @return 是否成功落盘。状态机关键写入（对象、块、节点、任务）失败表示所声明的状态未
     *         持久化，调用方不得据此认为已提交。
     */
    bool putObject(const ObjectRecord &record);
    /**
     * @brief 写对象记录，并在功能标记已启用时于同一 WriteBatch 内写它的反向索引键。
     *
     * 对 `record.m_vChunks` 每项写 `chunkref/<chunk_id>/o/<seg(object_id)>/<index>` 到
     * chunkrefs CF。同批保证「对象记录可见」与「索引存在」之间没有窗口。索引写由功能标记
     * 门控：标记未启用时不写任何索引键。索引键由 record 派生，不改命令形状；失败整体不落盘。
     */
    bool putObjectWithChunkRefs(const ObjectRecord &record);
    /**
     * @brief 对象删除与写墓碑的三态结果。
     *
     * 删除是幂等业务命令：维护循环在多个节点上重跑、同一条命令被重放，都会再次删除同一个
     * 对象。「记录不存在或已是墓碑」是业务成功，不能与落盘失败共用同一个 false；否则 apply
     * 会把前者报成 database_unavailable、applyCommandChecked 抛异常，全集群在同一条命令上
     * 反复重放并确定性失败，lastApplied 永久停住，只能改代码恢复。
     */
    enum class DeleteOutcome {
        kApplied,          // 墓碑已写入 / 记录已删除
        kAbsentOrDeleted,  // 记录不存在或已是墓碑：无需写入，业务上成功
        kStorageFailure,   // 落盘失败：apply 必须停止推进
    };
    DeleteOutcome deleteObjectTombstone(const std::string &strObjectId, uint64_t u64CommitIndex);
    /**
     * @brief 彻底移除对象记录，GC 在墓碑数据回收后调用。
     *
     * 记录本就不存在时返回 `kAbsentOrDeleted`（业务成功）：purge_object 与 delete_object
     * 同属幂等删除。
     */
    DeleteOutcome deleteObjectRaw(const std::string &strObjectId);
    /**
     * @brief 直接写块记录，不分配代际。
     *
     * 生产写入一律走 putChunkAllocatingGeneration；直接写会绕过水位、复用已用过的代际，
     * 迟到的旧代际副本删除会删掉新副本。
     */
    bool putChunk(const ChunkRecord &record);
    /**
     * @brief 写入块记录并在状态机内分配代际。
     *
     * 生效值 = max(命令携带的代际, max(逐块水位, 现有记录代际, 本块回收墓碑代际) + 1)。
     * 记录、逐块水位与墓碑清除（写入保护）在同一 WriteBatch 落盘，因此崩溃不会让水位落后于
     * 记录，也不会留下「记录已写、墓碑还在」的窗口。水位按 CF 全量快照迁移，删除块记录不会
     * 让它回退，所以同内容再上传永远得到没用过的更大代际。逐块而非全局水位，保证升级前日志
     * 的重放得到与旧规则相同的代际，不会让重放节点与在线节点分叉。成功时 `record` 被写回
     * 生效代际。
     *
     * @param u64Index 该命令的 Raft 日志索引；0 表示未知或直接调用，不做重放去重。同一索引
     *                 重放时只把记录回填为存量代际、不写任何键，因此「已施加、lastApplied
     *                 未持久化」的重放不会再抬高水位与记录代际。
     * @param pbReservationStale `record.m_u64Reservation` 非 0 时在写入前复核：该块已被
     *                 实际回收的最大代际覆盖预约（reservation <= max_gc）即不写任何键并置真，
     *                 函数返回 true（业务拒绝，不是落盘失败）。写入方据此区分
     *                 reservation_stale（需重新分配）与 database_unavailable。判据不看
     *                 chunkGenerationFloor：后者含普通 alloc 推进的水位，会误拒并发同内容
     *                 上传（§5.7）。
     * @param pbGenerationExhausted 返回 false 时区分原因：真表示该块水位已到上限，是确定性
     *                 业务条件，重放与重试都不会变；假表示 WriteBatch 落盘失败。apply 必须
     *                 据此区分，否则业务条件被报成落盘失败会让 lastApplied 永久停住。
     * @param strAssemblyRefObjectId 非空且 `nAssemblyRefIndex` 大于等于 0 时，同批写装配
     *                 引用：meta CF 的 `object/<id>/chunk/<index>` 与（索引启用时）chunkrefs
     *                 的反向索引。
     * @param strUploadProjectId 上传项目与上传 ID 非空且 `nUploadPartNumber` 大于等于 0 时，
     *                 同批复核上传会话并写分片进度，使 GC 看不到「块已提交、会话无进度」的
     *                 中间态。
     * @param pstrUploadRejectCode 分片进度被业务规则拒绝时写入拒绝码（`not_found`、
     *                 `invalid_state`、`invalid_request`、`upload_expired`、
     *                 `upload_expiry_unknown`、`part_conflict`）。
     */
    bool putChunkAllocatingGeneration(ChunkRecord &record, uint64_t u64Index = 0,
                                      bool *pbReservationStale = nullptr,
                                      bool *pbGenerationExhausted = nullptr,
                                      const std::string &strAssemblyRefObjectId = std::string(),
                                      int nAssemblyRefIndex = -1,
                                      const std::string &strUploadProjectId = std::string(),
                                      const std::string &strUploadId = std::string(),
                                      int nUploadPartNumber = -1,
                                      std::string *pstrUploadRejectCode = nullptr);
    /**
     * @brief 为若干块提前分配代际（命令 alloc_chunk_generations，§11）。
     *
     * 每块的分配值 = 该块现有下界（逐块水位、记录、墓碑的最大值）加 1，并把水位推进到分配
     * 值，同一 WriteBatch。分配只写水位不写记录，因此「分配后未提交」只留下一个更大的水位，
     * 不会让代际回退或复用。非法或重复的 `chunk_id` 被跳过。
     *
     * @param mapOut [out] 每块的分配代际。
     * @param pbGenerationExhausted 非空时区分「某块水位耗尽」（确定性业务条件）与落盘失败。
     * @param u64Index 该命令的 Raft 日志索引；0 表示未知或直接调用。同一索引重放返回存量
     *                 分配且不再推进水位。
     * @return false 表示失败，调用方按未达多数派处理。
     */
    bool allocateChunkGenerations(const std::vector<std::string> &vChunkIds, uint64_t u64Index,
                                  std::map<std::string, uint64_t> &mapOut,
                                  bool *pbGenerationExhausted = nullptr);
    /**
     * @brief 该块已用过的代际下界：max(逐块水位, 现有记录代际, 回收墓碑代际)。
     *
     * @return 下界；`UINT64_MAX` 表示耗尽。
     * @note 分配与写入共用本函数，保证两条路径给出同一单调序列。返回值仍含普通 alloc 推进
     *       的水位，因此不再用作预约作废判据（§5.7）：预约判据以 chunkMaxGcGeneration 为
     *       界，本函数只用于代际分配 max(携带值, floor+1)。
     *       fail-closed：水位键存在但解析失败时抛 `std::runtime_error`，不让 apply 推进
     *       lastApplied，而不是退回记录或墓碑。块记录与墓碑都被清掉后退回 0，会给已用过的
     *       代际重新分配，迟到的旧代际副本删除会删掉新副本。只有 apply 侧的分配与写入路径
     *       调用它，没有只读工具会被这个异常打断。
     */
    uint64_t chunkGenerationFloor(const std::string &strChunkId);
    /**
     * @brief 该块已被实际回收过的最大代际（max_gc）。
     *
     * 与 generation 同键（`chunkgen/<chunk_id>`），仅在 delete_chunk、delete_chunks 的 apply
     * 于删除真正发生时与墓碑同一 WriteBatch 推进（§5.7）。缺省 0（旧键无该字段按 0 上转换，
     * 0 永不误判）。三处预约复核据此判定「预约的那一代确实已被回收」，普通 alloc 不再使
     * 在途预约失效。
     */
    uint64_t chunkMaxGcGeneration(const std::string &strChunkId);
    /** @brief 移除块元数据记录，GC 回收无引用块时调用；返回是否成功。 */
    bool deleteChunkRaw(const std::string &strChunkId);
    /**
     * @brief 删除块记录、落回收墓碑、推进 max_gc，三者同一 WriteBatch（§5.7）。
     *
     * 崩溃不会留下「记录已删、max_gc 未推进」或「墓碑已写、记录还在」的中间态。
     * `u64DeletedGeneration` 为被删记录的 generation，max_gc 取 max(存量, 它)；水位
     * generation 与 last_index 原样保留（last_index 属分配与写入命令，删除命令不得覆盖）。
     */
    bool deleteChunkLeavingTombstone(const std::string &strChunkId,
                                     const std::string &strTombstoneJson,
                                     uint64_t u64DeletedGeneration);

    // 块回收意图（GC 墓碑）：同 CF，键前缀 chunkgc/<chunk_id>，值
    // {chunk_id, generation, replica_nodes, deleted_at_ms}。与块记录分开存放，避免
    // reclaimOrphans 扫 chunk/ 前缀时把它当 ChunkRecord 解析。
    bool putChunkGc(const std::string &strChunkId, const std::string &strValue);
    std::optional<std::string> getChunkGc(const std::string &strChunkId);
    bool deleteChunkGc(const std::string &strChunkId);
    std::vector<RawEntry> listChunkGc();

    // ---- 跨节点 GC 任务（键族见 keycodec.h；协议见 chunkgctask.h） ----
    // 复制功能标记 feature/chunk_gc_v2（meta CF）：键缺失或损坏即未启用（旧 v2/v3 快照与
    // 全新库都落到历史语义）。启用后所有会删除或覆盖旧墓碑的 apply 路径都必须先在同一批保留
    // 该代际的 pending 任务，不能先清墓碑、下轮再补任务。
    bool chunkGcV2Enabled();
    bool setChunkGcV2Flag(bool bEnabled);
    /** @brief 标记值的编码，读方与写方共用；字段名漂移会让标记静默读成未启用。 */
    static std::string encodeChunkGcV2FlagValue(bool bEnabled);

    // 逐代任务（chunks CF，`chunkgc_pending/<chunk_id>/<be64 generation>`）：一个代际一个
    // 不可变任务，值为 chunkgctask.h 的 canonical JSON。
    std::optional<std::string> getChunkGcPending(const std::string &strChunkId,
                                                 uint64_t u64Generation);
    bool deleteChunkGcPending(const std::string &strChunkId, uint64_t u64Generation);
    /** @brief 某块的全部代际任务；键尾为 be64，结果按代际升序。 */
    std::vector<RawEntry> listChunkGcPendingForChunk(const std::string &strChunkId);
    /**
     * @brief 全部代际任务（跨块；键升序即先按 chunk_id 再按代际），供 Leader 的确认与
     *        完成循环以及观测 gauge 使用。
     * @return RocksDB 读失败时返回 false 并清空 `vOut`：调用方必须能区分「没有任务」与
     *         「读不到」，观测绝不能把读失败报成 0 积压。
     */
    bool listAllChunkGcPending(std::vector<RawEntry> &vOut);

    // ---- 回填分页、迁移核对与不可规范化墓碑的退出路径 ----
    /**
     * @brief 按复制墓碑键顺序分页读取（`chunkgc/` 前缀，键升序）的一页。
     *
     * `m_bOk` 为 false 表示迭代器读失败：结果不完整，调用方不得据此宣称「扫描完成」或
     * 「未迁移数量为 0」，否则等于把读不到当成已迁移。
     */
    struct ChunkGcTombstonePage {
        std::vector<RawEntry> m_vEntries;  // 键 = chunkgc/<chunk_id>，值 = 墓碑原文
        bool m_bHasMore = false;
        bool m_bOk = false;
    };
    /**
     * @brief 读取一页墓碑。
     * @param strAfterKey 排他游标；空串表示从前缀头开始。
     * @param nMaxEntries 每页条目上限。
     * @note 游标是键而不是序号：换 Leader 或重启后从头开始同样正确，回填按完整值 CAS，
     *       重复回填幂等。
     */
    ChunkGcTombstonePage scanChunkGcTombstonePage(const std::string &strAfterKey,
                                                  size_t nMaxEntries);

    /**
     * @brief 迁移核对的计数（只读，不改任何 apply 行为）。
     *
     * 全量扫描墓碑键族后把每条分入三类：
     *   - migrated：墓碑可规范化成任务，且同代同值任务已存在。
     *   - remaining：可规范化但任务缺失（回填尚未覆盖，或同代任务值矛盾）。
     *   - unrepresentable：generation 为 0、缺字段、未知字段、坏副本集合或坏 JSON，无法
     *     推断删除范围，留作审计与显式处置。
     *
     * 回填每完成一次全量扫描就用它核对 remaining 是否为 0；只读，不写键、不改判据。
     */
    struct ChunkGcMigrationCounts {
        uint64_t m_u64Tombstones = 0;
        uint64_t m_u64Migrated = 0;
        uint64_t m_u64Remaining = 0;
        uint64_t m_u64Unrepresentable = 0;
        uint64_t m_u64PendingTasks = 0;
        bool m_bOk = false;
    };
    ChunkGcMigrationCounts countChunkGcMigration();

    /**
     * @brief 不可规范化墓碑的只读盘点条目。
     *
     * 脱敏：`chunk_id` 只保留前 8 位十六进制与原长度。`m_strValueSha256` 是完整墓碑值的
     * SHA-256，人工据此确认处置的就是现场这一条。
     */
    struct ChunkGcTombstoneAuditEntry {
        std::string m_strChunkIdMasked;
        std::string m_strReason;
        uint64_t m_u64Generation = 0;
        bool m_bHasDeletedAt = false;
        uint64_t m_u64ReplicaCount = 0;
        std::string m_strValueSha256;
    };
    std::vector<ChunkGcTombstoneAuditEntry> auditUnrepresentableChunkGcTombstones(
        size_t nMaxEntries, bool *pbTruncated, bool *pbOk);

    /**
     * @brief 不可规范化墓碑的显式处置结果（人工确认后经 Raft 施加）。
     */
    enum class ChunkGcDisposalOutcome {
        kApplied,
        kNotFound,        // 墓碑已不在（已被别的流程处理）：不写，业务拒绝
        kChanged,         // 墓碑值已变化：CAS 不匹配，保留现场
        kRepresentable,   // 墓碑可规范化：必须走回填，拒绝人工丢弃
        kBadAction,       // action 不是 delete/quarantine
        kStorageFailure,  // 落盘失败
    };
    /**
     * @brief 处置一条不可规范化墓碑。
     *
     * 约束：
     *   - 完整值 CAS：当前墓碑必须逐字节等于 `strExpectedTombstone`。
     *   - 只接受不可规范化的墓碑：可规范化的必须走回填，人工丢弃会丢真实清理义务。
     *   - 先写一条只读处置记录 `chunkgc_disposed/<id>`（含墓碑全值摘要与动作），再删墓碑。
     *     quarantine 与 delete 的区别只在记录里的 action；两者都把未知义务转成可审计的终态。
     *   - 处置绝不动任何块文件：它结束的是「这条旧墓碑指向哪一代、哪些副本」的未知义务，
     *     不是清理动作本身。
     */
    ChunkGcDisposalOutcome disposeChunkGcTombstone(const std::string &strChunkId,
                                                   const std::string &strExpectedTombstone,
                                                   const std::string &strAction,
                                                   const std::string &strReason,
                                                   int64_t i64DisposedAtMs);
    std::optional<std::string> getChunkGcDisposalRecord(const std::string &strChunkId);

    /**
     * @brief 块记录的完整值摘要，用于 delete_chunks_v2 的 expected_record_digest。
     * @return 对 `chunk/<id>` 的原始存储值取 SHA-256；记录不存在返回 `std::nullopt`。
     * @note 不重新编码再取摘要：重新序列化会让「值变了但重编码后相同」的情形假通过。
     */
    std::optional<std::string> chunkRecordValueDigest(const std::string &strChunkId);

    /**
     * @brief 保留辅助函数，把墓碑规范化成 pending 任务并追加到本批写集合。
     *
     * @return 标记为 true 时正常追加（同值幂等，同代矛盾为 `kConflict`，调用方必须整批
     *         放弃）；标记为 false 时立即返回 `kNotEnabled`，不追加任何键，历史语义逐字节
     *         不变；墓碑无法规范化（旧代 0、缺字段、未知字段、坏副本集合）返回
     *         `kUnrepresentable`，调用方不得清墓碑，应保留并告警，由回填与审计接管。
     */
    ChunkGcRetention appendChunkGcPendingRetention(const std::string &strChunkId,
                                                   const std::string &strTombstoneValue,
                                                   std::vector<RawWrite> &vWrites);
    /**
     * @brief 批量写集的三态结论。
     *
     * `kConflict` 表示同代矛盾任务，整批不得落盘，但业务上可以正常推进日志；`kStorageFailure`
     * 才是 RocksDB 写失败，不推进 lastApplied。两者混用会让矛盾任务被报成
     * database_unavailable 而卡死重放。
     */
    enum class ChunkGcWriteOutcome { kApplied, kConflict, kStorageFailure };
    /**
     * @brief 追加「墓碑、删块记录、推进 max_gc」三条写（§5.7 的同一批不变量）。
     *
     * 标记为 true 时内部调用保留辅助函数，把 pending 任务写进同一批，旧 delete 命令新产生的
     * 墓碑同样不能只留墓碑。返回保留结论：`kConflict` 与 `kUnrepresentable` 时本批不含
     * pending，但墓碑、删记录与水位仍按历史语义追加，墓碑本身承载删除意图，不会丢删哪个
     * 代际。
     */
    ChunkGcRetention appendChunkDeleteWrites(const std::string &strChunkId,
                                             const std::string &strTombstoneValue,
                                             uint64_t u64DeletedGeneration,
                                             std::vector<RawWrite> &vWrites);
    /** @brief delete_chunks_v2 的 applied 项；一条命令的所有写进同一个 WriteBatch。 */
    struct ChunkGcDeleteWrite {
        std::string m_strChunkId;
        std::string m_strTombstoneValue;
        std::string m_strPendingValue;
        uint64_t m_u64Generation = 0;
    };
    /** @brief 逐项复核同代是否已有矛盾任务后才写；任一项矛盾即整批不写。 */
    ChunkGcWriteOutcome applyChunkGcDeletes(const std::vector<ChunkGcDeleteWrite> &vItems);
    /**
     * @brief 回填写集：写 pending 并清墓碑，同一批。
     *
     * 保留原 `deleted_at_ms`，不推进 max_gc：max_gc 的推进点是元数据实际删除，不是回填。
     */
    struct ChunkGcBackfillWrite {
        std::string m_strChunkId;
        uint64_t m_u64Generation = 0;
        std::string m_strPendingValue;
    };
    /** @brief 同 applyChunkGcDeletes：任一项与已有任务矛盾则整批不写。 */
    ChunkGcWriteOutcome applyChunkGcBackfill(const std::vector<ChunkGcBackfillWrite> &vItems);
    /** @brief 完成写集：删该代际的 pending，并在 `bDeleteTombstone` 时同批清墓碑。 */
    bool applyChunkGcCompletion(const std::string &strChunkId, uint64_t u64Generation,
                                bool bDeleteTombstone);
    bool putNode(const NodeRecord &record);
    bool putTask(const TaskRecord &record);
    bool deleteTask(const std::string &strTaskId);
    bool putIdempotency(const std::string &strTenant, const std::string &strKey, int nStatus,
                        const std::string &strResponse);
    bool putPackageVersion(const std::string &strPackageId, uint64_t u64Version,
                           const std::string &strJson);
    bool putToken(const std::string &strDigest, const std::string &strJson);

    // ---- Raft 状态机接口 ----

    uint64_t commitIndex() const { return m_u64CommitIndex; }
    void setCommitIndex(uint64_t u64Index) { m_u64CommitIndex = u64Index; }
    uint64_t term() const { return m_u64Term; }
    void setTerm(uint64_t u64Term) { m_u64Term = u64Term; }

    /**
     * @brief 全量快照，日志过长时由 Raft 调用（§8）；调用方须先暂停 apply。
     *
     * 格式 v2：键值一律 base64。原始键含大端整数，直接当 JSON 对象的键会被替换成 U+FFFD，
     * 导致撞键或静默写错键。快照带 "format":2 字段。
     */
    std::string snapshotJson() const;
    /**
     * @brief 从快照恢复。
     *
     * 接受 v2，以及不含 U+FFFD 的旧格式（无 "format" 字段）；含 U+FFFD 的旧格式拒绝，键已
     * 被破坏。
     * @return false 表示拒绝或落盘失败。
     */
    bool restoreSnapshotJson(const std::string &strJson);

    // ---- format:3 文件式快照 ----
    /**
     * @brief 两阶段导出的阶段一：捕获边界与同一个 RocksDB Snapshot。
     *
     * 调用方须持 Raft 互斥时调用，保证与 apply 同一一致性边界；六个 CF 的迭代器共用同一
     * ReadOptions 快照。阶段二在锁外逐记录序列化与落盘。导出单实例门控，与恢复、关闭互斥
     * （RocksDB Snapshot 句柄本身不解决生命周期冲突）。
     */
    std::shared_ptr<SnapshotExportHandle> beginSnapshotExport(uint64_t u64SnapshotIndex,
                                                             uint64_t u64SnapshotTerm);
    bool finishSnapshotExport(const std::shared_ptr<SnapshotExportHandle> &handle,
                              SnapshotFileDescriptor *pDesc);
    /** @brief 与文件导出使用同一个一致性句柄；兼容旧节点的 format:2 JSON，锁外完成。 */
    std::string finishSnapshotJsonExport(const std::shared_ptr<SnapshotExportHandle> &handle);
    /** @brief 便捷封装：begin 加 finish，不做锁外分离；测试与单节点路径用。 */
    bool exportSnapshotFile(uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm,
                            SnapshotFileDescriptor *pDesc);
    /**
     * @brief 按描述符安装 format:3 快照：校验文件 total_sha256 与头部边界，按有界
     *        WriteBatch 清空并重建全部六个 CF（分批、可重入）。
     * @param u64ExpectIndex 安装请求边界；与头部不一致即拒绝。
     * @param u64ExpectTerm  安装请求任期；与头部不一致即拒绝。
     * @return 完整校验成功后才发布边界（fail-closed）。
     */
    bool restoreSnapshotFile(const SnapshotFileDescriptor &desc, uint64_t u64ExpectIndex,
                             uint64_t u64ExpectTerm);
    /**
     * @brief 不可变快照文件的保留引用登记表。
     *
     * 释放导出互斥门不等于释放文件：登记表用引用计数表达「文件仍被使用」，用根持有保护
     * 持久化描述符引用的路径，并把引用归零的旧代放进锁外回收队列；unlink 一律不在持锁时做。
     */
    SnapshotFileRegistry &snapshotFileRegistry();
    const SnapshotFileRegistry &snapshotFileRegistry() const;
    /**
     * @brief 清理 `<root>/snapshots` 下未被引用的孤儿快照文件，启动时调用。
     * @param strKeepPath 当前描述符路径；空表示无。
     * @return 删除的文件数。
     */
    uint64_t cleanupOrphanSnapshotFiles(const std::string &strKeepPath);
    /**
     * @brief 测试缝：上次 format:3 导出的记录条数与字节数。
     *
     * 用于断言导出路径不构造整份内存 JSON、规模与 snapshotJson 分离。生产不读。
     */
    uint64_t lastExportRecordCountForTest() const;
    uint64_t lastExportBytesForTest() const;
    /**
     * @brief 测试缝：分批恢复中途崩溃的模拟钩子。
     *
     * 每次分批恢复成功提交一批后，以已提交批次数（从 1 起）调用；返回 false 表示模拟该批
     * 后崩溃，恢复立即停止并返回 false（不发布边界、不清标记），由调用方重入重建。生产为空。
     */
    void setRestoreBatchHookForTest(std::function<bool(uint64_t)> fnHook);
    /**
     * @brief 只读检测报告，供 inspect 工具与停机后现场判断使用。
     *
     * 报告各键族计数、后缀长度不合法的键数与含 U+FFFD 的键数；不写任何键。
     */
    std::string inspectStateReport() const;

    const std::string &nodeId() const { return m_strNodeId; }

private:
    friend class lineage_evidence_fixture::AutomaticActivationSnapshotHarness;
    friend class MetaStateReadSnapshot;
    friend struct ReadSnapshotState;
    /**
     * @brief **测试 only**：以独立命名导出一次"激活专用"快照文件（P4 2C2b）。
     *
     * 与 `finishSnapshotExport` 共用同一实现（`finishSnapshotExportImpl(handle, pDesc, true)`），
     * 区别仅在文件名与描述符内容：
     * - 文件名固定前缀 `activation-export-`（不与 `snapshot-` / `activation-chunk-` 冲突），
     *   后缀是**独占随机**临时名派生出的唯一 stem；先 `O_EXCL` 创建临时文件，
     *   提交前再对最终路径做 `lstat` 存在性（含符号链接）拒绝。
     * - 描述符的 `m_u64CommitIndex` 取**已发出头部**的同一边界（非零），等于期望边界；
     *   路径与完整摘要同样来自本次写出结果。
     * - 只有拿到有效保留租约才算成功；成功之后若交接失败（含租约获取失败/路径冲突），
     *   只回收**本次自己**创建且无引用的文件（尽力而为），绝不删除既存或他人文件。
     *
     * 作用域与边界：仅在既有导出互斥门内运行，假定 snapshotDir 无外部写入者；**不**声称
     * 文件系统范围内无竞争，也不改变普通导出路径的命名/描述符语义。
     * @param handle 必须由**本实例** `beginSnapshotExport` 产生的一次性句柄。
     * @param pDesc  非空输出；失败时不保证内容有意义。
     */
    bool finishUniqueActivationSnapshotExportForTest(
        const std::shared_ptr<SnapshotExportHandle> &handle, SnapshotFileDescriptor *pDesc);
    /**
     * @brief `finishSnapshotExport` 与作用域路径的共享实现。
     * @param bActivationScoped false 时命名与描述符语义与原实现**完全一致**；
     *        true 时使用独占随机名 + 显式 `commit_index` + 租约/存在性约束。
     */
    bool finishSnapshotExportImpl(const std::shared_ptr<SnapshotExportHandle> &handle,
                                  SnapshotFileDescriptor *pDesc, bool bActivationScoped);
    /**
     * @brief 恢复与快照安装的收尾：由恢复后的主记录确定性重建全部派生索引。
     * @return false 表示索引未证实完整，调用方据此保持 pending 或未就绪，绝不能把该状态
     *         当成安装成功发布。
     * @note 必须在不持内部锁时调用，重建自身要取同一把锁。
     */
    bool rebuildIndexesForRestore();
    bool putRaw(const std::string &strCf, const std::string &strKey, const std::string &strValue);
    bool deleteRaw(const std::string &strCf, const std::string &strKey);
    // 锁内：把已应用命令版本水位（state/max_command_version）追加进 batch，仅当当前命令的
    // cv 严格高于已持久化水位时才写。返回是否加入，不改内存镜像。调用方须已持锁。
    bool appendCommandVersionWatermarkLocked(rocksdb::WriteBatch &batch);
    // 锁内：写入成功后把内存镜像推进到本命令的 cv。调用方须已持锁并确认写入成功。
    void commitCommandVersionMirrorLocked();
    // 锁内：从 RocksDB 读取水位键并刷新内存镜像（缺键或损坏按 0 未知，对外读取再按基线）。
    void loadMaxCommandVersionLocked();
    std::optional<std::string> readRaw(const std::string &strCf, const std::string &strKey);
    std::vector<std::string> scanRaw(const std::string &strCf, const std::string &strPrefix);
    rocksdb::ColumnFamilyHandle *handleFor(const std::string &strCf);
    /**
     * @brief 逐块代际水位（键 `chunkgen/<chunk_id>` 的完整值）。
     *
     * `m_u64Generation` 是已分配到的最大代际；`m_u64LastIndex` 是最后写入该水位的 Raft 索引
     * （重放幂等）；`m_u64MaxGc` 是已被实际回收过的最大代际（§5.7 的预约作废判据）。
     * last_index 与 max_gc 缺失（旧二进制写入）按 0 即未知处理。
     */
    struct ChunkGenerationWatermark {
        uint64_t m_u64Generation = 0;
        uint64_t m_u64LastIndex = 0;
        uint64_t m_u64MaxGc = 0;
    };
    /**
     * @brief 读取逐块水位。
     * @return 无水位键返回 `std::nullopt`；JSON 损坏也返回 `std::nullopt`，表示查询语义上
     *         没有可用水位，不代表可以按 0 分配——分配路径 chunkGenerationFloor 对损坏水位
     *         fail-closed。
     */
    std::optional<ChunkGenerationWatermark> chunkGenerationWatermark(
        const std::string &strChunkId);
    /**
     * @brief 读取逐块水位的 {generation, last_index}。
     * @return 无水位键或 JSON 损坏返回 `std::nullopt`，重放幂等判定据此认为没有存量值，随后
     *         chunkGenerationFloor 对损坏水位 fail-closed；last_index 缺失（旧二进制写入）
     *         按 0 即未知处理。
     */
    std::optional<std::pair<uint64_t, uint64_t>> chunkGenerationRecord(
        const std::string &strChunkId);

    struct Impl;
    /** @brief 两阶段导出句柄的具体类型；私有嵌套以便访问 Impl，定义在 .cpp。 */
    struct ExportHandle;
    std::unique_ptr<Impl> m_upImpl;
    Config m_config;
    std::string m_strNodeId;
    uint64_t m_u64CommitIndex = 0;
    uint64_t m_u64Term = 0;
};

}  // namespace engine
}  // namespace sp
