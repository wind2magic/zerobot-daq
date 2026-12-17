/**
 * @file lineage_store.h
 * @brief 血缘规范记录在 MetaState 中的键布局与原子写入。
 *
 * 约束：
 *   - 事实、实体、边与项目登记序号在同一 WriteBatch 提交；半批状态不可见。
 *   - 事实键由 native_id 与 record_sha256 共同确定；同一事实重传不新增边或序号。
 *   - 实体身份只由 lineage::nodeId 决定；同一身份再次出现时保留首次定义并只允许
 *     PENDING_REFERENCE 升级为 KNOWN。
 *   - 本类不读取时间、文件或网络；apply 只按命令载荷写入。
 */
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/jsonutil.h"
#include "engine/metastate.h"

namespace sp::engine {
class MetaState;
}

namespace sp::engine::lineage {

/**
 * @brief 批次登记语义。
 *
 * - kLegacy：保持既有 cv11/cv24 行为（默认）。批内读取只见已提交 DB，不看本批暂存；
 *   父记录晚于子记录到达同一批时，子记录按 pending_reference 处理。
 * - kConsistent：cv26 依赖就绪队列 + 冻结身份 winner；父先实际接受再解锁子，状态仍按
 *   原始输入序返回。等待父的候选按确定的 first-ready 规则冻结，不做事后改判。仅 cv26
 *   及显式调用方使用。
 */
enum class IngestSemantics {
    kLegacy,
    kConsistent,
};

/** @brief 全局功能开关、修订号与原子 outbox 激活标记；revision=0 表示尚未写入。 */
struct FeatureState {
    bool m_bEnabled = false;
    uint64_t m_u64Revision = 0;
    /**
     * @brief 全局原子 outbox 激活标记（单调，只升不降）。
     *
     * 缺失或 false 表示旧语义；true 表示后续 CV45 生产者边界已激活。该标记不是项目级
     * 开关：`lineage/feature` 是全局记录，项目能力读取只回显这一全局值。
     */
    bool m_bAtomicOutbox = false;
};

/**
 * @brief 全局功能记录的严格读取结果。
 *
 * 与 `readFeature` 的兼容口径不同：这里必须把「键不存在」与「存在但损坏/不可读」分开。
 * 缺键按旧语义默认 disabled/revision=0/atomic=false；损坏或不可读一律失败关闭，调用方
 * 不得把它当成缺省关闭继续写入。
 */
enum class FeatureReadStatus {
    kAbsent,   // 键不存在：旧语义默认值
    kOk,       // 存在且形状严格合法
    kCorrupt,  // 存在但读取失败/JSON 畸形/字段类型非法
};

/**
 * @brief CV45 严格 marker/enabled 快照。
 *
 * 所有 native producer 与激活路径共用同一谓词，避免各自重复解码功能记录。
 */
struct AtomicOutboxGateState {
    bool m_bMarker = false;
    bool m_bEnabled = false;
};

/** @brief 对外可重试的 503 错误码：过期 producer 命中了已激活的 CV45 边界。 */
inline constexpr char kAtomicOutboxRequiredCode[] = "lineage_atomic_outbox_required";

/**
 * @brief 严格读取全局 marker 并做 CV45 水位一致性检查。
 *
 * - 缺键按旧语义 marker=false/enabled=false；
 * - 读取失败、JSON 畸形、字段类型非法：返回 false，strError 为原因（调用方
 *   storage_failure，绝不当作缺省关闭）；
 * - marker=true 且已应用水位 <45：自相矛盾，返回 false；
 * - marker=false 且水位 >=45 合法（后续更高 CV 功能可能已应用）。
 */
bool readAtomicOutboxGate(MetaState &meta, AtomicOutboxGateState &state, std::string &strError);

/** @brief 激活回执的严格读取结果；损坏与身份不匹配必须分开。 */
enum class AtomicOutboxReceiptStatus {
    kAbsent,
    kOk,
    kCorrupt,
    kIdentityMismatch,
};

/** @brief 已校验的激活回执正文。 */
struct AtomicOutboxReceipt {
    Json m_jsResponse = Json::object();
    uint64_t m_u64Revision = 0;
    bool m_bEnabled = false;
};

/**
 * @brief 严格读取 200 成功激活回执。
 *
 * - 缺键返回 kAbsent；原始字节不可解析、status≠200、字段类型异常、response 形状非法、
 *   marker 非 true、revision 非正数、已编码的 tenant/key 与期望不匹配 → kCorrupt。
 * - fingerprint 与期望不同返回 kIdentityMismatch（同一幂等键不同请求）。
 * - 绝不修复或重写损坏回执；调用方按 storage_failure 失败关闭。
 */
AtomicOutboxReceiptStatus readAtomicOutboxReceipt(
    MetaState &meta, const std::string &strTenant, const std::string &strKey,
    const std::string &strExpectedFingerprint, uint64_t u64ExpectedRevision,
    bool bExpectedEnabled, AtomicOutboxReceipt &receipt, std::string &strError);

/** @brief 一次事实批次的结果；m_vStatuses 与输入记录一一对应。 */
struct IngestOutcome {
    uint64_t m_u64RegistrationSeq = 0;
    size_t m_nAccepted = 0;
    size_t m_nAlreadyReceived = 0;
    size_t m_nConflicts = 0;
    size_t m_nPendingReference = 0;
    size_t m_nEntities = 0;
    size_t m_nEdges = 0;
    std::vector<std::string> m_vStatuses;
};

/**
 * @brief 同批追加写入的计划回调（见 LineageStore::ingestRecordsWithPlan）。
 *
 * 约束：
 *   - 只在事实/实体/边/序号结算之后调用一次，此时 \p outcome 给的是**实际**逐项结果；
 *     不允许据输入记录预判状态。
 *   - 只能往 \p vExtras 追加；基础事实写集合不可擦改。回调返回 false 时整批不提交
 *     （不留下事实、序号或 extras 的任何持久写）。
 *   - 不得在此读时钟/文件/网络；时间与限额由命令携带（§14.3）。
 *   - (CF,key) 冲突（与基础写集合或 extras 内部重复）由存储层判定并整批拒绝，
 *     不采用「后者胜」。
 */
using LineageWritePlan = std::function<bool(
    const IngestOutcome &outcome, std::vector<MetaState::RawWrite> &vExtras,
    std::string &strError)>;

/** @brief 一条已投影的业务记录（native 适配器或外部解析器输出）。 */
struct ProjectedRecord {
    std::string m_strRecordType;
    std::string m_strRecordId;
    std::string m_strProducerComponent;
    std::string m_strProducerVersion;
    Json m_jsOccurredAt = nullptr;
    Json m_jsEventSeq = nullptr;
    Json m_jsCorrection = nullptr;
    Json m_jsSource = Json::object();
    Json m_jsSubject = nullptr;
    Json m_vLinks = Json::array();
    Json m_vGaps = Json::array();
    Json m_jsPayload = Json::object();
    /**
     * @brief 可选的原始接收时间；空串表示使用批次级 strReceivedAt。
     *
     * 复核重放旧等待项时用来保留队列项里已有的 received_at；不影响事实摘要。
     */
    std::string m_strReceivedAt;
};

/** @brief 血缘元数据仓库；所有方法都经 MetaState 的同步写/点查。 */
class LineageStore {
public:
    explicit LineageStore(MetaState &meta);

