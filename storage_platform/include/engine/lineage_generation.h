/**
 * @file lineage_generation.h
 * @brief 血缘派生索引「代」重建的只读判据（S1 切片，纯只读、**非生产接线**）。
 *
 * ## 结构约束（本版重写的核心）
 *
 * 判定的**唯一公开入口**是 `judgePrepare` / `judgeFinish`，它们都**接受
 * `IGenerationReader& ` 并各自调用一次 `openSnapshot()`**，在**同一个持有视图**内
 * 自行读取所需数据。没有"公共元数据-only 判定"这条通路：调用方无法先把
 * 元数据喂进来拿一个通过结论、再叠加错误。
 *
 * 内部预检一律返回 `Blocker`（**只含阻断，不含通过结论**）；成功结论**只在函数
 * 末尾**由全部前置条件都满足时产生。任何失败都同时给出 `verdict=拒绝` 与**精确**
 * `reason`。
 *
 * ## 水位语义：base 是固定水位，候选是追平水位
 *
 * `base_cursor` 是本次重建**固定**的起始流位，`active_stream_head` 是当前**追平**
 * 流位。二者一般不同，**禁止**拿固定 base 的历史与追平候选直接比对。
 *
 * 本切片**只支持 `head == base 水位`** 这一可证情形（重建期间无新事件）；其它情形
 * 明确 **fail closed**（`kWatermarkDiffers`）。**不得凭空实现 replay**：跨水位的历史
 * 投影需要生产侧的重放契约，本模块不发明它。
 *
 * ## 候选必须核对真实持久承诺字段
 *
 * 候选的"已追平"不能只信自报 hash：必须核对持久契约字段（`committed_event_ord`、
 * `commitment_kind`、`schema_version`、`project_id`、`generation`），并在
 * `kCommitmentReplay` 情形下要求 commitment 与**同水位规范历史**逐条一致。
 *
 * ## 读一致性
 *
 * 合法性来自 `openSnapshot()` 的**绑定语义**，不是调用方自报的布尔或扫描次数。
 * `PageOutcome` 只有 `kExhausted` 表示"确实读完"；未执行/不完整/错误/部分行都不能
 * 当空或当完整。同一视图内允许多次分页，但接口无换源入口。
 *
 * **适配器真实绑定待生产接线**：本模块不假定任何现存持久字段、键布局或快照格式，
 * 也不授权生产切换。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "common/crypto.h"
#include "common/jsonutil.h"

namespace sp::engine::lineage_generation {

// ---------------------------------------------------------------------------
// 读取结果：终止必须显式
// ---------------------------------------------------------------------------

/** @brief 一份读取的结果；只有 `kExhausted` 表示确实读到了完整数据。 */
enum class PageOutcome {
    kNotExecuted = 0, ///< 没有真的执行（不得当空）。
    kIncomplete,      ///< 执行了但没读完（不得当完整）。
    kFailed,          ///< 读取报错（不得当空 baseline）。
    kPartialRows,     ///< 读到的行本身不完整。
    kExhausted,       ///< 明确读到了本段全部数据。
};

inline bool pageUsable(PageOutcome eOutcome) { return eOutcome == PageOutcome::kExhausted; }

// ---------------------------------------------------------------------------
// 观测到的值：缺失/未知/观测到三者严格分开
// ---------------------------------------------------------------------------

/** @brief 三态观测：未知（没查）与未观测（查了没有）与观测到，不许互相折叠。 */
enum class ObservationState {
    kUnknown = 0,  ///< 没有取得该事实（读取未执行/未完成）。
    kAbsent,       ///< 明确观测到"不存在"。
    kPresent,      ///< 明确观测到存在，值有效。
};

/** @brief 一个代号观测。 */
struct GenerationPointer {
    ObservationState m_eState = ObservationState::kUnknown;
    uint64_t m_u64Generation = 0;

    bool present() const { return m_eState == ObservationState::kPresent && m_u64Generation != 0; }
    bool absent() const { return m_eState == ObservationState::kAbsent; }
};

/** @brief 一个序号观测（event_ord / business_seq 都以此为载体）。 */
struct SeqPointer {
    ObservationState m_eState = ObservationState::kUnknown;
    uint64_t m_u64Value = 0;

    bool present() const { return m_eState == ObservationState::kPresent; }
    bool absent() const { return m_eState == ObservationState::kAbsent; }
};

/** @brief 代状态；只认设计明文的两种。 */
enum class GenerationState { kUnknown = 0, kActive, kBuilding };

/** @brief 承诺类型：本切片只认"与同水位规范历史逐条一致"这一可证情形。 */
enum class CommitmentKind {
    kUnknown = 0,
    kCommitmentReplay, ///< commitment 必须等于同水位规范历史的重算摘要。
};

/**
 * @brief `lineage/generation/<project>/<generation>` 的持久承诺字段。
 *
 * 这些是**真实持久契约**字段：候选的自报 hash 不可信，必须核对它们。
 */
