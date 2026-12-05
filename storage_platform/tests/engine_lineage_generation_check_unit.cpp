/**
 * @file engine_lineage_generation_check_unit.cpp
 * @brief `include/engine/lineage_generation.h` 的纯本地单测（S1 只读判据）。
 *
 * 纯值：不启 Raft、不读写文件、不联网、不读时钟。
 *
 * 每个用例都通过**可替换的假 reader** 驱动公开入口，因此可以断言：
 *   - `openSnapshot()` 恰被调用一次（同一次判定只看一个视图）；
 *   - 所有必需读取都发生在那**同一个 view 实例**上（用实例标记核对）；
 *   - 没有"先拿元数据-only 通过、再叠加错误"的通路。
 */

#include <algorithm>
#include <iostream>
#include <string>
#include <type_traits>
#include <vector>

#include "engine/lineage_generation.h"

namespace lg = sp::engine::lineage_generation;

namespace {

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bCondition, const std::string &strWhat) {
    ++g_nChecks;
    if (!bCondition) {
        ++g_nFailures;
        std::cout << "FAIL[lineage_generation]: " << strWhat << "\n";
    }
}

const std::string kProject = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

// ---------------------------------------------------------------------------
// 假 view：记录每一次读取发生在哪个实例上
// ---------------------------------------------------------------------------

/** @brief 被读取的动作记录，用于证明"同一视图"。 */
struct CallLog {
    std::vector<int> m_vViewIds;
    std::vector<std::string> m_vOps;
    int m_nOpenCount = 0;

    void record(int nViewId, const std::string &strOp) {
        m_vViewIds.push_back(nViewId);
        m_vOps.push_back(strOp);
    }
    bool allSameView() const {
        for (const int nId : m_vViewIds) {
            if (nId != m_vViewIds.front()) {
                return false;
            }
        }
        return !m_vViewIds.empty();
    }
    bool hasOp(const std::string &strOp) const {
        return std::find(m_vOps.begin(), m_vOps.end(), strOp) != m_vOps.end();
    }
};

lg::RevisionEvent makeRevision(uint64_t u64BusinessSeq, const std::string &strRecordId,
                               uint64_t u64ValidToSeq) {
    lg::RevisionEvent rev;
    rev.m_u64BusinessSeq = u64BusinessSeq;
    rev.m_strRecordId = strRecordId;
    rev.m_strCanonicalBody = "{\"record_id\":\"" + strRecordId + "\",\"seq\":" +
                             std::to_string(u64BusinessSeq) + "}";
    rev.m_strRecordSha256 = sp::sha256Hex(rev.m_strCanonicalBody);
    rev.m_u64ValidToSeq = u64ValidToSeq;
    return rev;
}

lg::FactHistory makeFact(const std::string &strKey) {
    lg::FactHistory fact;
    fact.m_strFactKey = strKey;
    fact.m_vRevisions.push_back(makeRevision(1, "rec-" + strKey, 0));
    fact.m_strActiveRecordSha256 = fact.m_vRevisions.front().m_strRecordSha256;
    return fact;
}

lg::EdgeVisibility makeClosedEdge(const std::string &strId, uint64_t u64From, uint64_t u64To) {
    lg::EdgeVisibility edge;
    edge.m_strRelationId = strId;
    edge.m_u64ValidFromSeq = u64From;
    edge.m_u64ValidToSeq = u64To;
    edge.m_bTerminated = true;
    return edge;
}

lg::HistorySlice makeHistory() {
    lg::HistorySlice slice;
    slice.m_eOutcome = lg::PageOutcome::kExhausted;
    slice.m_vFacts.push_back(makeFact("fact-a"));
    slice.m_vFacts.push_back(makeFact("fact-b"));
    slice.m_vEdges.push_back(makeClosedEdge("rel-1", 10, 20));
    return slice;
}

void appendField(std::string &strOut, char cType, const std::string &strValue) {
    strOut.push_back(cType);
    strOut.append(std::to_string(strValue.size()));
    strOut.push_back(':');
    strOut.append(strValue);
    strOut.push_back(';');
}
void appendField(std::string &strOut, char cType, uint64_t u64Value) {
    appendField(strOut, cType, std::to_string(u64Value));
}

