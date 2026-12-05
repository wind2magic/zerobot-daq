/**
 * @file engine_lineage_activation_unit.cpp
 * @brief `include/engine/lineage_activation.h` 激活门槛的纯本地单测（最小断言集）。
 *
 * 纯值：不启 Raft、不读写文件、不联网、不读时钟。
 * 本轮按 Lead 指令**未编译、未运行**，只作为可执行的判据规格提交给唯一测试器。
 */

#include <iostream>
#include <string>
#include <vector>

#include "engine/lineage_activation.h"

namespace la = sp::engine::lineage_activation;

namespace {

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bCondition, const std::string &strWhat) {
    ++g_nChecks;
    if (!bCondition) {
        ++g_nFailures;
        std::cout << "FAIL[lineage_activation]: " << strWhat << "\n";
    }
}

// 仓库形态：已提交配置恒 committed_index == conf_index（raftnode.cpp:582）。
la::CommittedConf committedConf(uint64_t u64ConfIndex, std::vector<std::string> vVoters,
                                std::vector<std::string> vLearners = {}) {
    la::CommittedConf conf;
    conf.m_u64ConfIndex = u64ConfIndex;
    conf.m_u64CommittedIndex = u64ConfIndex;
    conf.m_bSeeded = true;
    conf.m_vVoters = std::move(vVoters);
    conf.m_vLearners = std::move(vLearners);
    return conf;
}

la::ObservationBound bound(uint64_t u64Term, uint64_t u64Epoch, uint64_t u64ConfIndex) {
    la::ObservationBound boundValue;
    boundValue.m_bVerifiedByTrustedIngress = true;
    boundValue.m_u64Term = u64Term;
    boundValue.m_u64LeaderEpoch = u64Epoch;
    boundValue.m_u64ConfIndex = u64ConfIndex;
    return boundValue;
}

la::CapabilityObservation supported(const std::string &strMemberId,
                                    const la::ObservationBound &boundValue) {
    la::CapabilityObservation obs;
    obs.m_strMemberId = strMemberId;
    obs.m_eOutcome = la::ProbeOutcome::kResponded;
    obs.m_bExplicitDomain = true;
    obs.m_vDeclaredCapabilities = {la::kCapabilityLineageWriteV2};
    obs.m_bound = boundValue;
    return obs;
}

la::CapabilityObservation unreachable(const std::string &strMemberId,
                                      const la::ObservationBound &boundValue,
                                      la::ProbeOutcome eOutcome = la::ProbeOutcome::kTimeout) {
    la::CapabilityObservation obs;
    obs.m_strMemberId = strMemberId;
    obs.m_eOutcome = eOutcome;
    obs.m_bound = boundValue;
    return obs;
}

la::CapabilityObservation unsupported(const std::string &strMemberId,
                                      const la::ObservationBound &boundValue) {
    la::CapabilityObservation obs;
    obs.m_strMemberId = strMemberId;
    obs.m_eOutcome = la::ProbeOutcome::kResponded;
    obs.m_bExplicitDomain = true;
    obs.m_vDeclaredCapabilities = {"lineage_write"};  // 声明了，但不含 v2
    obs.m_bound = boundValue;
    return obs;
}

la::AppliedProof appliedProof(uint64_t u64ConfIndex, std::vector<std::string> vVoters,
                              std::vector<std::string> vLearners = {},
                              uint64_t u64Term = 41, uint64_t u64Epoch = 3) {
    la::AppliedProof proof;
    proof.m_bApplied = true;
    proof.m_u64ConfIndex = u64ConfIndex;
    proof.m_vVoters = std::move(vVoters);
    proof.m_vLearners = std::move(vLearners);
    proof.m_eDomain = la::ExplicitDomain::kLineageWriteV2;
    proof.m_u64ActivatedLeaderTerm = u64Term;
    proof.m_u64ActivatedLeaderEpoch = u64Epoch;
    return proof;
}