    /**
     * @brief 读全局功能开关；未写入时返回 disabled/revision=0/atomic=false。
     *
     * 兼容口径（旧路径）：缺键与整体 JSON 畸形都按历史 disabled 缺省处理。
     * `atomic_outbox` 存在时必须是布尔，否则返回 false；历史 cv11 记录没有该字段，
     * 因此旧编码/回放语义不受影响。CV45 正确性关键路径必须用 `readFeatureStrict`
     * 区分「缺键」与「损坏/不可读」。
     */
    bool readFeature(FeatureState &state);
    /**
     * @brief 在同一请求的只读快照上读全局功能开关；语义与 `readFeature` 相同。
     *
     * 缺键按历史默认值；JSON 畸形、字段类型非法或底层点读错误均返回 false，调用方不得
     * 把读失败当成缺省关闭。供需要跨键一致视图的读路径使用。
     */
    bool readFeature(const MetaStateReadSnapshot &snapshot, FeatureState &state);
    /**
     * @brief 条件更新功能开关（CAS）。
     *
     * 普通旧路径：读取口径与历史一致（缺键/整体 JSON 畸形按 disabled 缺省处理），
     * `atomic_outbox` 一旦存在则严格按布尔解析并原样保留，普通开关写不会清除它。
     *
     * @param u64ExpectedRevision 0 表示首次创建；不匹配返回 false 且不写。
     */
    bool writeFeature(bool bEnabled, uint64_t u64ExpectedRevision, uint64_t &u64NewRevision);