/** @brief 按纯 S1 编码**独立手算**摘要（不复用被测实现，避免自证）。 */
std::string handSha(const lg::HistorySlice &slice) {
    std::vector<lg::FactHistory> vFacts = slice.m_vFacts;
    std::sort(vFacts.begin(), vFacts.end(),
              [](const lg::FactHistory &a, const lg::FactHistory &b) {
                  return a.m_strFactKey < b.m_strFactKey;
              });
    std::string strOut;
    for (const lg::FactHistory &fact : vFacts) {
        std::vector<lg::RevisionEvent> vRevisions = fact.m_vRevisions;
        std::sort(vRevisions.begin(), vRevisions.end(),
                  [](const lg::RevisionEvent &a, const lg::RevisionEvent &b) {
                      if (a.m_u64BusinessSeq != b.m_u64BusinessSeq) {
                          return a.m_u64BusinessSeq < b.m_u64BusinessSeq;
                      }
                      return a.m_strRecordId < b.m_strRecordId;
                  });
        appendField(strOut, 'F', fact.m_strFactKey);
        std::string strActive;
        for (const lg::RevisionEvent &rev : vRevisions) {
            if (rev.m_u64ValidToSeq == 0) {
                strActive = rev.m_strRecordSha256;
            }
            appendField(strOut, 'R', rev.m_strRecordId);
            appendField(strOut, 'S', rev.m_strRecordSha256);
            appendField(strOut, 'b', rev.m_u64BusinessSeq);
            appendField(strOut, 't', rev.m_u64ValidToSeq);
        }
        appendField(strOut, 'A', strActive);
    }
    std::vector<lg::EdgeVisibility> vEdges = slice.m_vEdges;
    std::sort(vEdges.begin(), vEdges.end(),
              [](const lg::EdgeVisibility &a, const lg::EdgeVisibility &b) {
                  return a.m_strRelationId < b.m_strRelationId;
              });
    for (const lg::EdgeVisibility &edge : vEdges) {
        appendField(strOut, 'E', edge.m_strRelationId);
        appendField(strOut, 'f', edge.m_u64ValidFromSeq);
        appendField(strOut, 't',
                    edge.m_bTerminated ? edge.m_u64ValidToSeq : static_cast<uint64_t>(0));
    }
    return sp::sha256Hex(strOut);
}

lg::GenerationPointer presentPtr(uint64_t u64Value) {
    lg::GenerationPointer pointer;
    pointer.m_eState = lg::ObservationState::kPresent;
    pointer.m_u64Generation = u64Value;
    return pointer;
}
lg::GenerationPointer absentPtr() {
    lg::GenerationPointer pointer;
    pointer.m_eState = lg::ObservationState::kAbsent;
    return pointer;
}
lg::GenerationPointer unknownPtr() { return lg::GenerationPointer(); }

lg::SeqPointer seqOf(uint64_t u64Value) {
    lg::SeqPointer seq;
    seq.m_eState = lg::ObservationState::kPresent;
    seq.m_u64Value = u64Value;
    return seq;
}
lg::SeqPointer unknownSeq() { return lg::SeqPointer(); }

/** @brief 可在用例里逐项改坏的可配置 view。 */
struct FakeConfig {
    lg::GenerationMeta m_meta;
    lg::StreamHead m_head;
    lg::ActivePointerObservation m_active;
    lg::ActivePointerObservation m_building;
    lg::HistorySlice m_canonical;
    lg::HistorySlice m_candidate;
};

/** @brief 全部通过的配置（watermark 固定 base=42，head=42）。 */
FakeConfig goodConfig() {
    FakeConfig config;
    config.m_meta.m_eOutcome = lg::PageOutcome::kExhausted;
    config.m_meta.m_eState = lg::GenerationState::kBuilding;
    config.m_meta.m_id = presentPtr(2);
    config.m_meta.m_strProjectId = kProject;
    config.m_meta.m_u64SchemaVersion = lg::kSupportedSchemaVersion;
    config.m_meta.m_baseCursor = seqOf(42);
    config.m_meta.m_committedEventOrd = seqOf(42);
    config.m_meta.m_bHasBaseCommitment = true;
    config.m_meta.m_strBaseCommitmentSha256 = handSha(makeHistory());
    config.m_meta.m_eCommitmentKind = lg::CommitmentKind::kCommitmentReplay;
    config.m_meta.m_bCommitmentSourceSeparate = true;

    config.m_head.m_eOutcome = lg::PageOutcome::kExhausted;
    config.m_head.m_eventOrd = seqOf(42);

    config.m_active.m_eOutcome = lg::PageOutcome::kExhausted;
    config.m_active.m_pointer = presentPtr(1);

    config.m_building.m_eOutcome = lg::PageOutcome::kExhausted;
    config.m_building.m_pointer = presentPtr(2);

    config.m_canonical = makeHistory();
    config.m_candidate = makeHistory();
    return config;
}