struct GenerationMeta {
    PageOutcome m_eOutcome = PageOutcome::kNotExecuted;
    GenerationState m_eState = GenerationState::kUnknown;
    GenerationPointer m_id;
    /** 该代所属项目；与判定请求的项目必须一致。 */
    std::string m_strProjectId;
    /** 该代承诺的 schema 版本；非 `kSupportedSchemaVersion` 即拒绝。 */
    uint64_t m_u64SchemaVersion = 0;
    /** base：本次重建**固定**的起始流位（event_ord）。 */
    SeqPointer m_baseCursor;
    /** 该代已提交到的流位（event_ord）；追平判定用它。 */
    SeqPointer m_committedEventOrd;
    /** 独立持久固定的 base commitment 摘要。 */
    bool m_bHasBaseCommitment = false;
    std::string m_strBaseCommitmentSha256;
    CommitmentKind m_eCommitmentKind = CommitmentKind::kUnknown;
    /**
     * 读者是否证明 commitment 与规范历史**来源分离**。
     * 为假即禁止据其推进；本模块不接受候选自比。
     */
    bool m_bCommitmentSourceSeparate = false;
};

inline constexpr uint64_t kSupportedSchemaVersion = 1;

/** @brief 活动流头：显式观测到的 event_ord。 */
struct StreamHead {
    PageOutcome m_eOutcome = PageOutcome::kNotExecuted;
    SeqPointer m_eventOrd;
};

/** @brief 当前在服务的代与 building 指针观测。 */
struct ActivePointerObservation {
    PageOutcome m_eOutcome = PageOutcome::kNotExecuted;
    GenerationPointer m_pointer;
};

/** @brief 一条修订；`business_seq` 是业务登记序号，**不是** event_ord。 */
struct RevisionEvent {
    uint64_t m_u64BusinessSeq = 0;
    std::string m_strRecordId;
    std::string m_strRecordSha256;
    std::string m_strCanonicalBody;
    uint64_t m_u64ValidToSeq = 0; ///< 右开；0 表示未终止。
};

/** @brief 一条事实的修订历史。 */
struct FactHistory {
    std::string m_strFactKey;
    std::vector<RevisionEvent> m_vRevisions;
    std::string m_strActiveRecordSha256;
};

/** @brief 一条支持边的可见区间（右开，business_seq 语义）。 */
struct EdgeVisibility {
    std::string m_strRelationId;
    uint64_t m_u64ValidFromSeq = 0;
    uint64_t m_u64ValidToSeq = 0;
    bool m_bTerminated = false;
};

/** @brief 一段 checked 历史。 */
struct HistorySlice {
    PageOutcome m_eOutcome = PageOutcome::kNotExecuted;
    std::vector<FactHistory> m_vFacts;
    std::vector<EdgeVisibility> m_vEdges;
};

// ---------------------------------------------------------------------------
// checked reader：一次绑定、持有、只读、不可变
// ---------------------------------------------------------------------------

/**
 * @brief 一个持有的不可变一致性视图。
 *
 * 生命周期内底层快照不得推进；同一视图内允许多次分页读取，接口**不提供换源入口**。
 * 真实实现属于后续生产接线，本切片不实现也不假定。
 */
class IGenerationReadView {
public:
    virtual ~IGenerationReadView() = default;
    virtual GenerationMeta readMeta(uint64_t u64Generation) = 0;
    virtual StreamHead readStreamHead() = 0;
    virtual ActivePointerObservation readActivePointer() = 0;
    virtual ActivePointerObservation readBuildingPointer() = 0;
    /** @brief 读**规范历史**（独立于候选）；`u64EventOrd` 指明所读水位。 */
    virtual HistorySlice readCanonicalHistory(uint64_t u64EventOrd) = 0;
    /** @brief 读**候选历史投影**（独立于规范历史）。 */
    virtual HistorySlice readCandidateHistory(uint64_t u64Generation) = 0;
};

/**
 * @brief checked reader：`openSnapshot()` 一次绑定一个不可变视图。
 *
 * 声明为纯接口；测试提供可替换的实现，因此可以对"实际调用了哪些读取"做可见断言。
 */
class IGenerationReader {
public:
    virtual ~IGenerationReader() = default;
    /** @brief 取得持有的不可变快照；失败返回 nullptr，**不得以空视图代替**。 */
    virtual std::unique_ptr<IGenerationReadView> openSnapshot() = 0;
};

// ---------------------------------------------------------------------------
// 结论
// ---------------------------------------------------------------------------

/** @brief finish 结论：只表达"本快照内前置条件成立"，**不发起切换**。 */
enum class FinishVerdict { kPreconditionsHold = 0, kRejected = 1 };

/** @brief prepare 结论：独立类型，**不可**混作 finish。 */
enum class PrepareVerdict { kMayStartBuilding = 0, kRejected = 1 };