    /**
     * @brief 严格读取全局功能记录：缺键按旧默认值；损坏/不可读失败关闭。
     *
     * - `kAbsent`：disabled/revision=0/atomic=false。
     * - `kOk`：persisted `schema_version==1` 且字段严格合法；缺失 `atomic_outbox` 视为 false。
     * - `kCorrupt`：读取失败、JSON 畸形、非对象、`schema_version` 非 1、字段类型非法，或
     *   `atomic_outbox` 存在但非布尔。`strError` 给出原因，调用方不得当缺键继续。
     *
     * 仅供 CV45 正确性关键路径；普通旧路径继续用 `readFeature` 保持历史回放语义。
     */
    FeatureReadStatus readFeatureStrict(FeatureState &state, std::string &strError);

    /**
     * @brief 只构建功能记录写入，追加到调用方的单个 `vWrites`，不落盘。
     *
     * 调用方（后续 CV45 激活 apply）必须把幂等回执等也放入同一 `vWrites`，在激活命令的
     * apply 作用域内只调用一次 `MetaState::applyBatch`（水位随 pending CV 同批追加）。
     *
     * 严格读取当前记录，缺键按 revision=0；精确 CAS（缺键只接受 0，禁 `UINT64_MAX`），
     * 成功后新 revision=+1，`atomic_outbox` 为旧值 OR 本次请求（永不清除）。标记为 false
     * 时编码与旧 cv11 写入器逐字节一致。失败不追加任何功能记录写入。
     *
     * @param stateOut 成功时的功能记录新状态。
     */
    bool buildFeatureWrite(bool bEnabled, bool bAtomicOutboxRequest,
                           uint64_t u64ExpectedRevision,
                           std::vector<MetaState::RawWrite> &vWrites, FeatureState &stateOut,
                           std::string &strError);

    /** @brief 读项目登记水位；未初始化返回 0 与 true。 */
    bool readRegistrationSeq(const std::string &strProjectId, uint64_t &u64Seq);
    /**
     * @brief 在只读快照上读项目登记水位；未初始化返回 0 与 true。
     *
     * 点读错误或值不是合法十进制 uint64 时返回 false。
     */
    bool readRegistrationSeq(const MetaStateReadSnapshot &snapshot,
                             const std::string &strProjectId, uint64_t &u64Seq);

    /**
     * @brief 原子登记一批已规范化的 native_fact。
     *
     * 先整批校验再写；任一事实非法则整批拒绝（strError 给出下标与原因）。已登记的
     * 事实计入 m_nAlreadyReceived，不推进序号，也不新增实体/边。
     */
    bool ingestFacts(const std::string &strProjectId, const std::vector<Json> &vFacts,
                     const std::string &strReceivedAt, IngestOutcome &outcome,
                     std::string &strError,
                     IngestSemantics eSemantics = IngestSemantics::kLegacy);

    /**
     * @brief 原子登记一批已投影记录，并可附带同批写入（导入任务/逐项记录）。
     *
     * 事实身份为 (project, producer.component, record_id)：同摘要重传计 already_received，
     * 异摘要计 conflict 并写入矛盾组，不覆盖首次事实。\p vExtraPuts 的键值与本批同一
     * WriteBatch 提交，供导入任务与事实保持全有或全无。
     *
     * 失败语义（只承诺已证实的行为）：
     *   - **可证无写**：计划拒绝、extras 与基础写集合冲突，以及 failNextBatchForTest 测试缝，
     *     三者在调用底层 DB 之前返回，因此确定没有持久写入。该测试缝**不模拟**真实 I/O 故障
     *     或进程崩溃，不得据它声称已验证磁盘写入失败路径。
     *   - **底层 Write 失败**：只能报告「未能确认成功」。同一 WriteBatch 的原子边界保证整批
     *     全有或全无，但**不等于**错误返回必然零效果——持久结果可能不确定，需以恢复后的
     *     实际内容为准，调用方重试前应先读状态。
     *   - 返回 false 时 \p outcome 不可用（含提交前预计算计数，接口不承诺回滚内存字段）。
     */
    bool ingestRecords(const std::string &strProjectId,
                       const std::vector<ProjectedRecord> &vRecords,
                       const std::string &strReceivedAt,
                       const std::vector<std::pair<std::string, std::string>> &vExtraPuts,
                       IngestOutcome &outcome, std::string &strError,
                       IngestSemantics eSemantics = IngestSemantics::kLegacy);