/** @brief 记录调用、可逐项配置的 view 实现。 */
class FakeView final : public lg::IGenerationReadView {
public:
    FakeView(int nViewId, FakeConfig config, CallLog *pLog)
        : m_nViewId(nViewId), m_config(std::move(config)), m_pLog(pLog) {}

    lg::GenerationMeta readMeta(uint64_t) override {
        m_pLog->record(m_nViewId, "meta");
        return m_config.m_meta;
    }
    lg::StreamHead readStreamHead() override {
        m_pLog->record(m_nViewId, "head");
        return m_config.m_head;
    }
    lg::ActivePointerObservation readActivePointer() override {
        m_pLog->record(m_nViewId, "active");
        return m_config.m_active;
    }
    lg::ActivePointerObservation readBuildingPointer() override {
        m_pLog->record(m_nViewId, "building");
        return m_config.m_building;
    }
    lg::HistorySlice readCanonicalHistory(uint64_t u64EventOrd) override {
        m_pLog->record(m_nViewId, "canonical:" + std::to_string(u64EventOrd));
        return m_config.m_canonical;
    }
    lg::HistorySlice readCandidateHistory(uint64_t) override {
        m_pLog->record(m_nViewId, "candidate");
        return m_config.m_candidate;
    }

private:
    int m_nViewId;
    FakeConfig m_config;
    CallLog *m_pLog;
};

/** @brief 可替换 reader：可配置为"没有快照"或"每次开新视图"。 */
class FakeReader final : public lg::IGenerationReader {
public:
    explicit FakeReader(FakeConfig config) : m_config(std::move(config)) {}
    std::unique_ptr<lg::IGenerationReadView> openSnapshot() override {
        ++m_log.m_nOpenCount;
        if (m_bNoSnapshot) {
            return nullptr;
        }
        // - 每次 open 都分配**新实例号**：若实现跨视图混读，allSameView() 会失败。
        return std::make_unique<FakeView>(m_log.m_nOpenCount, m_config, &m_log);
    }
    void setNoSnapshot() { m_bNoSnapshot = true; }
    const CallLog &log() const { return m_log; }

private:
    FakeConfig m_config;
    bool m_bNoSnapshot = false;
    CallLog m_log;
};

// ---- 1) 通过路径：同一视图、读数齐全 --------------------------------------

void testFinishHappyPathUsesSingleView() {
    FakeReader reader(goodConfig());
    const lg::FinishDecision decision = lg::judgeFinish(reader, kProject, 2);
    check(decision.m_eVerdict == lg::FinishVerdict::kPreconditionsHold, "finish 正控：通过");
    check(decision.m_eReason == lg::GenerationReason::kOk, "finish 正控：ok");
    check(!decision.m_bUsedSelfDeclared, "finish 正控：未用自报");

    // - 恰好开一次快照：同一次判定只看一个视图。
    check(reader.log().m_nOpenCount == 1, "finish 正控：openSnapshot 恰一次");
    // - 所有读取都在同一 view 实例上。
    check(reader.log().allSameView(), "finish 正控：所有读取同一视图");
    // - 必需读取都发生了（含同水位规范历史与候选历史）。
    check(reader.log().hasOp("meta"), "finish 正控：读了 meta");
    check(reader.log().hasOp("building"), "finish 正控：读了 building 指针");
    check(reader.log().hasOp("head"), "finish 正控：读了流头");
    check(reader.log().hasOp("canonical:42"), "finish 正控：按 base 水位读规范历史");
    check(reader.log().hasOp("active"), "finish 正控：读了 active 指针");
    check(reader.log().hasOp("candidate"), "finish 正控：读了候选历史");
}