// ---- 1) 提交索引等式：committed_index 必须等于 conf_index ----
void testCommittedIndexEquation() {
    std::string strError;
    const la::CommittedConf confOk = committedConf(7, {"n1", "n2", "n3"});
    check(la::isValidCommittedConf(confOk, &strError), "已提交配置：7==7 合法");

    // active 未提交形态（raftnode.cpp:561 置 0）不是提交身份。
    la::CommittedConf confUncommitted = confOk;
    confUncommitted.m_u64CommittedIndex = 0;
    check(!la::isValidCommittedConf(confUncommitted, &strError),
          "committed_index=0 而 conf_index=7：active 未提交，不可用");

    // 绝不允许 0 < committed_index < conf_index。
    la::CommittedConf confPartial = confOk;
    confPartial.m_u64CommittedIndex = 5;
    check(!la::isValidCommittedConf(confPartial, &strError),
          "0 < committed_index < conf_index：严格拒绝");

    // 播种态 0==0 合法，但必须已播种。
    la::CommittedConf confSeed = committedConf(0, {"n1"});
    check(la::isValidCommittedConf(confSeed, &strError), "播种态 0==0 合法");
    confSeed.m_bSeeded = false;
    check(!la::isValidCommittedConf(confSeed, &strError), "未播种不构成身份");

    // 集合结构。
    check(!la::isValidCommittedConf(committedConf(7, {"n1", ""}), &strError), "空节点拒绝");
    check(!la::isValidCommittedConf(committedConf(7, {"n1", "n1"}), &strError), "重复成员拒绝");
    check(!la::isValidCommittedConf(committedConf(7, {"n1"}, {"n1"}), &strError),
          "voter/learner 交叠拒绝");
    check(!la::isValidCommittedConf(committedConf(7, {}, {"n9"}), &strError), "无 voter 拒绝");

    // 同集合、新索引：集合相等但证明不覆盖。
    const la::CommittedConf confOld = committedConf(7, {"n1", "n2", "n3"});
    const la::CommittedConf confNew = committedConf(8, {"n1", "n2", "n3"});
    check(la::sameMemberSet(confOld, confNew), "同成员集：集合相等");
    check(!la::proofCoversCommittedConf(appliedProof(7, {"n1", "n2", "n3"}), confNew),
          "同集合新索引：证明不覆盖");
    check(la::requiresRebind(appliedProof(7, {"n1", "n2", "n3"}), confNew),
          "同集合新索引：要求重绑定");
    check(!la::requiresRebind(appliedProof(7, {"n1", "n2", "n3"}), confOld),
          "同配置：不要求重绑定");
}

// ---- 2) 证明只绑提交配置+显式域+已apply，不与现任 term/epoch 做等式 ----
void testProofBinding() {
    const la::CommittedConf conf = committedConf(7, {"n1", "n2", "n3"});
    la::AppliedProof proof = appliedProof(7, {"n1", "n2", "n3"}, {}, 41, 3);
    check(la::proofCoversCommittedConf(proof, conf), "原 term 41 的证明覆盖提交配置");

    proof.m_bApplied = false;
    check(!la::proofCoversCommittedConf(proof, conf), "未 applied 的证明不覆盖");
    proof.m_bApplied = true;

    proof.m_eDomain = la::ExplicitDomain::kNone;
    check(!la::proofCoversCommittedConf(proof, conf), "无显式域的证明不覆盖");
    proof.m_eDomain = la::ExplicitDomain::kLineageWriteV2;

    proof.m_vVoters = {"n1", "n2"};
    check(!la::proofCoversCommittedConf(proof, conf), "成员集不同不覆盖");
    proof.m_vVoters = {"n1", "n2", "n3"};

    proof.m_u64ConfIndex = 6;
    check(!la::proofCoversCommittedConf(proof, conf), "配置索引不同不覆盖");
}