/** @brief 拒绝原因码。 */
enum class GenerationReason {
    kOk = 0,
    kReaderUnavailable,      ///< 0 拿不到快照（错误适配器/无快照）。
    kRecordUnavailable,      ///< 1 元数据/指针未到手或读失败。
    kRecordMalformed,        ///< 1 持久契约字段非法（schema/项目/代号/承诺类型）。
    kBuildingNotCleared,     ///< 2 prepare：已观测到 building。
    kBuildingNotPending,     ///< 2 finish：明确没有待验 building。
    kBuildingUnknown,        ///< 2 finish：building 是否存在于未证（不许当不存在）。
    kNotCaughtUp,            ///< 3 游标缺失或不相等。
    kWatermarkDiffers,       ///< 3 head != base 固定水位（本切片不重放，fail closed）。
    kBaseNotClosed,          ///< 4 固定 base 不闭合/不匹配/承诺类型不支持。
    kBaseNotSeparated,       ///< 4 无法证明来源分离。
    kScanFailed,             ///< 5 某个 checked 读取没读尽。
    kActiveNotObserved,      ///< 6 active 未观测或为 0。
    kCandidateMismatch,      ///< 6 候选身份（项目/代/状态）与 building 指针不符。
    kBuildingNotAboveActive, ///< 6 候选代号未严格大于 active。
    kHistoryIncomplete,      ///< 7 候选历史与同水位规范历史不一致（含整条缺失）。
};

/** @brief 判据元信息：优先序用于保证"先命中者胜"可判别。 */
struct GenerationReasonInfo {
    GenerationReason m_eReason;
    int m_nPriority;
    const char *m_szCode;
};

inline std::vector<GenerationReasonInfo> reasonTable() {
    return {
        {GenerationReason::kOk, 0, "ok"},
        {GenerationReason::kReaderUnavailable, 0, "reader_unavailable"},
        {GenerationReason::kRecordUnavailable, 1, "generation_record_unavailable"},
        {GenerationReason::kRecordMalformed, 1, "generation_record_malformed"},
        {GenerationReason::kBuildingNotCleared, 2, "building_not_cleared"},
        {GenerationReason::kBuildingNotPending, 2, "building_not_pending"},
        {GenerationReason::kBuildingUnknown, 2, "building_unknown"},
        {GenerationReason::kNotCaughtUp, 3, "not_caught_up"},
        {GenerationReason::kWatermarkDiffers, 3, "watermark_differs"},
        {GenerationReason::kBaseNotClosed, 4, "base_not_closed"},
        {GenerationReason::kBaseNotSeparated, 4, "base_not_separated"},
        {GenerationReason::kScanFailed, 5, "scan_failed"},
        {GenerationReason::kActiveNotObserved, 6, "active_not_observed"},
        {GenerationReason::kCandidateMismatch, 6, "candidate_mismatch"},
        {GenerationReason::kBuildingNotAboveActive, 6, "building_not_above_active"},
        {GenerationReason::kHistoryIncomplete, 7, "history_incomplete"},
    };
}

inline const char *reasonCode(GenerationReason eReason) {
    for (const GenerationReasonInfo &info : reasonTable()) {
        if (info.m_eReason == eReason) {
            return info.m_szCode;
        }
    }
    return "unknown";
}

/** @brief 一次判定的完整回执。成功结论只在函数末尾产生。 */
struct FinishDecision {
    FinishVerdict m_eVerdict = FinishVerdict::kRejected;
    GenerationReason m_eReason = GenerationReason::kOk;
    /** 重算得到的规范历史摘要（纯 S1 编码，非生产格式）。 */
    std::string m_strRecomputedHistorySha256;
    size_t m_nFactsRead = 0;
    size_t m_nRevisionsRead = 0;
    size_t m_nEdgesRead = 0;
    /** 恒为 false：自报摘要/自报完整性从不参与放行。 */
    bool m_bUsedSelfDeclared = false;
    /** 诊断：首个不一致位置。 */
    std::string m_strMismatchDetail;
};

/** @brief prepare 的独立回执（字段刻意与 finish 不同，防止混用）。 */
struct PrepareDecision {
    PrepareVerdict m_eVerdict = PrepareVerdict::kRejected;
    GenerationReason m_eReason = GenerationReason::kOk;
    /** prepare 不读历史、不给摘要：这里刻意不设摘要字段。 */
    std::string m_strMismatchDetail;
};

// ---------------------------------------------------------------------------
// 内部：只返回阻断，不含通过结论
// ---------------------------------------------------------------------------