void testPrepareHappyPathUsesSingleView() {
    FakeConfig config = goodConfig();
    config.m_building.m_pointer = absentPtr();
    config.m_meta.m_eState = lg::GenerationState::kBuilding;
    config.m_meta.m_id = presentPtr(2);
    FakeReader reader(config);
    const lg::PrepareDecision decision = lg::judgePrepare(reader, kProject, 2);
    check(decision.m_eVerdict == lg::PrepareVerdict::kMayStartBuilding, "prepare 正控：通过");
    check(reader.log().m_nOpenCount == 1, "prepare 正控：openSnapshot 恰一次");
    check(reader.log().allSameView(), "prepare 正控：所有读取同一视图");
    // - prepare 不读历史：不给摘要、不冒充 finish。
    check(!reader.log().hasOp("canonical:42"), "prepare：不读规范历史");
    check(!reader.log().hasOp("candidate"), "prepare：不读候选历史");
}

// ---- 2) reader 不可用 -----------------------------------------------------

void testReaderWithoutSnapshot() {
    FakeReader reader(goodConfig());
    reader.setNoSnapshot();
    const lg::FinishDecision finish = lg::judgeFinish(reader, kProject, 2);
    check(finish.m_eVerdict == lg::FinishVerdict::kRejected, "无快照：finish 拒绝");
    check(finish.m_eReason == lg::GenerationReason::kReaderUnavailable, "无快照：精确原因");
    const lg::PrepareDecision prepare = lg::judgePrepare(reader, kProject, 2);
    check(prepare.m_eVerdict == lg::PrepareVerdict::kRejected, "无快照：prepare 拒绝");
    check(prepare.m_eReason == lg::GenerationReason::kReaderUnavailable,
          "无快照：prepare 精确原因");
}

// ---- 3) 读取未读尽/未执行 -------------------------------------------------

void testPageOutcomes() {
    const lg::PageOutcome vBad[] = {lg::PageOutcome::kNotExecuted, lg::PageOutcome::kIncomplete,
                                    lg::PageOutcome::kFailed, lg::PageOutcome::kPartialRows};
    for (const lg::PageOutcome eBad : vBad) {
        FakeConfig config = goodConfig();
        config.m_meta.m_eOutcome = eBad;
        FakeReader reader(config);
        const lg::FinishDecision decision = lg::judgeFinish(reader, kProject, 2);
        check(decision.m_eVerdict == lg::FinishVerdict::kRejected, "元数据未读尽：拒绝");
        check(decision.m_eReason == lg::GenerationReason::kRecordUnavailable,
              "元数据未读尽：record_unavailable");
    }
    // - 流头未读尽 → 扫描失败。
    FakeConfig headBad = goodConfig();
    headBad.m_head.m_eOutcome = lg::PageOutcome::kIncomplete;
    FakeReader readerHead(headBad);
    check(lg::judgeFinish(readerHead, kProject, 2).m_eReason ==
              lg::GenerationReason::kScanFailed,
          "流头不完整：scan_failed");

    // - 规范历史未读尽 → 扫描失败（不是 base 失配）。
    FakeConfig canonBad = goodConfig();
    canonBad.m_canonical.m_eOutcome = lg::PageOutcome::kPartialRows;
    FakeReader readerCanon(canonBad);
    check(lg::judgeFinish(readerCanon, kProject, 2).m_eReason ==
              lg::GenerationReason::kScanFailed,
          "规范历史部分行：scan_failed");

    // - 候选历史未读尽 → 扫描失败。
    FakeConfig candBad = goodConfig();
    candBad.m_candidate.m_eOutcome = lg::PageOutcome::kFailed;
    FakeReader readerCand(candBad);
    check(lg::judgeFinish(readerCand, kProject, 2).m_eReason ==
              lg::GenerationReason::kScanFailed,
          "候选历史失败：scan_failed");
}

// ---- 4) 结构坏的完整基线 => base_not_closed -------------------------------

void testStructurallyBrokenButCompleteBaseline() {
    // - 读尽但含重复 fact_key：结构坏，判 base_not_closed（不是 scan_failed）。
    FakeConfig config = goodConfig();
    config.m_canonical.m_vFacts.push_back(makeFact("fact-a"));
    config.m_meta.m_strBaseCommitmentSha256 = handSha(makeHistory());
    FakeReader reader(config);
    const lg::FinishDecision decision = lg::judgeFinish(reader, kProject, 2);
    check(decision.m_eVerdict == lg::FinishVerdict::kRejected, "结构坏基线：拒绝");
    check(decision.m_eReason == lg::GenerationReason::kBaseNotClosed,
          "结构坏基线：base_not_closed（非 scan_failed）");
    check(decision.m_strMismatchDetail.find("duplicate_fact_key") != std::string::npos,
          "结构坏基线：位置明确");
}