// ---- 3) 观测绑定当前待 append 令牌 ----
void testObservationBinding() {
    check(la::observationValidFor(bound(42, 5, 7), 42, 5, 7), "同令牌：绑定有效");
    check(!la::observationValidFor(bound(41, 5, 7), 42, 5, 7), "旧 term：拒绝");
    check(!la::observationValidFor(bound(42, 4, 7), 42, 5, 7), "旧 leaderEpoch：拒绝");
    check(!la::observationValidFor(bound(42, 5, 6), 42, 5, 7), "旧 conf_index：拒绝");
    check(!la::observationValidFor(bound(0, 5, 7), 42, 5, 7), "零令牌：拒绝（未知不等于相等）");

    la::ObservationBound unverified = bound(42, 5, 7);
    unverified.m_bVerifiedByTrustedIngress = false;
    check(!la::observationValidFor(unverified, 42, 5, 7),
          "未经可信接入层核验：任意字符串不是授权证据");
}

// ---- 4) typed outcome：只有连接拒绝/超时是可豁免的可用性故障 ----
void testTypedOutcome() {
    check(la::isAvailabilityFailure(la::ProbeOutcome::kConnectRefused), "连接拒绝：可豁免");
    check(la::isAvailabilityFailure(la::ProbeOutcome::kTimeout), "超时：可豁免");
    const la::ProbeOutcome vNonExempt[] = {
        la::ProbeOutcome::kAuthRejected, la::ProbeOutcome::kIdentityMismatch,
        la::ProbeOutcome::kProtocolError, la::ProbeOutcome::kParseError,
        la::ProbeOutcome::kUnknownError};
    for (const la::ProbeOutcome eOutcome : vNonExempt) {
        check(!la::isAvailabilityFailure(eOutcome), "鉴权/身份/协议/解析/未知：不可豁免");
    }

    const la::ObservationBound boundNow = bound(42, 5, 7);
    check(la::viewObservation(unreachable("n3", boundNow, la::ProbeOutcome::kAuthRejected), 42, 5, 7)
                  .m_eView == la::CapabilityView::kInconclusive,
          "鉴权失败归类为不可确认（不是不可达）");
    check(!la::viewObservation(unreachable("n3", boundNow, la::ProbeOutcome::kAuthRejected),
                               42, 5, 7)
               .m_bExemptable,
          "鉴权失败不可豁免");
}