namespace detail {

/**
 * @brief 内部阻断；`m_bBlocked == false` 仅表示"本步没有阻断"，
 * **不表示整体通过**——整体通过只能在公开入口末尾产生。
 */
struct Blocker {
    bool m_bBlocked = false;
    GenerationReason m_eReason = GenerationReason::kOk;
    std::string m_strDetail;
};

inline Blocker block(GenerationReason eReason, std::string strDetail = std::string()) {
    Blocker blocker;
    blocker.m_bBlocked = true;
    blocker.m_eReason = eReason;
    blocker.m_strDetail = std::move(strDetail);
    return blocker;
}

inline Blocker pass() { return Blocker(); }

inline void appendField(std::string &strOut, char cType, const std::string &strValue) {
    strOut.push_back(cType);
    strOut.append(std::to_string(strValue.size()));
    strOut.push_back(':');
    strOut.append(strValue);
    strOut.push_back(';');
}
inline void appendField(std::string &strOut, char cType, uint64_t u64Value) {
    appendField(strOut, cType, std::to_string(u64Value));
}

inline bool revisionLess(const RevisionEvent &a, const RevisionEvent &b) {
    if (a.m_u64BusinessSeq != b.m_u64BusinessSeq) {
        return a.m_u64BusinessSeq < b.m_u64BusinessSeq;
    }
    return a.m_strRecordId < b.m_strRecordId;
}
inline bool edgeLess(const EdgeVisibility &a, const EdgeVisibility &b) {
    return a.m_strRelationId < b.m_strRelationId;
}

/**
 * @brief 纯 S1 历史编码与摘要（长度前缀 + 类型标签，**非生产格式**）。
 *
 * 返回 `Blocker`：`kScanFailed` 表示**没读尽**（不是"结构坏"）；`kBaseNotClosed`
 * 表示**读尽了但结构坏/不闭合**。这个区分是保守处理的落点。
 */
inline Blocker encodeHistory(const HistorySlice &slice, std::string &strShaOut,
                             size_t &nRevisionsOut) {
    strShaOut.clear();
    nRevisionsOut = 0;
    if (!pageUsable(slice.m_eOutcome)) {
        return block(GenerationReason::kScanFailed, "history_not_exhausted");
    }
    std::vector<std::size_t> vFactOrder(slice.m_vFacts.size());
    for (std::size_t i = 0; i < vFactOrder.size(); ++i) {
        vFactOrder[i] = i;
    }
    std::stable_sort(vFactOrder.begin(), vFactOrder.end(),
                     [&slice](std::size_t a, std::size_t b) {
                         return slice.m_vFacts[a].m_strFactKey < slice.m_vFacts[b].m_strFactKey;
                     });
    for (std::size_t i = 1; i < vFactOrder.size(); ++i) {
        if (slice.m_vFacts[vFactOrder[i - 1]].m_strFactKey ==
            slice.m_vFacts[vFactOrder[i]].m_strFactKey) {
            return block(GenerationReason::kBaseNotClosed, "duplicate_fact_key");
        }
    }
    std::string strEncoded;
    for (const std::size_t nFactIndex : vFactOrder) {
        const FactHistory &fact = slice.m_vFacts[nFactIndex];
        if (fact.m_strFactKey.empty()) {
            return block(GenerationReason::kBaseNotClosed, "fact_key_empty");
        }
        if (fact.m_vRevisions.empty()) {
            return block(GenerationReason::kBaseNotClosed,
                         "revisions_missing:" + fact.m_strFactKey);
        }
        std::vector<std::size_t> vOrder(fact.m_vRevisions.size());
        for (std::size_t i = 0; i < vOrder.size(); ++i) {
            vOrder[i] = i;
        }
        std::stable_sort(vOrder.begin(), vOrder.end(),
                         [&fact](std::size_t a, std::size_t b) {
                             return revisionLess(fact.m_vRevisions[a], fact.m_vRevisions[b]);
                         });
        appendField(strEncoded, 'F', fact.m_strFactKey);
        std::string strActive;
        size_t nActive = 0;
        for (std::size_t i = 0; i < vOrder.size(); ++i) {
            const RevisionEvent &rev = fact.m_vRevisions[vOrder[i]];
            if (rev.m_strRecordId.empty()) {
                return block(GenerationReason::kBaseNotClosed,
                             "record_id_empty:" + fact.m_strFactKey);
            }
            if (i > 0 && fact.m_vRevisions[vOrder[i - 1]].m_strRecordId == rev.m_strRecordId) {
                return block(GenerationReason::kBaseNotClosed,
                             "duplicate_record_id:" + fact.m_strFactKey);
            }
            if (sp::sha256Hex(rev.m_strCanonicalBody) != rev.m_strRecordSha256) {
                return block(GenerationReason::kBaseNotClosed,
                             "revision_sha_mismatch:" + fact.m_strFactKey);
            }
            ++nRevisionsOut;
            if (rev.m_u64ValidToSeq == 0) {
                ++nActive;
                strActive = rev.m_strRecordSha256;
            }
            appendField(strEncoded, 'R', rev.m_strRecordId);
            appendField(strEncoded, 'S', rev.m_strRecordSha256);
            appendField(strEncoded, 'b', rev.m_u64BusinessSeq);
            appendField(strEncoded, 't', rev.m_u64ValidToSeq);
        }
        if (nActive != 1) {
            return block(GenerationReason::kBaseNotClosed,
                         "revision_not_closed:" + fact.m_strFactKey);
        }
        if (!fact.m_strActiveRecordSha256.empty() &&
            fact.m_strActiveRecordSha256 != strActive) {
            return block(GenerationReason::kBaseNotClosed,
                         "active_revision_mismatch:" + fact.m_strFactKey);
        }
        appendField(strEncoded, 'A', strActive);
    }

    std::vector<std::size_t> vEdgeOrder(slice.m_vEdges.size());
    for (std::size_t i = 0; i < vEdgeOrder.size(); ++i) {
        vEdgeOrder[i] = i;
    }
    std::stable_sort(vEdgeOrder.begin(), vEdgeOrder.end(),
                     [&slice](std::size_t a, std::size_t b) {
                         return edgeLess(slice.m_vEdges[a], slice.m_vEdges[b]);
                     });
    for (std::size_t i = 1; i < vEdgeOrder.size(); ++i) {
        if (slice.m_vEdges[vEdgeOrder[i - 1]].m_strRelationId ==
            slice.m_vEdges[vEdgeOrder[i]].m_strRelationId) {
            return block(GenerationReason::kBaseNotClosed, "duplicate_relation_id");
        }
    }
    for (const std::size_t nEdgeIndex : vEdgeOrder) {
        const EdgeVisibility &edge = slice.m_vEdges[nEdgeIndex];
        if (edge.m_strRelationId.empty()) {
            return block(GenerationReason::kBaseNotClosed, "relation_id_empty");
        }
        if (edge.m_bTerminated && edge.m_u64ValidToSeq <= edge.m_u64ValidFromSeq) {
            return block(GenerationReason::kBaseNotClosed,
                         "edge_interval_invalid:" + edge.m_strRelationId);
        }
        appendField(strEncoded, 'E', edge.m_strRelationId);
        appendField(strEncoded, 'f', edge.m_u64ValidFromSeq);
        appendField(strEncoded, 't',
                    edge.m_bTerminated ? edge.m_u64ValidToSeq : static_cast<uint64_t>(0));
    }
    strShaOut = sp::sha256Hex(strEncoded);
    return pass();
}

/** @brief 预检：持久承诺字段合法（schema/项目/代号/承诺类型）。 */
inline Blocker checkMetaContract(const GenerationMeta &meta, const std::string &strProject,
                                 const GenerationPointer &buildingPointer) {
    if (!pageUsable(meta.m_eOutcome)) {
        return block(GenerationReason::kRecordUnavailable, "meta_not_exhausted");
    }
    if (!meta.m_id.present()) {
        return block(GenerationReason::kRecordMalformed, "generation_id_unobserved");
    }
    if (meta.m_u64SchemaVersion != kSupportedSchemaVersion) {
        return block(GenerationReason::kRecordMalformed, "schema_version_unsupported");
    }
    if (meta.m_strProjectId != strProject) {
        return block(GenerationReason::kRecordMalformed, "project_mismatch");
    }
    // - 候选身份必须与 building 指针精确相同（项目/代已在上面各自核过）。
    if (!(meta.m_id.m_eState == buildingPointer.m_eState &&
          meta.m_id.m_u64Generation == buildingPointer.m_u64Generation)) {
        return block(GenerationReason::kCandidateMismatch, "meta_id_ne_building_pointer");
    }
    if (meta.m_eState != GenerationState::kBuilding) {
        return block(GenerationReason::kCandidateMismatch, "candidate_state_not_building");
    }
    return pass();
}

/** @brief 预检：固定 base 水位必须是明确观测到的值。 */
inline Blocker checkBaseWatermark(const GenerationMeta &meta) {
    if (!meta.m_baseCursor.present()) {
        return block(GenerationReason::kNotCaughtUp, "base_cursor_unobserved");
    }
    return pass();
}

/** @brief 预检：追平水位必须与固定 base 相同，否则本切片 fail closed。 */
inline Blocker checkWatermark(const GenerationMeta &meta, const StreamHead &head) {
    if (!pageUsable(head.m_eOutcome)) {
        return block(GenerationReason::kScanFailed, "stream_head_not_exhausted");
    }
    if (!head.m_eventOrd.present()) {
        return block(GenerationReason::kNotCaughtUp, "stream_head_unobserved");
    }
    if (!meta.m_committedEventOrd.present()) {
        return block(GenerationReason::kNotCaughtUp, "committed_event_ord_unobserved");
    }
    if (meta.m_committedEventOrd.m_u64Value != head.m_eventOrd.m_u64Value) {
        return block(GenerationReason::kNotCaughtUp, "committed_ne_head");
    }
    // - 固定 base 与追平水位不同：需要重放语义，本切片不实现 → fail closed。
    if (meta.m_baseCursor.m_u64Value != head.m_eventOrd.m_u64Value) {
        return block(GenerationReason::kWatermarkDiffers, "base_ne_head_no_replay");
    }
    return pass();
}

/** @brief 预检：base commitment 必须独立持久、非空、来源分离、类型可证。 */
inline Blocker checkCommitment(const GenerationMeta &meta) {
    if (!meta.m_bHasBaseCommitment || meta.m_strBaseCommitmentSha256.empty()) {
        return block(GenerationReason::kBaseNotClosed, "base_commitment_missing");
    }
    if (!meta.m_bCommitmentSourceSeparate) {
        return block(GenerationReason::kBaseNotSeparated, "commitment_not_separated");
    }
    if (meta.m_eCommitmentKind != CommitmentKind::kCommitmentReplay) {
        return block(GenerationReason::kBaseNotClosed, "commitment_kind_unsupported");
    }
    return pass();
}

/** @brief 预检：active 指针必须明确观测到且非 0。 */
inline Blocker checkActive(const ActivePointerObservation &active) {
    if (!pageUsable(active.m_eOutcome)) {
        return block(GenerationReason::kRecordUnavailable, "active_not_exhausted");
    }
    if (!active.m_pointer.present()) {
        return block(GenerationReason::kActiveNotObserved, "active_unobserved");
    }
    return pass();
}

/** @brief 对照候选历史与同水位规范历史；漏掉整条事实/边也拒绝。 */
inline Blocker compareHistory(const HistorySlice &canonical, const HistorySlice &candidate) {
    if (!pageUsable(canonical.m_eOutcome)) {
        return block(GenerationReason::kScanFailed, "canonical_not_exhausted");
    }
    if (!pageUsable(candidate.m_eOutcome)) {
        return block(GenerationReason::kScanFailed, "candidate_not_exhausted");
    }
    std::vector<std::string> vCanonKeys;
    for (const FactHistory &fact : canonical.m_vFacts) {
        vCanonKeys.push_back(fact.m_strFactKey);
    }
    std::sort(vCanonKeys.begin(), vCanonKeys.end());
    std::vector<std::string> vCandKeys;
    for (const FactHistory &fact : candidate.m_vFacts) {
        vCandKeys.push_back(fact.m_strFactKey);
    }
    std::sort(vCandKeys.begin(), vCandKeys.end());
    if (vCanonKeys != vCandKeys) {
        return block(GenerationReason::kHistoryIncomplete, "candidate_fact_set_mismatch");
    }
    for (const FactHistory &canonFact : canonical.m_vFacts) {
        const FactHistory *pCand = nullptr;
        for (const FactHistory &candFact : candidate.m_vFacts) {
            if (candFact.m_strFactKey == canonFact.m_strFactKey) {
                pCand = &candFact;
                break;
            }
        }
        if (pCand == nullptr) {
            return block(GenerationReason::kHistoryIncomplete,
                         "candidate_fact_missing:" + canonFact.m_strFactKey);
        }
        std::vector<RevisionEvent> vBase = canonFact.m_vRevisions;
        std::vector<RevisionEvent> vCand = pCand->m_vRevisions;
        std::sort(vBase.begin(), vBase.end(), revisionLess);
        std::sort(vCand.begin(), vCand.end(), revisionLess);
        if (vBase.size() != vCand.size()) {
            return block(GenerationReason::kHistoryIncomplete,
                         "candidate_revision_count_mismatch:" + canonFact.m_strFactKey);
        }
        for (std::size_t i = 0; i < vBase.size(); ++i) {
            if (vBase[i].m_strRecordId != vCand[i].m_strRecordId ||
                vBase[i].m_strRecordSha256 != vCand[i].m_strRecordSha256 ||
                vBase[i].m_u64BusinessSeq != vCand[i].m_u64BusinessSeq ||
                vBase[i].m_u64ValidToSeq != vCand[i].m_u64ValidToSeq) {
                return block(GenerationReason::kHistoryIncomplete,
                             "candidate_revision_mismatch:" + canonFact.m_strFactKey);
            }
        }
    }
    std::vector<EdgeVisibility> vBaseEdges = canonical.m_vEdges;
    std::vector<EdgeVisibility> vCandEdges = candidate.m_vEdges;
    std::sort(vBaseEdges.begin(), vBaseEdges.end(), edgeLess);
    std::sort(vCandEdges.begin(), vCandEdges.end(), edgeLess);
    if (vBaseEdges.size() != vCandEdges.size()) {
        return block(GenerationReason::kHistoryIncomplete, "candidate_edge_set_mismatch");
    }
    for (std::size_t i = 0; i < vBaseEdges.size(); ++i) {
        if (vBaseEdges[i].m_strRelationId != vCandEdges[i].m_strRelationId ||
            vBaseEdges[i].m_u64ValidFromSeq != vCandEdges[i].m_u64ValidFromSeq ||
            vBaseEdges[i].m_u64ValidToSeq != vCandEdges[i].m_u64ValidToSeq ||
            vBaseEdges[i].m_bTerminated != vCandEdges[i].m_bTerminated) {
            return block(GenerationReason::kHistoryIncomplete,
                         "candidate_edge_mismatch:" + vBaseEdges[i].m_strRelationId);
        }
    }
    return pass();
}

}  // namespace detail