// ---- 5) base commitment 相关 ----------------------------------------------

void testCommitmentVariants() {
    FakeConfig missing = goodConfig();
    missing.m_meta.m_bHasBaseCommitment = false;
    FakeReader r1(missing);
    check(lg::judgeFinish(r1, kProject, 2).m_eReason == lg::GenerationReason::kBaseNotClosed,
          "缺 commitment：base_not_closed");

    FakeConfig notSeparate = goodConfig();
    notSeparate.m_meta.m_bCommitmentSourceSeparate = false;
    FakeReader r2(notSeparate);
    check(lg::judgeFinish(r2, kProject, 2).m_eReason == lg::GenerationReason::kBaseNotSeparated,
          "来源不分离：base_not_separated");

    FakeConfig badKind = goodConfig();
    badKind.m_meta.m_eCommitmentKind = lg::CommitmentKind::kUnknown;
    FakeReader r3(badKind);
    check(lg::judgeFinish(r3, kProject, 2).m_eReason == lg::GenerationReason::kBaseNotClosed,
          "承诺类型不支持：base_not_closed");

    FakeConfig mismatch = goodConfig();
    mismatch.m_meta.m_strBaseCommitmentSha256 = std::string(64, 'a');
    FakeReader r4(mismatch);
    check(lg::judgeFinish(r4, kProject, 2).m_eReason == lg::GenerationReason::kBaseNotClosed,
          "commitment 不匹配：base_not_closed");
}

// ---- 6) 水位：固定 base 与追平水位 ---------------------------------------

void testWatermarkDiffersFailsClosed() {
    // - head(43) != base(42)：需要 replay，本切片不实现 → fail closed。
    FakeConfig config = goodConfig();
    config.m_head.m_eventOrd = seqOf(43);
    config.m_meta.m_committedEventOrd = seqOf(43);
    FakeReader reader(config);
    const lg::FinishDecision decision = lg::judgeFinish(reader, kProject, 2);
    check(decision.m_eVerdict == lg::FinishVerdict::kRejected, "水位不同：拒绝");
    check(decision.m_eReason == lg::GenerationReason::kWatermarkDiffers,
          "水位不同：watermark_differs（fail closed，不实现 replay）");
    // - 既不读候选历史，也不拿固定 base 去比追平候选。
    check(!reader.log().hasOp("candidate"), "水位不同：不拿 base 比追平候选");
}

void testNotCaughtUpVariants() {
    FakeConfig headUnknown = goodConfig();
    headUnknown.m_head.m_eventOrd = unknownSeq();
    FakeReader r1(headUnknown);
    check(lg::judgeFinish(r1, kProject, 2).m_eReason == lg::GenerationReason::kNotCaughtUp,
          "流头未观测：not_caught_up");

    FakeConfig committedMissing = goodConfig();
    committedMissing.m_meta.m_committedEventOrd = unknownSeq();
    FakeReader r2(committedMissing);
    check(lg::judgeFinish(r2, kProject, 2).m_eReason == lg::GenerationReason::kNotCaughtUp,
          "已提交水位未观测：not_caught_up");

    FakeConfig committedBehind = goodConfig();
    committedBehind.m_meta.m_committedEventOrd = seqOf(41);
    FakeReader r3(committedBehind);
    check(lg::judgeFinish(r3, kProject, 2).m_eReason == lg::GenerationReason::kNotCaughtUp,
          "已提交水位落后：not_caught_up");

    FakeConfig baseMissing = goodConfig();
    baseMissing.m_meta.m_baseCursor = unknownSeq();
    FakeReader r4(baseMissing);
    check(lg::judgeFinish(r4, kProject, 2).m_eReason == lg::GenerationReason::kNotCaughtUp,
          "固定 base 未观测：not_caught_up（不默认 0）");
}

// ---- 7) 持久契约字段与候选身份 -------------------------------------------