// ---- 5) 核心场景：原 term 41 已 apply，现 term 42 同配置 ----
void testLeaderChangeScenario() {
    const la::CommittedConf conf = committedConf(7, {"n1", "n2", "n3"});
    const la::ObservationBound boundNow = bound(42, 5, 7);

    // 5a) 新 Leader(n1) 与 n2 可用支持、n3 暂不可用 → 允许 Raft 尝试（非已提交）。
    {
        la::GateInput input;
        input.m_conf = conf;
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof = appliedProof(7, {"n1", "n2", "n3"}, {}, 41, 3);  // 旧出处
        input.m_vObservations = {supported("n1", boundNow), supported("n2", boundNow),
                                 unreachable("n3", boundNow)};
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eVerdict == la::GateVerdict::kMayAttempt,
              "换主后：证明覆盖该配置，暂不可达豁免 → 允许尝试 append");
        check(result.m_vMembers.size() == 3, "换主后：逐成员结论齐全");
        bool bExempted = false;
        for (const la::MemberGate &gate : result.m_vMembers) {
            if (gate.m_strMemberId == "n3") {
                bExempted = gate.m_bExempted;
            }
        }
        check(bExempted, "换主后：n3 被标记豁免");
    }

    // 5b) 同场景但 n3 的采样是旧 term 41 → 旧观测拒绝，不能当豁免依据。
    {
        la::GateInput input;
        input.m_conf = conf;
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof = appliedProof(7, {"n1", "n2", "n3"}, {}, 41, 3);
        input.m_vObservations = {supported("n1", boundNow), supported("n2", boundNow),
                                 unreachable("n3", bound(41, 3, 7))};
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eVerdict == la::GateVerdict::kRejected, "换主后：旧采样被拒");
        check(result.m_eReason == la::GateReason::kMemberUnobserved,
              "换主后：旧采样等价于对该成员无有效观测");
        check(result.m_strFirstFailedMember == "n3", "换主后：失败成员是 n3");
    }

    // 5c) 显式不支持 → 即使证明覆盖也否决。
    {
        la::GateInput input;
        input.m_conf = conf;
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof = appliedProof(7, {"n1", "n2", "n3"}, {}, 41, 3);
        input.m_vObservations = {supported("n1", boundNow), supported("n2", boundNow),
                                 unsupported("n3", boundNow)};
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eReason == la::GateReason::kMemberUnsupported, "换主后：显式不支持否决");
    }

    // 5d) 身份拒绝（鉴权失败）→ 不可豁免。
    {
        la::GateInput input;
        input.m_conf = conf;
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof = appliedProof(7, {"n1", "n2", "n3"}, {}, 41, 3);
        input.m_vObservations = {
            supported("n1", boundNow), supported("n2", boundNow),
            unreachable("n3", boundNow, la::ProbeOutcome::kIdentityMismatch)};
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eReason == la::GateReason::kMemberInconclusive,
              "换主后：身份不符不可豁免");
    }

    // 5e) 完全无观测 → 拒绝。
    {
        la::GateInput input;
        input.m_conf = conf;
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof = appliedProof(7, {"n1", "n2", "n3"}, {}, 41, 3);
        input.m_vObservations = {supported("n1", boundNow), supported("n2", boundNow)};
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eReason == la::GateReason::kMemberUnobserved, "换主后：无观察拒绝");
    }

    // 5b') 旧 term 的暂不可达采样：即便证明覆盖也不得当作「可豁免」——严格解析应把它
    //      折算为「无有效观测」，视图本身仍是 kUnreachable 但 m_bExemptable=false。
    {
        const la::ObservationView viewStale = la::viewObservation(
            unreachable("n3", bound(41, 3, 7), la::ProbeOutcome::kTimeout), 42, 5, 7);
        check(viewStale.m_eView == la::CapabilityView::kUnreachable,
              "旧采样：视图仍是暂不可达（不被误读为不支持/不可确认）");
        check(!viewStale.m_bBoundValid, "旧采样：绑定无效");
        check(!viewStale.m_bExemptable, "旧采样：不可豁免");
    }

    // 5b'') 未经可信接入层核验的暂不可达观测：同样按无有效观测拒绝。
    {
        la::ObservationBound unverified = boundNow;
        unverified.m_bVerifiedByTrustedIngress = false;
        la::GateInput input;
        input.m_conf = conf;
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof = appliedProof(7, {"n1", "n2", "n3"}, {}, 41, 3);
        input.m_vObservations = {supported("n1", boundNow), supported("n2", boundNow),
                                 unreachable("n3", unverified)};
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eVerdict == la::GateVerdict::kRejected, "未核验输入：拒绝");
        check(result.m_eReason == la::GateReason::kMemberUnobserved,
              "未核验输入：按无有效观测处理");
        check(result.m_strFirstFailedMember == "n3", "未核验输入：失败成员是 n3");
    }

    // 5b''') 旧 term 的正支持采样：绑定额外无效，不能当正证据放行。
    {
        la::GateInput input;
        input.m_conf = conf;
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof = appliedProof(7, {"n1", "n2", "n3"}, {}, 41, 3);
        input.m_vObservations = {supported("n1", boundNow), supported("n2", boundNow),
                                 supported("n3", bound(41, 3, 7))};
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eVerdict == la::GateVerdict::kRejected, "旧 term 正支持：拒绝");
        check(result.m_eReason == la::GateReason::kMemberUnobserved,
              "旧 term 正支持：按无有效观测处理");
    }

    // 5f) 无证明（从未激活）+ 暂不可达 → 不豁免（初次激活要求全员）。
    {
        la::GateInput input;
        input.m_conf = conf;
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_vObservations = {supported("n1", boundNow), supported("n2", boundNow),
                                 unreachable("n3", boundNow)};
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eReason == la::GateReason::kMemberUnreachable,
              "初次激活：暂不可达不豁免");
    }
}