// ---------------------------------------------------------------------------
// 唯一公开入口：接受 reader，各调用一次 openSnapshot
// ---------------------------------------------------------------------------

/**
 * @brief finish 判定：在**本次持有的视图**内自行读取并判定。
 *
 * 成功结论只在函数末尾产生；任何一步阻断都返回 `kRejected` + 精确原因。
 * `u64CandidateGeneration` 是调用方指定的候选代号（来自 building 指针的期望，
 * 仍须与视图内观测到的 building 指针与元数据逐个一致）。
 */
inline FinishDecision judgeFinish(IGenerationReader &reader, const std::string &strProject,
                                  uint64_t u64CandidateGeneration) {
    FinishDecision decision;
    std::unique_ptr<IGenerationReadView> upView = reader.openSnapshot();
    if (!upView) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = GenerationReason::kReaderUnavailable;
        decision.m_strMismatchDetail = "open_snapshot_failed";
        return decision;
    }
    IGenerationReadView &view = *upView;

    // 1) 元数据（同一视图内读取）。
    const GenerationMeta meta = view.readMeta(u64CandidateGeneration);
    if (!pageUsable(meta.m_eOutcome)) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = GenerationReason::kRecordUnavailable;
        decision.m_strMismatchDetail = "meta_not_exhausted";
        return decision;
    }

    // 2) building 指针：必须**明确观测到存在**；未证不等于不存在。
    const ActivePointerObservation building = view.readBuildingPointer();
    if (!pageUsable(building.m_eOutcome)) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = GenerationReason::kRecordUnavailable;
        decision.m_strMismatchDetail = "building_pointer_not_exhausted";
        return decision;
    }
    if (building.m_pointer.m_eState == ObservationState::kUnknown) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = GenerationReason::kBuildingUnknown;
        return decision;
    }
    if (building.m_pointer.absent()) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = GenerationReason::kBuildingNotPending;
        return decision;
    }
    if (!building.m_pointer.present() ||
        building.m_pointer.m_u64Generation != u64CandidateGeneration) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = GenerationReason::kCandidateMismatch;
        decision.m_strMismatchDetail = "building_pointer_ne_candidate";
        return decision;
    }

    // 3) 持久契约字段 + 候选身份（项目/代/状态）。
    if (const detail::Blocker blocker =
            detail::checkMetaContract(meta, strProject, building.m_pointer);
        blocker.m_bBlocked) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = blocker.m_eReason;
        decision.m_strMismatchDetail = blocker.m_strDetail;
        return decision;
    }

    // 4) 固定 base 水位与追平水位。
    if (const detail::Blocker blocker = detail::checkBaseWatermark(meta); blocker.m_bBlocked) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = blocker.m_eReason;
        decision.m_strMismatchDetail = blocker.m_strDetail;
        return decision;
    }
    const StreamHead head = view.readStreamHead();
    if (const detail::Blocker blocker = detail::checkWatermark(meta, head); blocker.m_bBlocked) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = blocker.m_eReason;
        decision.m_strMismatchDetail = blocker.m_strDetail;
        return decision;
    }

    // 5) base commitment：独立、非空、来源分离、类型可证。
    if (const detail::Blocker blocker = detail::checkCommitment(meta); blocker.m_bBlocked) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = blocker.m_eReason;
        decision.m_strMismatchDetail = blocker.m_strDetail;
        return decision;
    }

    // 6) 同水位规范历史（独立读取）→ 重算并与 commitment 比对。
    const HistorySlice canonical =
        view.readCanonicalHistory(meta.m_baseCursor.m_u64Value);
    std::string strCanonicalSha;
    size_t nRevisions = 0;
    if (const detail::Blocker blocker =
            detail::encodeHistory(canonical, strCanonicalSha, nRevisions);
        blocker.m_bBlocked) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = blocker.m_eReason;
        decision.m_strMismatchDetail = "canonical:" + blocker.m_strDetail;
        return decision;
    }
    decision.m_strRecomputedHistorySha256 = strCanonicalSha;
    decision.m_nFactsRead = canonical.m_vFacts.size();
    decision.m_nRevisionsRead = nRevisions;
    decision.m_nEdgesRead = canonical.m_vEdges.size();
    if (strCanonicalSha != meta.m_strBaseCommitmentSha256) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = GenerationReason::kBaseNotClosed;
        decision.m_strMismatchDetail = "commitment_ne_recomputed";
        return decision;
    }

    // 7) active 指针（同一视图）。
    const ActivePointerObservation active = view.readActivePointer();
    if (const detail::Blocker blocker = detail::checkActive(active); blocker.m_bBlocked) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = blocker.m_eReason;
        decision.m_strMismatchDetail = blocker.m_strDetail;
        return decision;
    }
    if (meta.m_id.m_u64Generation <= active.m_pointer.m_u64Generation) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = GenerationReason::kBuildingNotAboveActive;
        return decision;
    }

    // 8) 候选历史（同一视图、独立于规范历史）→ 逐条对照。
    const HistorySlice candidate = view.readCandidateHistory(u64CandidateGeneration);
    if (const detail::Blocker blocker = detail::compareHistory(canonical, candidate);
        blocker.m_bBlocked) {
        decision.m_eVerdict = FinishVerdict::kRejected;
        decision.m_eReason = blocker.m_eReason;
        decision.m_strMismatchDetail = blocker.m_strDetail;
        return decision;
    }

    // - 只有到这里才产生通过结论。
    decision.m_eVerdict = FinishVerdict::kPreconditionsHold;
    decision.m_eReason = GenerationReason::kOk;
    decision.m_bUsedSelfDeclared = false;
    return decision;
}