void testContractFields() {
    FakeConfig badSchema = goodConfig();
    badSchema.m_meta.m_u64SchemaVersion = 99;
    FakeReader r1(badSchema);
    check(lg::judgeFinish(r1, kProject, 2).m_eReason == lg::GenerationReason::kRecordMalformed,
          "schema 不支持：record_malformed");

    FakeConfig badProject = goodConfig();
    badProject.m_meta.m_strProjectId = std::string(32, 'b');
    FakeReader r2(badProject);
    check(lg::judgeFinish(r2, kProject, 2).m_eReason == lg::GenerationReason::kRecordMalformed,
          "项目不符：record_malformed");

    FakeConfig notBuilding = goodConfig();
    notBuilding.m_meta.m_eState = lg::GenerationState::kActive;
    FakeReader r3(notBuilding);
    check(lg::judgeFinish(r3, kProject, 2).m_eReason == lg::GenerationReason::kCandidateMismatch,
          "候选状态非 BUILDING：candidate_mismatch");

    // - meta 代号与 building 指针不同：candidate_mismatch。
    FakeConfig idMismatch = goodConfig();
    idMismatch.m_meta.m_id = presentPtr(3);
    FakeReader r4(idMismatch);
    check(lg::judgeFinish(r4, kProject, 2).m_eReason == lg::GenerationReason::kCandidateMismatch,
          "候选代号与指针不符：candidate_mismatch");

    // - 请求的候选代号与 building 指针不符。
    FakeReader r5(goodConfig());
    check(lg::judgeFinish(r5, kProject, 7).m_eReason == lg::GenerationReason::kCandidateMismatch,
          "请求代号与指针不符：candidate_mismatch");
}

// ---- 8) building / active 观测三态 ---------------------------------------

void testBuildingObservationStates() {
    FakeConfig unknown = goodConfig();
    unknown.m_building.m_pointer = unknownPtr();
    FakeReader r1(unknown);
    check(lg::judgeFinish(r1, kProject, 2).m_eReason == lg::GenerationReason::kBuildingUnknown,
          "finish：building 未证不得当不存在");

    FakeConfig absent = goodConfig();
    absent.m_building.m_pointer = absentPtr();
    FakeReader r2(absent);
    check(lg::judgeFinish(r2, kProject, 2).m_eReason ==
              lg::GenerationReason::kBuildingNotPending,
          "finish：building 明确不存在");
}

void testPrepareRejectsUnknownBuilding() {
    // - 关键回归：building 未观测时 prepare **不得**假通过。
    FakeConfig unknown = goodConfig();
    unknown.m_building.m_pointer = unknownPtr();
    FakeReader reader(unknown);
    const lg::PrepareDecision decision = lg::judgePrepare(reader, kProject, 2);
    check(decision.m_eVerdict == lg::PrepareVerdict::kRejected, "prepare：building 未证即拒绝");
    check(decision.m_eReason == lg::GenerationReason::kBuildingUnknown,
          "prepare：building 未证 -> building_unknown");

    FakeConfig present = goodConfig();
    present.m_building.m_pointer = presentPtr(2);
    FakeReader readerPresent(present);
    check(lg::judgePrepare(readerPresent, kProject, 2).m_eReason ==
              lg::GenerationReason::kBuildingNotCleared,
          "prepare：building 已存在 -> building_not_cleared");
}

void testActiveStates() {
    FakeConfig unknown = goodConfig();
    unknown.m_active.m_pointer = unknownPtr();
    FakeReader r1(unknown);
    check(lg::judgeFinish(r1, kProject, 2).m_eReason ==
              lg::GenerationReason::kActiveNotObserved,
          "active 未观测：active_not_observed");

    FakeConfig zero = goodConfig();
    zero.m_active.m_pointer = presentPtr(0);
    FakeReader r2(zero);
    check(lg::judgeFinish(r2, kProject, 2).m_eReason ==
              lg::GenerationReason::kActiveNotObserved,
          "active 为 0：active_not_observed");

    FakeConfig notAbove = goodConfig();
    notAbove.m_active.m_pointer = presentPtr(2);
    FakeReader r3(notAbove);
    check(lg::judgeFinish(r3, kProject, 2).m_eReason ==
              lg::GenerationReason::kBuildingNotAboveActive,
          "候选不递增：building_not_above_active");
}

void testPrepareNotAboveActive() {
    FakeConfig config = goodConfig();
    config.m_building.m_pointer = absentPtr();
    config.m_active.m_pointer = presentPtr(5);
    FakeReader reader(config);
    check(lg::judgePrepare(reader, kProject, 2).m_eReason ==
              lg::GenerationReason::kBuildingNotAboveActive,
          "prepare：新代必须严格大于 active");
}

// ---- 9) 候选历史对照 -----------------------------------------------------