// ---- 6) learner 也计入；在途配置阻断；多数不能代替全员 ----
void testMembersAndInflight() {
    const la::ObservationBound boundNow = bound(42, 5, 7);
    la::GateInput input;
    input.m_conf = committedConf(7, {"n1", "n2", "n3"}, {"n4"});
    input.m_u64TermNow = 42;
    input.m_u64LeaderEpochNow = 5;
    input.m_proof = appliedProof(7, {"n1", "n2", "n3"}, {"n4"}, 41, 3);
    input.m_vObservations = {supported("n1", boundNow), supported("n2", boundNow),
                             supported("n3", boundNow), unsupported("n4", boundNow)};
    check(la::evaluateGate(input).m_eReason == la::GateReason::kMemberUnsupported,
          "learner 缺能力同样否决");

    input.m_vObservations.pop_back();
    input.m_vObservations.push_back(supported("n4", boundNow));
    check(la::evaluateGate(input).m_eVerdict == la::GateVerdict::kMayAttempt, "全员支持通过");

    la::GateInput pending = input;
    pending.m_inflight.m_bActiveUncommitted = true;
    check(la::evaluateGate(pending).m_eReason == la::GateReason::kPendingConf,
          "存在在途配置：拒绝");

    la::GateInput majority;
    majority.m_conf = committedConf(7, {"n1", "n2", "n3"});
    majority.m_u64TermNow = 42;
    majority.m_u64LeaderEpochNow = 5;
    majority.m_vObservations = {supported("n1", boundNow), supported("n2", boundNow)};
    check(la::evaluateGate(majority).m_eReason == la::GateReason::kMemberUnobserved,
          "2/3 支持不等于全员：不另造多数");
}

// ---- 7) 过限必须整次拒绝（不得截断后继续） ----

// 构造 n 个 voter 的名义配置（仅用于规模判定）。
la::CommittedConf voterConf(std::size_t nCount) {
    std::vector<std::string> vVoters;
    for (std::size_t i = 0; i < nCount; ++i) {
        vVoters.push_back("v" + std::to_string(i));
    }
    return committedConf(7, vVoters);
}

void testOverBudgetRejects() {
    const la::ObservationBound boundNow = bound(42, 5, 7);

    // 7a) 成员超预算：不再 resize，整次拒绝（原实现会静默丢掉第 513 位）。
    {
        la::GateInput input;
        input.m_conf = voterConf(la::EvidenceBudget::kMaxMembers + 1);
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof = appliedProof(7, input.m_conf.m_vVoters);
        for (const std::string &strId : input.m_conf.m_vVoters) {
            input.m_vObservations.push_back(supported(strId, boundNow));
        }
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eVerdict == la::GateVerdict::kRejected, "成员超预算：拒绝");
        check(result.m_eReason == la::GateReason::kConfOverBudget,
              "成员超预算：原因=kConfOverBudget（不是被截断后通过）");
    }

    // 7b) 过限 learner 不能被绕过：voters 恰好到上限，加上 learner 才超限。
    //     该用例**不带观测**：证明配置过限的判定发生在任何观测扫描之前。
    {
        la::GateInput input;
        input.m_conf = voterConf(la::EvidenceBudget::kMaxMembers);
        input.m_conf.m_vLearners = {"nNew"};  // 第 513 位是 learner
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof = appliedProof(7, input.m_conf.m_vVoters, input.m_conf.m_vLearners);
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eReason == la::GateReason::kConfOverBudget,
              "超限 learner 不能因 resize 被静默忽略（无需任何观测即拒绝）");
    }

    // 7c) 边界：恰好在成员上限的配置不因预算本身被拒（拒绝理由必须是别的）。
    {
        la::GateInput input;
        input.m_conf = voterConf(la::EvidenceBudget::kMaxMembers);
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        // 观测为空：若实现正确，应是「未观测」而不是「超预算」。
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eReason == la::GateReason::kMemberUnobserved,
              "边界：等于成员上限时应报未观测，而非超预算");
    }

    // 7d) 同成员重复观测：整次拒绝，不挑选、不合并。
    {
        la::GateInput input;
        input.m_conf = committedConf(7, {"n1", "n2"});
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof = appliedProof(7, {"n1", "n2"});
        input.m_vObservations = {supported("n1", boundNow), supported("n1", boundNow),
                                 supported("n2", boundNow)};
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eReason == la::GateReason::kObservationDuplicate,
              "同成员重复观测：整次拒绝");
        check(result.m_strFirstFailedMember == "n1", "重复观测：报出重复成员");
    }

    // 7e) 总观测数超预算：即使多出的都是无关成员，也整次拒绝（不静默丢弃）。
    {
        la::GateInput input;
        input.m_conf = committedConf(7, {"n1", "n2", "n3"});
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof = appliedProof(7, {"n1", "n2", "n3"});
        input.m_vObservations = {supported("n1", boundNow), supported("n2", boundNow),
                                 supported("n3", boundNow)};
        while (input.m_vObservations.size() <= la::EvidenceBudget::kMaxObservationsTotal) {
            input.m_vObservations.push_back(
                supported("unrelated" + std::to_string(input.m_vObservations.size()), boundNow));
        }
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eReason == la::GateReason::kObservationsOverBudget,
              "超长无关观测输入：整次拒绝，不无视多余条目");
    }
}