/**
 * @brief prepare 判定：能否开始建新代。
 *
 * 独立结果类型 `PrepareDecision`；判据与 finish 不同：只要求 building **明确不存在**
 * （未证不等于不存在）、active 明确观测且非 0、新代严格大于 active。
 * 通过**不表示**可以切代。
 */
inline PrepareDecision judgePrepare(IGenerationReader &reader, const std::string &strProject,
                                    uint64_t u64NewGeneration) {
    PrepareDecision decision;
    std::unique_ptr<IGenerationReadView> upView = reader.openSnapshot();
    if (!upView) {
        decision.m_eVerdict = PrepareVerdict::kRejected;
        decision.m_eReason = GenerationReason::kReaderUnavailable;
        decision.m_strMismatchDetail = "open_snapshot_failed";
        return decision;
    }
    IGenerationReadView &view = *upView;

    const GenerationMeta meta = view.readMeta(u64NewGeneration);
    if (!pageUsable(meta.m_eOutcome)) {
        decision.m_eVerdict = PrepareVerdict::kRejected;
        decision.m_eReason = GenerationReason::kRecordUnavailable;
        decision.m_strMismatchDetail = "meta_not_exhausted";
        return decision;
    }
    if (!meta.m_id.present()) {
        decision.m_eVerdict = PrepareVerdict::kRejected;
        decision.m_eReason = GenerationReason::kRecordMalformed;
        decision.m_strMismatchDetail = "generation_id_unobserved";
        return decision;
    }
    if (meta.m_u64SchemaVersion != kSupportedSchemaVersion) {
        decision.m_eVerdict = PrepareVerdict::kRejected;
        decision.m_eReason = GenerationReason::kRecordMalformed;
        decision.m_strMismatchDetail = "schema_version_unsupported";
        return decision;
    }
    if (meta.m_strProjectId != strProject) {
        decision.m_eVerdict = PrepareVerdict::kRejected;
        decision.m_eReason = GenerationReason::kRecordMalformed;
        decision.m_strMismatchDetail = "project_mismatch";
        return decision;
    }
    if (meta.m_id.m_u64Generation != u64NewGeneration) {
        decision.m_eVerdict = PrepareVerdict::kRejected;
        decision.m_eReason = GenerationReason::kCandidateMismatch;
        decision.m_strMismatchDetail = "meta_id_ne_requested";
        return decision;
    }

    // - building 必须**明确不存在**：未观测/未证都不能放行。
    const ActivePointerObservation building = view.readBuildingPointer();
    if (!pageUsable(building.m_eOutcome)) {
        decision.m_eVerdict = PrepareVerdict::kRejected;
        decision.m_eReason = GenerationReason::kRecordUnavailable;
        decision.m_strMismatchDetail = "builder_pointer_not_exhausted";
        return decision;
    }
    if (building.m_pointer.m_eState == ObservationState::kUnknown) {
        decision.m_eVerdict = PrepareVerdict::kRejected;
        decision.m_eReason = GenerationReason::kBuildingUnknown;
        decision.m_strMismatchDetail = "building_presence_unproven";
        return decision;
    }
    if (!building.m_pointer.absent()) {
        decision.m_eVerdict = PrepareVerdict::kRejected;
        decision.m_eReason = GenerationReason::kBuildingNotCleared;
        return decision;
    }

    const ActivePointerObservation active = view.readActivePointer();
    if (const detail::Blocker blocker = detail::checkActive(active); blocker.m_bBlocked) {
        decision.m_eVerdict = PrepareVerdict::kRejected;
        decision.m_eReason = blocker.m_eReason;
        decision.m_strMismatchDetail = blocker.m_strDetail;
        return decision;
    }
    if (meta.m_id.m_u64Generation <= active.m_pointer.m_u64Generation) {
        decision.m_eVerdict = PrepareVerdict::kRejected;
        decision.m_eReason = GenerationReason::kBuildingNotAboveActive;
        return decision;
    }

    // - 只有到这里才产生通过结论；prepare 不读历史、不给摘要。
    decision.m_eVerdict = PrepareVerdict::kMayStartBuilding;
    decision.m_eReason = GenerationReason::kOk;
    return decision;
}

}  // namespace sp::engine::lineage_generation