    /**
     * @brief 与 ingestRecords 同义，但在事实结算之后允许额外写入进入同一 WriteBatch。
     *
     * 语义与 ingestRecords 的唯一差别：
     *   - 全部事实/实体/边/序号结算后调用一次 \p plan，拿到**实际** outcome 并追加 extras；
     *     即使本批全部 already_received（基础写集合为空）也照常调用，以便只写幂等/回执；
     *   - plan 与 extras 均不改变基础写集合；(CF,key) 与基础集合冲突或 extras 内部重复时
     *     整批拒绝并返回 false，不做「后者胜」覆盖。
     *   - plan 为空时最终 KV 与错误文案与 ingestRecords 完全一致。
     *
     * 失败语义（与 ingestRecords 一致，只承诺已证实的行为）：
     *   - **可证无写**：plan 拒绝、extras 与基础写集合冲突、extras 内部重复，以及
     *     failNextBatchForTest 测试缝，都在调用底层 DB 之前返回，确定无持久写入。
     *     该测试缝**不模拟**真实 I/O 故障或崩溃。
     *   - **底层 Write 失败**：只能报告「未能确认成功」；同批原子不等于错误必然零写，
     *     持久结果可能不确定，以恢复后的实际内容为准。
     *   - 只有返回 true 时 \p outcome 才描述本批实际结果；false 时 \p outcome 不可用。
     */
    bool ingestRecordsWithPlan(const std::string &strProjectId,
                               const std::vector<ProjectedRecord> &vRecords,
                               const std::string &strReceivedAt,
                               const std::vector<std::pair<std::string, std::string>> &vExtraPuts,
                               const LineageWritePlan &plan, IngestOutcome &outcome,
                               std::string &strError,
                               IngestSemantics eSemantics = IngestSemantics::kLegacy);

    /** @brief 待补引用反向索引键 lineage/pending/<project>/<sha(parent_ref)>。 */
    static std::string pendingKey(const std::string &strProjectId,
                                  const std::string &strParentRef);

    /** @brief 重建期间 building 代的实体/边键前缀（切换后作为历史代保留）。 */
    static std::string buildingPrefix(const std::string &strProjectId, uint64_t u64Generation);
    static std::string buildingEntityKey(const std::string &strProjectId, uint64_t u64Generation,
                                         const std::string &strNodeId);
    static std::string buildingEdgeKey(const std::string &strProjectId, uint64_t u64Generation,
                                       const std::string &strRelationId);

    /** @brief 父记录 → 更正子记录的反向索引键。 */
    static std::string correctionIndexKey(const std::string &strProjectId,
                                          const std::string &strParentRef);

    /** @brief 记录身份键 lineage/record/<project>/<component>/<record_id>。 */
    static std::string identityKey(const std::string &strProjectId,
                                   const std::string &strProducerComponent,
                                   const std::string &strRecordId);

    /**
     * @brief 消费待复核队列：对已到达父的等待者重新登记（每轮最多 100 项）。
     *
     * 复核采用父记录当前修订号做 CAS；成功关联生成新的登记序号，首次接收状态保留在
     * 原事实里。返回本轮重新登记成功的条数。
     */
    bool processReviewQueue(const std::string &strProjectId, const std::string &strReceivedAt,
                            size_t &nProcessed, std::string &strError);