// ---- 7f) 重复/非法的持久证明不得提供豁免 ----
void testDuplicateProofCannotExempt() {
    const la::ObservationBound boundNow = bound(42, 5, 7);
    const la::CommittedConf conf = committedConf(7, {"n1", "n2"});

    // 证明成员 [n1,n1] 与配置 [n1,n2] 长度相同，旧实现按「存在性」会误判匹配并豁免 n2。
    la::AppliedProof proofDup = appliedProof(7, {"n1", "n1"});
    check(!la::proofCoversCommittedConf(proofDup, conf), "重复成员证明：不覆盖配置");
    check(la::requiresRebind(proofDup, conf), "重复成员证明：必须重绑定");

    la::GateInput input;
    input.m_conf = conf;
    input.m_u64TermNow = 42;
    input.m_u64LeaderEpochNow = 5;
    input.m_proof = proofDup;
    input.m_vObservations = {supported("n1", boundNow), unreachable("n2", boundNow)};
    const la::GateResult result = la::evaluateGate(input);
    check(result.m_eVerdict == la::GateVerdict::kRejected,
          "重复成员证明：不得豁免暂不可达的 n2");
    check(result.m_eReason == la::GateReason::kMemberUnreachable,
          "重复成员证明：按「证明不覆盖」处理，报不可达");
    check(result.m_strFirstFailedMember == "n2", "重复成员证明：失败成员是 n2");

    // learner 与 voter 交叠的证明同样非法。
    const la::AppliedProof proofOverlap = appliedProof(7, {"n1", "n2"}, {"n2"});
    check(!la::proofCoversCommittedConf(proofOverlap, conf), "交叠证明：不覆盖配置");
    // 空成员集证明也不覆盖。
    const la::AppliedProof proofEmpty = appliedProof(7, {});
    check(!la::proofCoversCommittedConf(proofEmpty, conf), "空成员集证明：不覆盖配置");
    // 空 id 证明不覆盖。
    const la::AppliedProof proofBlank = appliedProof(7, {"n1", ""});
    check(!la::proofCoversCommittedConf(proofBlank, conf), "空 id 证明：不覆盖配置");
}

