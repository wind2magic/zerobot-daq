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

/** @brief 项目功能开关与修订号；revision=0 表示尚未写入。 */
struct FeatureState {
    bool m_bEnabled = false;
    uint64_t m_u64Revision = 0;
};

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

    /** @brief 读全局功能开关；未写入时返回 disabled/revision=0。 */
    bool readFeature(FeatureState &state);
    /**
     * @brief 条件更新功能开关（CAS）。
     *
     * @param u64ExpectedRevision 0 表示首次创建；不匹配返回 false 且不写。
     */
    bool writeFeature(bool bEnabled, uint64_t u64ExpectedRevision, uint64_t &u64NewRevision);

    /** @brief 读项目登记水位；未初始化返回 0 与 true。 */
    bool readRegistrationSeq(const std::string &strProjectId, uint64_t &u64Seq);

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
    /** @brief 项目内全部矛盾组（字典序）。 */
    bool listConflicts(const std::string &strProjectId, std::vector<Json> &vConflicts);
    /** @brief 点查矛盾组。 */
    std::optional<Json> readConflict(const std::string &strProjectId,
                                     const std::string &strConflictId);
    /** @brief 项目内全部实体/边（字典序），供查询快照组装。 */
    bool scanGraph(const std::string &strProjectId, std::vector<Json> &vEntities,
                   std::vector<Json> &vEdges);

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