    /**
     * @brief 一致消费待复核队列（cv26 边界）：本批只结清实际裁决完成的条目。
     *
     * 与 processReviewQueue 的差别（旧方法保持原行为）：
     *   - \p nLimit 是**每次 drain** 的上限，不是单个父记录的等待者上限；同一父记录下超过
     *     \p nLimit 的项保留在队列中，绝不丢弃。
     *   - 只有实际得到终态（accepted/already_received/conflict/invalid）的项才从队列重写或
     *     删除；选中但仍是 pending_reference、CAS 不匹配、未选中以及无法解析的项原样保留。
     *   - 事实、队列条目和进度标记在**同一个** WriteBatch 提交（经 ingestRecordsWithPlan）；
     *     任何一步失败都不会出现「墓碑已写、事实未登记」的半批。
     *   - 非零 \p u64ApplyIndex 写入游标型进度标记（`resume_key` + `resume_offset`，offset 是
     *     同批重写后的位置）；同一 apply 索引重放时直接返回上次结清数，不翻页。
     *   - 扫描预算与成功结清上限分开：已知不可处理的项不消耗 \p nLimit；非终态项保留，
     *     游标越过它们，逐轮/绕回推进，避免前方 pending 项饿死后方可处理项。
     *   - 复核保留等待项已有的 `source` 与 `received_at`；旧格式缺失时回退批次时间。
     *
     * @param nProcessed 本次实际从队列结清的条目数（非 accepted 数）。
     * @note 旧墓碑（processReviewQueue 留下的 CONSUMED 键）不在此自动恢复；缺失的等待体
     *       无法凭空重建，不要把它当作完整队列继续使用。
     */
    bool processReviewQueueConsistent(const std::string &strProjectId,
                                      const std::string &strReceivedAt, size_t nLimit,
                                      uint64_t u64ApplyIndex, size_t &nProcessed,
                                      std::string &strError);

    /** @brief 是否还有待复核项。 */
    bool hasPendingReview(const std::string &strProjectId);

    /** @brief 点查业务记录身份（component/record_id）；不存在返回 nullopt。 */
    std::optional<Json> readIdentity(const std::string &strProjectId,
                                     const std::string &strProducerComponent,
                                     const std::string &strRecordId);
    /** @brief 点查事实记录；不存在返回 nullopt。 */
    std::optional<Json> readFact(const std::string &strProjectId,
                                 const std::string &strNativeId,
                                 const std::string &strRecordSha256);
    /** @brief 点查实体记录。 */
    std::optional<Json> readEntity(const std::string &strProjectId, const std::string &strNodeId);
    /** @brief 点查支持边记录。 */
    std::optional<Json> readEdge(const std::string &strProjectId, const std::string &strRelationId);
    /** @brief 项目内全部事实（字典序），供证据检索与索引重建。 */
    bool listFacts(const std::string &strProjectId, std::vector<Json> &vFacts);
    /**
     * @brief 在只读快照上读项目内全部事实（字典序）；失败清空输出并返回 false。
     *
     * 键前缀扫描错误或任一事实不可解析都必须让调用方看到失败，不得退化成空事实集。
     */
    bool listFacts(const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
                   std::vector<Json> &vFacts);
    /** @brief 项目内全部矛盾组（字典序）。 */
    bool listConflicts(const std::string &strProjectId, std::vector<Json> &vConflicts);
    /** @brief 点查矛盾组。 */
    std::optional<Json> readConflict(const std::string &strProjectId,
                                     const std::string &strConflictId);
    /** @brief 项目内全部实体/边（字典序），供查询快照组装。 */
    bool scanGraph(const std::string &strProjectId, std::vector<Json> &vEntities,
                   std::vector<Json> &vEdges);
    /**
     * @brief 在只读快照上读项目内全部实体/边（字典序）；失败清空输出并返回 false。
     *
     * 扫描错误或任一记录不可解析都必须显式失败，调用方不得把残缺图当成完整图。
     */
    bool scanGraph(const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
                   std::vector<Json> &vEntities, std::vector<Json> &vEdges);

    /** @brief 键布局（测试与运维诊断复用；外部 ID 一律 encodeSegment）。 */
    static std::string featureKey();
    static std::string seqKey(const std::string &strProjectId);
    static std::string factKey(const std::string &strProjectId, const std::string &strNativeId,
                               const std::string &strRecordSha256);
    static std::string entityKey(const std::string &strProjectId, const std::string &strNodeId);
    static std::string conflictKey(const std::string &strProjectId,
                                   const std::string &strConflictId);
    static std::string edgeKey(const std::string &strProjectId, const std::string &strRelationId);

private:
    MetaState &m_meta;
};

}  // namespace sp::engine::lineage