// ---- 7g) 超限判定先于结构校验（不看内容，只看规模）----
void testOverBudgetBeforeStructure() {
    const la::ObservationBound boundNow = bound(42, 5, 7);

    // 配置同时「超预算」且「结构非法（重复）」：必须先报超预算，而不是结构错误。
    {
        la::GateInput input;
        input.m_conf = committedConf(7, {"n1", "n1"});  // 非法（重复）
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        // 再灌到超预算：超限必须先判。
        while (input.m_conf.m_vVoters.size() <= la::EvidenceBudget::kMaxMembers) {
            input.m_conf.m_vVoters.push_back("v" + std::to_string(input.m_conf.m_vVoters.size()));
        }
        const la::GateResult result = la::evaluateGate(input);
        check(result.m_eReason == la::GateReason::kConfOverBudget,
              "超限先于结构检查：配置既超限又非法时报超预算");
    }

    // 配置结构非法但未超限：此时才报结构错误。
    {
        la::GateInput input;
        input.m_conf = committedConf(7, {"n1", "n1"});
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        check(la::evaluateGate(input).m_eReason == la::GateReason::kConfUnusable,
              "未超限时才检查结构（重复 voter → 配置不可用）");
    }

    // 观测超预算 + 配置结构非法：观测超预算必须先判（它在结构校验之前）。
    {
        la::GateInput input;
        input.m_conf = committedConf(7, {"n1", "n1"});
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        while (input.m_vObservations.size() <= la::EvidenceBudget::kMaxObservationsTotal) {
            input.m_vObservations.push_back(supported("n1", boundNow));
        }
        check(la::evaluateGate(input).m_eReason == la::GateReason::kObservationsOverBudget,
              "超限先于结构检查：观测超预算优先于配置结构错误");
    }

    // 证明成员超预算：在 copy/scan 之前拒绝（证明同样是外部输入）。
    {
        la::GateInput input;
        input.m_conf = committedConf(7, {"n1", "n2"});
        input.m_u64TermNow = 42;
        input.m_u64LeaderEpochNow = 5;
        input.m_proof.m_bApplied = true;
        input.m_proof.m_u64ConfIndex = 7;
        input.m_proof.m_eDomain = la::ExplicitDomain::kLineageWriteV2;
        for (std::size_t i = 0; i <= la::EvidenceBudget::kMaxMembers; ++i) {
            input.m_proof.m_vVoters.push_back("p" + std::to_string(i));
        }
        check(la::evaluateGate(input).m_eReason == la::GateReason::kProofUnusable,
              "证明超预算：在拷贝与扫描之前拒绝");
    }
}

// ---- 8) bootstrap：播种配置 conf_index=0 必须可用 ----
void testBootstrapConfIndexZero() {
    // term/epoch 合法、conf_index=0 的观测绑定必须有效（0 只在 term/epoch 表示未知）。
    const la::ObservationBound boundSeed = bound(42, 5, 0);
    check(la::observationValidFor(boundSeed, 42, 5, 0),
          "播种配置：conf_index=0 的观测绑定有效");

    // term/epoch 仍必须非零。
    la::ObservationBound boundZeroTerm = boundSeed;
    boundZeroTerm.m_u64Term = 0;
    check(!la::observationValidFor(boundZeroTerm, 42, 5, 0), "播种配置：term=0 仍拒绝");
    check(!la::observationValidFor(boundSeed, 0, 5, 0), "播种配置：现任 term=0 仍拒绝");

    // 端到端：已播种的 0/0 配置 + 单 voter 支持 → 可尝试。
    la::GateInput input;
    input.m_conf = committedConf(0, {"n1"});
    input.m_u64TermNow = 42;
    input.m_u64LeaderEpochNow = 5;
    input.m_proof = appliedProof(0, {"n1"});
    input.m_vObservations = {supported("n1", boundSeed)};
    check(la::evaluateGate(input).m_eVerdict == la::GateVerdict::kMayAttempt,
          "bootstrap：播种配置不被 conf_index=0 误拒");

    // 未播种仍必须拒绝。
    la::GateInput unseeded = input;
    unseeded.m_conf.m_bSeeded = false;
    check(la::evaluateGate(unseeded).m_eReason == la::GateReason::kConfUnusable,
          "bootstrap：未播种配置仍拒绝");
}

}  // namespace

int main() {
    testCommittedIndexEquation();
    testProofBinding();
    testObservationBinding();
    testTypedOutcome();
    testLeaderChangeScenario();
    testMembersAndInflight();
    testOverBudgetRejects();
    testDuplicateProofCannotExempt();
    testOverBudgetBeforeStructure();
    testBootstrapConfIndexZero();
    std::cout << "血缘激活门槛：" << g_nChecks << " 项检查，失败 " << g_nFailures << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