void testCandidateHistoryMismatch() {
    FakeConfig missingFact = goodConfig();
    missingFact.m_candidate.m_vFacts.pop_back();
    FakeReader r1(missingFact);
    check(lg::judgeFinish(r1, kProject, 2).m_eReason ==
              lg::GenerationReason::kHistoryIncomplete,
          "候选漏整条事实：history_incomplete");

    FakeConfig missingEdge = goodConfig();
    missingEdge.m_candidate.m_vEdges.clear();
    FakeReader r2(missingEdge);
    check(lg::judgeFinish(r2, kProject, 2).m_eReason ==
              lg::GenerationReason::kHistoryIncomplete,
          "候选漏整条边：history_incomplete");

    FakeConfig droppedRev = goodConfig();
    droppedRev.m_candidate.m_vFacts[0].m_vRevisions.clear();
    FakeReader r3(droppedRev);
    check(lg::judgeFinish(r3, kProject, 2).m_eReason ==
              lg::GenerationReason::kHistoryIncomplete,
          "候选丢 revisions：history_incomplete");

    FakeConfig edgeChanged = goodConfig();
    edgeChanged.m_candidate.m_vEdges[0].m_u64ValidToSeq = 25;
    FakeReader r4(edgeChanged);
    check(lg::judgeFinish(r4, kProject, 2).m_eReason ==
              lg::GenerationReason::kHistoryIncomplete,
          "候选边区间被改：history_incomplete");
}

// ---- 10) 优先序 -----------------------------------------------------------

void testPriority() {
    // 4 base 失配 + 5 候选扫描失败 => base_not_closed（4 先于 5）。
    FakeConfig baseBadCandBad = goodConfig();
    baseBadCandBad.m_meta.m_strBaseCommitmentSha256 = std::string(64, 'b');
    baseBadCandBad.m_candidate.m_eOutcome = lg::PageOutcome::kFailed;
    FakeReader r1(baseBadCandBad);
    const lg::FinishDecision d1 = lg::judgeFinish(r1, kProject, 2);
    check(d1.m_eReason == lg::GenerationReason::kBaseNotClosed,
          "优先序：base 失配先于候选扫描失败");

    // 5 候选扫描失败 + 6 非递增候选 => scan_failed（5 先于 6）？
    //   注意 6 在候选读取之前判定，因此这里应得 building_not_above_active；
    //   该断言记录**实际**优先序，避免用错误预期掩盖实现。
    FakeConfig candBadNotAbove = goodConfig();
    candBadNotAbove.m_candidate.m_eOutcome = lg::PageOutcome::kFailed;
    candBadNotAbove.m_active.m_pointer = presentPtr(9);
    FakeReader r2(candBadNotAbove);
    check(lg::judgeFinish(r2, kProject, 2).m_eReason ==
              lg::GenerationReason::kBuildingNotAboveActive,
          "优先序：非递增候选先于候选扫描失败（6 在候选读取前判定）");

    // 1 契约坏 > 2 building
    FakeConfig badSchemaNoBuilding = goodConfig();
    badSchemaNoBuilding.m_meta.m_u64SchemaVersion = 99;
    FakeReader r3(badSchemaNoBuilding);
    check(lg::judgeFinish(r3, kProject, 2).m_eReason ==
              lg::GenerationReason::kRecordMalformed,
          "优先序：坏契约先于其余");

    // 2 building 未证 > 3 追平
    FakeConfig noBuildingNotCaught = goodConfig();
    noBuildingNotCaught.m_building.m_pointer = unknownPtr();
    noBuildingNotCaught.m_head.m_eventOrd = unknownSeq();
    FakeReader r4(noBuildingNotCaught);
    check(lg::judgeFinish(r4, kProject, 2).m_eReason == lg::GenerationReason::kBuildingUnknown,
          "优先序：building 未证先于追平");

    // 3 水位 > 4 base：head 与 committed 同为 50（追平成立），只有固定 base 仍是 42；
    //   否则 committed(42) != head(50) 会先命中 not_caught_up，走不到水位比较。
    FakeConfig waterBase = goodConfig();
    waterBase.m_head.m_eventOrd = seqOf(50);
    waterBase.m_meta.m_committedEventOrd = seqOf(50);
    waterBase.m_meta.m_strBaseCommitmentSha256 = std::string(64, 'c');
    FakeReader r5(waterBase);
    check(lg::judgeFinish(r5, kProject, 2).m_eReason ==
              lg::GenerationReason::kWatermarkDiffers,
          "优先序：水位不符先于 base");
}

void testReasonTableInvariants() {
    int nLast = 0;
    bool bMonotonic = true;
    bool bResolvable = true;
    for (const lg::GenerationReasonInfo &info : lg::reasonTable()) {
        if (info.m_nPriority == 0) {
            continue;
        }
        if (nLast != 0 && info.m_nPriority < nLast) {
            bMonotonic = false;
        }
        nLast = info.m_nPriority;
        if (std::string(lg::reasonCode(info.m_eReason)) != std::string(info.m_szCode)) {
            bResolvable = false;
        }
    }
    check(bMonotonic, "优先序表：单调不减");
    check(bResolvable, "优先序表：原因码可反查");
}

// ---- 11) 独立的 prepare / finish 结果类型 ---------------------------------

/**
 * @brief 类型 `T` 是否有重算历史摘要字段。
 *
 * 必须是**真正的模板**：concept 是 dependent 的，非 template 上下文里直接写
 * `requires(...) { ... }` 属于非 dependent 表达式，会在解析时立即求值并在字段缺失时
 * 变成硬错误（而非得到 false），因此那条写法不成立。这里经由模板参数化后才能对
 * "PrepareDecision 没有该字段"给出可判别的 false。
 */
template <class T>
concept HasRecomputedHistorySha256 =
    requires(const T &decision) { decision.m_strRecomputedHistorySha256; };

void testPrepareAndFinishTypesDistinct() {
    // - prepare/finish 是**不同**的结果类型与结论枚举：这里用编译期断言钉住，
    //   防止后续有人把 PrepareVerdict 复用到 finish 通路上（那会让 prepare 冒充切代）。
    static_assert(!std::is_same_v<lg::PrepareDecision, lg::FinishDecision>,
                  "prepare/finish 回执必须是不同类型");
    static_assert(!std::is_same_v<lg::PrepareVerdict, lg::FinishVerdict>,
                  "prepare/finish 结论必须是不同类型");
    // - prepare 回执**没有**摘要/读数计数字段：它在类型层面就无法冒充 finish 的通过证据。
    static_assert(HasRecomputedHistorySha256<lg::FinishDecision>,
                  "finish 回执必须带重算摘要字段");
    static_assert(!HasRecomputedHistorySha256<lg::PrepareDecision>,
                  "prepare 不带重算摘要字段");

    // - 同一份配置：finish 拒绝（building 存在）与 prepare 通过分别是两个结论，
    //   说明两者判据不同、不会互相冒充。
    FakeConfig config = goodConfig();
    config.m_building.m_pointer = absentPtr();
    config.m_active.m_pointer = presentPtr(1);

    FakeReader reader(config);
    const lg::PrepareDecision prepare = lg::judgePrepare(reader, kProject, 2);
    check(prepare.m_eVerdict == lg::PrepareVerdict::kMayStartBuilding,
          "prepare：独立结论可表达通过");
    check(prepare.m_eReason == lg::GenerationReason::kOk, "prepare：原因码 ok");
    // - prepare 不看历史：同一次 prepare 里没有 canonical/candidate 读取。
    check(!reader.log().hasOp("canonical:42"), "prepare：不读规范历史（判据不同）");

    // - finish 在同样输入下因 building 明确不存在而拒绝，绝不因 prepare 通过而放行。
    FakeReader finishReader(config);
    const lg::FinishDecision finish = lg::judgeFinish(finishReader, kProject, 2);
    check(finish.m_eVerdict == lg::FinishVerdict::kRejected, "prepare 通过不改变 finish 结论");
    check(finish.m_eReason == lg::GenerationReason::kBuildingNotPending,
          "finish：building 不存在 -> building_not_pending");
}

}  // namespace

int main() {
    testFinishHappyPathUsesSingleView();
    testPrepareHappyPathUsesSingleView();

    testReaderWithoutSnapshot();
    testPageOutcomes();
    testStructurallyBrokenButCompleteBaseline();

    testCommitmentVariants();
    testWatermarkDiffersFailsClosed();
    testNotCaughtUpVariants();

    testContractFields();
    testBuildingObservationStates();
    testPrepareRejectsUnknownBuilding();
    testActiveStates();
    testPrepareNotAboveActive();

    testCandidateHistoryMismatch();

    testPriority();
    testReasonTableInvariants();

    testPrepareAndFinishTypesDistinct();

    std::cout << "血缘代重建只读判据：" << g_nChecks << " 项检查，失败 " << g_nFailures
              << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
