/**
 * @file lineage_activation.h
 * @brief 血缘写 v2（`lineage_write_v2` 能力）的激活门槛：纯值 + 纯判据，最小面。
 *
 * 本轮只做「门槛」，不接入：
 *   - 纯本地，无 IO/时钟/网络/Raft 调用；不改全局最高版本、上报或发送（cv12 不动）。
 *   - 不新造协议：输入是调用方已经拿到的普通结构，输出是枚举 + 逐成员结论。
 *
 * 已核实的仓库事实（本文件的口径以此为准，不另立假设）：
 *   - `RaftNode::commitConfLocked`（src/engine/raftnode.cpp:577-597）提交时把
 *     `committed.m_u64CommittedIndex = m_u64ConfPendingIndex`（:582），而 pending index
 *     就是配置条目索引 `u64Index`（:559，且 :543 拼装条目时 conf_index 必须等于它）。
 *     因此**已提交配置恒有 committed_index == conf_index**。
 *   - `RaftNode::adoptConfEntryLocked`（:540-562）把在途配置写进 `m_confActive` 并置
 *     `m_confActive.m_u64CommittedIndex = 0`（:561）。因此**committed_index == 0 表示
 *     「生效但未提交」，不是「播种」**。
 *   - 播种配置（CLUSTER_NODES，conf_index=0）经同一路径最终也满足等式。
 *   结论：本文件只用**一个** conf_index 描述已提交配置身份；等式由取样入口另行核对，
 *   若把两个字段都保留，则非零时必须严格相等，绝不出现 0 < committed_index < conf_index。
 *
 * 三点设计口径（对应评审意见）：
 *   1) 证明只绑定「提交配置 + 显式域 + 已 applied」。原激活时的 leader term/epoch 只作为
 *      出处（provenance）记录，**不参与**与现任身份的等式——否则换主后永远凑不齐「全员」，
 *      违背用户已批准的「换主后可继续」。见 proofCoversCommittedConf。
 *   2) 当前观测必须绑定待 append 令牌（现 term + 现 leaderEpoch + 现 conf_index），
 *      旧观测一律拒绝。见 ObservationBound / observationValidFor。
 *   3) 可达性用 typed outcome 表达：只有连接拒绝与超时属「暂不可达」可豁免；鉴权、身份、
 *      协议、解析、未知一律不可豁免。见 ProbeOutcome / isAvailabilityFailure。
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace sp::engine::lineage_activation {

/** @brief 能力名；只在本域内使用，与全局版本/上报无关。 */
inline constexpr char kCapabilityLineageWriteV2[] = "lineage_write_v2";

// ---------------------------------------------------------------------------
// 提交配置 + 在途
// ---------------------------------------------------------------------------

/**
 * @brief 已提交成员配置。
 *
 * m_u64ConfIndex 同时是身份与索引：已提交时 committed_index 必等于它（见文件头）。
 * m_u64CommittedIndex 仅用于让调用方如实传入仓库字段；取值规则由
 * isValidCommittedConf 强制为「严格相等」，因此 0 < committed_index < conf_index 永不成立。
 *
 * 播种态与「未播种」都表现为 0/0，靠 m_bSeeded 区分：未播种不构成身份。
 */
struct CommittedConf {
    uint64_t m_u64ConfIndex = 0;
    uint64_t m_u64CommittedIndex = 0;
    bool m_bSeeded = false;
    std::vector<std::string> m_vVoters;
    std::vector<std::string> m_vLearners;
};

/**
 * @brief 一组成员的结构校验：非空 id、无重复。
 *
 * 供提交配置与持久证明**共用**，保证两侧同一口径（证明不可能用比配置更松的规则混过去）。
 */
inline bool isWellFormedMemberSet(const std::vector<std::string> &vMembers) {
    for (std::size_t i = 0; i < vMembers.size(); ++i) {
        if (vMembers[i].empty()) {
            return false;
        }
        for (std::size_t j = i + 1; j < vMembers.size(); ++j) {
            if (vMembers[i] == vMembers[j]) {
                return false;  // 重复：拒绝，不按多重集或布尔存在性处理
            }
        }
    }
    return true;
}

/**
 * @brief voter/learner 两个集合的整体结构校验（非空 voter、无重复、不交叠）。
 *
 * 当前一律要求至少一个 voter（没有投票者的配置不可判定）。
 */
inline bool isWellFormedRoleSets(const std::vector<std::string> &vVoters,
                                 const std::vector<std::string> &vLearners) {
    if (vVoters.empty()) {
        return false;
    }
    if (!isWellFormedMemberSet(vVoters) || !isWellFormedMemberSet(vLearners)) {
        return false;
    }
    for (const std::string &strVoter : vVoters) {
        for (const std::string &strLearner : vLearners) {
            if (strVoter == strLearner) {
                return false;  // 同一节点不能既是 voter 又是 learner
            }
        }
    }
    return true;
}

/**
 * @brief 提交配置合法性：只认「已提交」这一种形态。
 *
 * 规则：
 *   - 未播种（m_bSeeded=false）：不构成身份，一律不可用。
 *   - 已播种：committed_index 必须等于 conf_index（含 0==0 的播种态）。
 *     拒绝 0 < committed_index < conf_index（那是 active 未提交的形态）。
 *   - 集合：非空节点、无重复、voter/learner 不交叠、至少一个 voter。
 *
 * @param strErrorOut 失败原因（可为 nullptr）。
 */
inline bool isValidCommittedConf(const CommittedConf &conf, std::string *strErrorOut) {
    auto fail = [strErrorOut](const char *szReason) {
        if (strErrorOut != nullptr) {
            *strErrorOut = szReason;
        }
        return false;
    };
    if (!conf.m_bSeeded) {
        return fail("配置未播种");
    }
    if (conf.m_u64CommittedIndex != conf.m_u64ConfIndex) {
        // 已提交必相等；其它取值是 active 未提交或越界，不能当身份。
        return fail("已提交配置要求 committed_index == conf_index");
    }
    // 结构与持久证明共用同一谓词，避免两侧口径分叉。
    if (!isWellFormedRoleSets(conf.m_vVoters, conf.m_vLearners)) {
        return fail("集合含空节点/重复成员/voter-learner 交叠，或没有投票者");
    }
    return true;
}

/**
 * @brief 在途配置信号。
 *
 * m_bActiveUncommitted 对应仓库里 m_confActive.committedIndex==0 且 pending!=0；
 * 存在即在途（raft_conf 未提交），任何阶段都不允许据此取证或沿用证明。
 */
struct Inflight {
    bool m_bActiveUncommitted = false;
};

/**
 * @brief 成员集合是否完全相同（集合语义，与顺序无关）。
 *
 * 注意：集合相同**不代表**可沿用旧证明——conf_index 不同即不同证明，见 proofCoversCommittedConf。
 */
inline bool sameMemberSet(const std::vector<std::string> &vVotersA,
                          const std::vector<std::string> &vLearnersA,
                          const std::vector<std::string> &vVotersB,
                          const std::vector<std::string> &vLearnersB) {
    auto equalSet = [](const std::vector<std::string> &a, const std::vector<std::string> &b) {
        if (a.size() != b.size()) {
            return false;
        }
        // 前置条件：两侧都经 isWellFormedMemberSet 校验（无重复）。
        // 无重复时「同长度 + 左侧逐项存在」等价于集合相等；缺少该前置条件时
        // [n1,n1] 与 [n1,n2] 会被误判相等，故本函数不单独作为合法性判据。
        for (const std::string &strItem : a) {
            bool bFound = false;
            for (const std::string &strOther : b) {
                if (strOther == strItem) {
                    bFound = true;
                    break;
                }
            }
            if (!bFound) {
                return false;
            }
        }
        return true;
    };
    return equalSet(vVotersA, vVotersB) && equalSet(vLearnersA, vLearnersB);
}

/** @brief 便捷重载：两份提交配置比较（两侧都须已通过 isValidCommittedConf）。 */
inline bool sameMemberSet(const CommittedConf &lhs, const CommittedConf &rhs) {
    return sameMemberSet(lhs.m_vVoters, lhs.m_vLearners, rhs.m_vVoters, rhs.m_vLearners);
}

// ---------------------------------------------------------------------------
// 持久证明：只绑 提交配置 + 显式域 + 已 applied
// ---------------------------------------------------------------------------

/**
 * @brief 显式能力域：封闭枚举。
 *
 * 新增能力必须在这里扩枚举、并显式修改判据——不存在「字符串里写上就算」的路径。
 */
enum class ExplicitDomain : uint8_t {
    /** 未覆盖显式域：不得提供任何豁免或正证据。 */
    kNone = 0,
    /** 覆盖 lineage_write_v2 显式域。 */
    kLineageWriteV2 = 1,
};

/** @brief 该域是否显式覆盖 lineage_write_v2。 */
inline bool domainHasLineageWriteV2(ExplicitDomain eDomain) {
    return eDomain == ExplicitDomain::kLineageWriteV2;
}

/** @brief 域的规范字符串（仅用于诊断/日志，不参与任何判定）。 */
inline const char *domainName(ExplicitDomain eDomain) {
    return eDomain == ExplicitDomain::kLineageWriteV2 ? kCapabilityLineageWriteV2 : "none";
}

/**
 * @brief 已 applied 的持久证明。
 *
 * 绑定项只有三样：提交配置（conf_index + 成员集）、显式能力域、已 applied 标记。
 * 原激活时的 m_u64ActivatedLeaderTerm / m_u64ActivatedLeaderEpoch 只作为**出处**保留，
 * 不参与有效性判断——换主（term 41 → 42）不会让证明失效，否则失一节点后换主就永远无法
 * 凑齐「全员」，与用户批准的语义相反。
 */
struct AppliedProof {
    bool m_bApplied = false;
    /** 证明所属的提交配置索引。 */
    uint64_t m_u64ConfIndex = 0;
    std::vector<std::string> m_vVoters;
    std::vector<std::string> m_vLearners;
    /**
     * 证明覆盖的显式能力域：**固定枚举**，不是开放列表。
     *
     * 用固定集合而不是 std::vector<std::string>，是为了让「域」本身不可被任意字符串撑大
     * （开放列表既无法在 copy/scan 前定界，也容易把拼写错误当成新能力）。
     * kNone 表示证明没有覆盖显式域（旧证明），一律不认——未声明不等于支持。
     */
    ExplicitDomain m_eDomain = ExplicitDomain::kNone;
    /** 出处（不参与等式）：激活时的 leader term / epoch，仅用于诊断与日志。 */
    uint64_t m_u64ActivatedLeaderTerm = 0;
    uint64_t m_u64ActivatedLeaderEpoch = 0;
};

/**
 * @brief 证明是否覆盖给定提交配置：已 applied + 同一 conf_index + 同成员集 + 显式域含目标能力。
 *
 * 刻意**不比较**现任 term/epoch：证明是「这份已提交配置全员支持该能力」的事实，
 * 与当前谁是 Leader 无关；现任身份只用于约束**观测**（见 observationValidFor）。
 */
inline bool proofCoversCommittedConf(const AppliedProof &proof, const CommittedConf &conf) {
    // 证明必须先自证合法：未 applied、无显式域、域不含目标能力，一律不覆盖。
    if (!proof.m_bApplied || !domainHasLineageWriteV2(proof.m_eDomain)) {
        return false;
    }
    // 证明的成员集必须与配置**同样严格**：非空、无重复、voter/learner 不交叠。
    // 否则 [n1,n1] 这类重复证明会借「同长度 + 存在性」匹配上 [n1,n2]，从而错误豁免 n2。
    if (!isWellFormedRoleSets(proof.m_vVoters, proof.m_vLearners)) {
        return false;
    }
    if (proof.m_u64ConfIndex != conf.m_u64ConfIndex) {
        return false;
    }
    return sameMemberSet(proof.m_vVoters, proof.m_vLearners, conf.m_vVoters, conf.m_vLearners);
}

// ---------------------------------------------------------------------------
// 观测：绑定待 append 令牌，显式域
// ---------------------------------------------------------------------------

/**
 * @brief 探活结果（typed）。
 *
 * 只有 kConnectRefused 与 kTimeout 属于「暂不可达」（可用性故障，可豁免）；
 * 其余一律不可豁免，也不构成任何正证据。
 */
enum class ProbeOutcome : uint8_t {
    /** 收到合法回包并给出能力声明。 */
    kResponded = 0,
    /** 连接被拒绝：对端进程/监听不在。可豁免。 */
    kConnectRefused = 1,
    /** 超时（含未在预算内回包）。可豁免。 */
    kTimeout = 2,
    /** 鉴权失败：身份/凭据问题。不可豁免。 */
    kAuthRejected = 3,
    /** 对端身份不符（不是目标成员）。不可豁免。 */
    kIdentityMismatch = 4,
    /** 协议不兼容（版本/帧格式）。不可豁免。 */
    kProtocolError = 5,
    /** 回包解析失败。不可豁免。 */
    kParseError = 6,
    /** 其它未知错误。不可豁免。 */
    kUnknownError = 7,
};

/** @brief 只有这两类属于可用性故障。 */
inline bool isAvailabilityFailure(ProbeOutcome eOutcome) {
    return eOutcome == ProbeOutcome::kConnectRefused || eOutcome == ProbeOutcome::kTimeout;
}

/**
 * @brief 可信接入层核验过的绑定身份。
 *
 * 这里**不**接受任意字符串当授权证据：m_bVerifiedByTrustedIngress 必须由可信接入层在
 * 核验对端身份后置 true；本域不解析该字符串、不从中推断任何权限，只要求四态（支持/
 * 不支持/不可达/其他错误）**同一个绑定**才被采信。
 *
 * m_u64Term / m_u64LeaderEpoch / m_u64ConfIndex 是待 append 令牌的三元组：
 * 观测取样时记录的现 Leader 身份，必须与 append 时刻一致。
 */
struct ObservationBound {
    bool m_bVerifiedByTrustedIngress = false;
    uint64_t m_u64Term = 0;
    uint64_t m_u64LeaderEpoch = 0;
    uint64_t m_u64ConfIndex = 0;
};

/** @brief 单成员观测。 */
struct CapabilityObservation {
    std::string m_strMemberId;
    ProbeOutcome m_eOutcome = ProbeOutcome::kUnknownError;
    /** 回包声明的能力集合。仅在显式域有效时参与判定。 */
    bool m_bExplicitDomain = false;
    std::vector<std::string> m_vDeclaredCapabilities;
    /** 该回包是否显式声明「不支持」。 */
    bool m_bExplicitlyUnsupported = false;
    ObservationBound m_bound;
};

/** @brief 观测的能力结论。四态互不折叠。 */
enum class CapabilityView : uint8_t {
    /** 显式支持（显式域含目标能力）。 */
    kSupported = 0,
    /** 显式不支持（含「成功回包但未声明能力」）。 */
    kUnsupported = 1,
    /** 暂不可达（仅连接拒绝/超时）。 */
    kUnreachable = 2,
    /** 其他不可确认错误（鉴权/身份/协议/解析/未知）。 */
    kInconclusive = 3,
};

/** @brief 观测视图：结论 + 是否可作为该成员的正证据。 */
struct ObservationView {
    CapabilityView m_eView = CapabilityView::kInconclusive;
    /** 绑定有效（可信接入层核验 + 令牌三元组与当前完全一致）。 */
    bool m_bBoundValid = false;
    /** 正证据：绑定有效 且 显式支持。 */
    bool m_bPositive = false;
    /** 否决：绑定有效 且 显式不支持。 */
    bool m_bVetoes = false;
    /** 可豁免的可用性故障：绑定有效 且 连接拒绝/超时。 */
    bool m_bExemptable = false;
};

/**
 * @brief 观测是否绑定到当前待 append 令牌。
 *
 * 要求：可信接入层已核验 + term/leaderEpoch **非零** + 三元组与当前完全相等。
 *
 * confIndex **允许为 0**：播种配置（CLUSTER_NODES，conf_index=0）是合法的已提交身份，
 * 若把 0 一律当「未知」，bootstrap 阶段会永远凑不齐证据。这里只用 term 与 leaderEpoch
 * 判断「未知」，conf_index 只做等式比较。
 * 任何旧 term/旧 epoch/旧配置的观测一律无效（换主后旧采样作废）。
 */
inline bool observationValidFor(const ObservationBound &bound, uint64_t u64TermNow,
                                uint64_t u64LeaderEpochNow, uint64_t u64ConfIndexNow) {
    if (!bound.m_bVerifiedByTrustedIngress) {
        return false;  // 任意字符串不是授权证据；必须经可信接入层核验
    }
    if (bound.m_u64Term == 0 || bound.m_u64LeaderEpoch == 0 ||
        u64TermNow == 0 || u64LeaderEpochNow == 0) {
        return false;  // term/epoch 为 0 表示未知，未知不能与未知相等
    }
    return bound.m_u64Term == u64TermNow && bound.m_u64LeaderEpoch == u64LeaderEpochNow &&
           bound.m_u64ConfIndex == u64ConfIndexNow;
}

/** @brief 把一条观测折算成视图（绑定校验与能力分类分开，避免把「旧」误读成「不支持」）。 */
inline ObservationView viewObservation(const CapabilityObservation &obs, uint64_t u64TermNow,
                                      uint64_t u64LeaderEpochNow, uint64_t u64ConfIndexNow) {
    ObservationView view;
    view.m_bBoundValid =
        observationValidFor(obs.m_bound, u64TermNow, u64LeaderEpochNow, u64ConfIndexNow);
    if (obs.m_eOutcome != ProbeOutcome::kResponded) {
        if (isAvailabilityFailure(obs.m_eOutcome)) {
            view.m_eView = CapabilityView::kUnreachable;
            view.m_bExemptable = view.m_bBoundValid;
        } else {
            view.m_eView = CapabilityView::kInconclusive;
        }
        return view;
    }
    if (obs.m_bExplicitlyUnsupported) {
        view.m_eView = CapabilityView::kUnsupported;
        view.m_bVetoes = view.m_bBoundValid;
        return view;
    }
    if (!obs.m_bExplicitDomain) {
        // 成功回包但未声明能力：旧实现，不是支持（最易把 cv12 节点误判为 cv13 的位置）。
        view.m_eView = CapabilityView::kUnsupported;
        view.m_bVetoes = view.m_bBoundValid;
        return view;
    }
    bool bDeclared = false;
    for (const std::string &strCap : obs.m_vDeclaredCapabilities) {
        if (strCap == kCapabilityLineageWriteV2) {
            bDeclared = true;
            break;
        }
    }
    view.m_eView = bDeclared ? CapabilityView::kSupported : CapabilityView::kUnsupported;
    view.m_bPositive = bDeclared && view.m_bBoundValid;
    view.m_bVetoes = !bDeclared && view.m_bBoundValid;
    return view;
}

// ---------------------------------------------------------------------------
// 证据预算：真实上限，按成员实际执行
// ---------------------------------------------------------------------------

/**
 * @brief 证据预算：**上限即拒绝**，绝不截断后继续。
 *
 * 为什么不能截断：截断会让「第 5 条显式不支持」被静默忽略（fail-open），
 * 也会让第 513 个 voter/learner 根本不参与判定。判据宁可不给结论，也不能少看一条否决。
 * 一条/成员：同一成员出现多条观测直接整次拒绝，不做排序/合并（比较即语义，合并即放水）。
 */
struct EvidenceBudget {
    /** 每个成员只允许一条观测；重复 = 整次拒绝。 */
    static constexpr std::size_t kMaxObservationsPerMember = 1;
    /** 参与判定的成员（voters + learners）上限；超出 = 整次拒绝。 */
    static constexpr std::size_t kMaxMembers = 512;
    /** 观测集合总条数上限；超出 = 整次拒绝。 */
    static constexpr std::size_t kMaxObservationsTotal = 512;
};

/**
 * @brief 严格解析某成员的观测：**恰好一条**且绑定有效。
 *
 * @param nDuplicateOut 该成员出现的观测条数（调用方据此区分「无观测」与「重复」）。
 * @return 仅当恰好一条且绑定有效时返回 true，并填 viewOut。
 */
inline bool resolveObservationStrict(const std::vector<CapabilityObservation> &vObservations,
                                    const std::string &strMemberId, uint64_t u64TermNow,
                                    uint64_t u64LeaderEpochNow, uint64_t u64ConfIndexNow,
                                    ObservationView &viewOut, std::size_t &nDuplicateOut) {
    nDuplicateOut = 0;
    const CapabilityObservation *pFound = nullptr;
    for (const CapabilityObservation &obs : vObservations) {
        if (obs.m_strMemberId != strMemberId) {
            continue;
        }
        ++nDuplicateOut;
        if (nDuplicateOut > EvidenceBudget::kMaxObservationsPerMember) {
            return false;  // 重复观测：交调用方整次拒绝，不挑选、不合并
        }
        pFound = &obs;
    }
    if (pFound == nullptr) {
        return false;
    }
    viewOut = viewObservation(*pFound, u64TermNow, u64LeaderEpochNow, u64ConfIndexNow);
    // 找到一条观测还不够：绑定必须对当前待 append 令牌有效。
    // 换主后残留的旧观测（旧 term/epoch/conf_index 或未经可信接入层核验）在此折算为
    // view.m_bBoundValid=false，必须按「对该成员无有效观测」返回 false，由调用方以
    // kMemberUnobserved 拒绝——既不 veto，也不 inconclusive，更不得进入豁免分支。
    // 计数（nDuplicateOut）仍如实反映实际观测条数，重复预算在调用方照旧生效。
    return viewOut.m_bBoundValid;
}

// ---------------------------------------------------------------------------
// 判据
// ---------------------------------------------------------------------------

/** @brief 门槛结论。 */
enum class GateVerdict : uint8_t {
    /** 满足门槛，可以发起 Raft append（尚未提交）。 */
    kMayAttempt = 0,
    /** 不满足。 */
    kRejected = 1,
};

/** @brief 拒绝原因（如实区分，不折叠）。 */
enum class GateReason : uint8_t {
    kOk = 0,
    kConfUnusable = 1,
    kPendingConf = 2,
    kMemberUnobserved = 3,
    kMemberUnsupported = 4,
    kMemberUnreachable = 5,
    kMemberInconclusive = 6,
    /** 成员数超预算（配置过限）：整次拒绝，不截断后继续。 */
    kConfOverBudget = 7,
    /** 观测集合总条数超预算：整次拒绝。 */
    kObservationsOverBudget = 8,
    /** 同一成员出现多条观测：整次拒绝（不挑选、不合并）。 */
    kObservationDuplicate = 9,
    /** 持久证明自带的成员集超预算或结构非法：整次拒绝，且绝不提供豁免。 */
    kProofUnusable = 10,
};

/** @brief 一次门槛判定的输入（全部由调用方在持锁/取样后填入）。 */
struct GateInput {
    CommittedConf m_conf;
    Inflight m_inflight;
    /** 当前待 append 令牌。 */
    uint64_t m_u64TermNow = 0;
    uint64_t m_u64LeaderEpochNow = 0;
    /** 观测集合（可含同一成员多条，受预算截断）。 */
    std::vector<CapabilityObservation> m_vObservations;
    /** 已 applied 的持久证明（初次激活时 m_bApplied=false）。 */
    AppliedProof m_proof;
};

/** @brief 逐成员判定结果。 */
struct MemberGate {
    std::string m_strMemberId;
    CapabilityView m_eView = CapabilityView::kInconclusive;
    bool m_bExempted = false;
};

/** @brief 判定结果。m_vMembers 只列已判定成员（豁免者为 kUnreachable + m_bExempted）。 */
struct GateResult {
    GateVerdict m_eVerdict = GateVerdict::kRejected;
    GateReason m_eReason = GateReason::kOk;
    std::string m_strFirstFailedMember;
    std::vector<MemberGate> m_vMembers;
};

/**
 * @brief 门槛判定（初次激活与激活后共用一套最保守次序）。
 *
 * 次序（第一项失败即返回，互不掩盖）：
 *   1) 提交配置合法（含 committed_index == conf_index）。
 *   2) 无在途配置。
 *   3) 证明是否覆盖当前提交配置（已 applied + 同配置 + 显式域）。
 *   4) 显式不支持 → 拒绝（任何成员）。
 *   5) 其他不可确认错误 → 拒绝（不豁免）。
 *   6) 暂不可达 → 仅当 (3) 成立时可豁免；否则拒绝。
 *   7) 其余成员必须为绑定有效的显式支持（正证据）。
 *
 * 说明：(3) 不比较现任 term/epoch——换主不废证明；但 (7) 的正证据必须绑定**当前**令牌，
 * 因此「原 term 41 已激活、现 term 42 同配置新 Leader」时：
 *   - 若全员已重新绑定取样并支持 → kMayAttempt（只是可以尝试 append，尚未提交）；
 *   - 若有成员暂不可达 → 证明覆盖该配置，故豁免 → kMayAttempt（这是用户批准的行为）；
 *   - 若成员显式不支持 / 旧采样 / 无观察 → 拒绝。
 *
 * 本函数**不**计算任何 quorum：多数由 Raft 自己确认；capability 只是单点能力声明。
 */
inline GateResult evaluateGate(const GateInput &input) {
    GateResult result;
    result.m_eReason = GateReason::kOk;

    // ---- 第 0 步：只看规模，不看内容。任何结构校验（O(n^2)）与 canonical copy 都在其后。----
    // 截断（例如 resize）等于把第 N+1 个 voter/learner 从判定里删掉，属 fail-open。
    const std::size_t nVoters = input.m_conf.m_vVoters.size();
    const std::size_t nLearners = input.m_conf.m_vLearners.size();
    if (nVoters > EvidenceBudget::kMaxMembers ||
        nLearners > EvidenceBudget::kMaxMembers - nVoters) {
        result.m_eReason = GateReason::kConfOverBudget;
        return result;
    }
    if (input.m_vObservations.size() > EvidenceBudget::kMaxObservationsTotal) {
        result.m_eReason = GateReason::kObservationsOverBudget;
        return result;
    }
    // 证明的规模也要在 copy/scan 之前定界：证明同样是外部输入，不能先校验后定界。
    if (input.m_proof.m_vVoters.size() > EvidenceBudget::kMaxMembers ||
        input.m_proof.m_vLearners.size() >
            EvidenceBudget::kMaxMembers - input.m_proof.m_vVoters.size()) {
        result.m_eReason = GateReason::kProofUnusable;
        return result;
    }

    // ---- 第 1 步：结构/语义校验（此时规模已被上界约束）----
    std::string strConfError;
    if (!isValidCommittedConf(input.m_conf, &strConfError)) {
        result.m_eReason = GateReason::kConfUnusable;
        return result;
    }
    if (input.m_inflight.m_bActiveUncommitted) {
        result.m_eReason = GateReason::kPendingConf;
        return result;
    }
    // 证明结构与配置同口径；证明非法只是**不能豁免**，不单独改变结论，
    // 但记录原因以便调用方发现问题（proofCoversCommittedConf 内部已严格拒绝非法证明）。
    const bool bProofWellFormed = isWellFormedRoleSets(input.m_proof.m_vVoters,
                                                        input.m_proof.m_vLearners);

    const bool bProofCovers =
        bProofWellFormed && proofCoversCommittedConf(input.m_proof, input.m_conf);

    // canonical copy：只在这里排序，判定不再依赖输入顺序；不裁掉任何成员。
    std::vector<std::string> vMembers = input.m_conf.m_vVoters;
    vMembers.insert(vMembers.end(), input.m_conf.m_vLearners.begin(),
                    input.m_conf.m_vLearners.end());
    for (std::size_t i = 0; i < vMembers.size(); ++i) {
        for (std::size_t j = i + 1; j < vMembers.size(); ++j) {
            if (vMembers[j] < vMembers[i]) {
                std::swap(vMembers[i], vMembers[j]);
            }
        }
    }

    // 逐节点扫描：观测条数超预算在任何结论之前先拒绝。
    std::vector<ObservationView> vViews;
    std::vector<bool> vObserved;
    for (const std::string &strMemberId : vMembers) {
        ObservationView view;
        std::size_t nDuplicate = 0;
        const bool bObserved = resolveObservationStrict(
            input.m_vObservations, strMemberId, input.m_u64TermNow, input.m_u64LeaderEpochNow,
            input.m_conf.m_u64ConfIndex, view, nDuplicate);
        if (nDuplicate > EvidenceBudget::kMaxObservationsPerMember) {
            result.m_eReason = GateReason::kObservationDuplicate;
            result.m_strFirstFailedMember = strMemberId;
            return result;
        }
        vViews.push_back(view);
        vObserved.push_back(bObserved);
    }

    // 1) 显式不支持优先否决。
    for (std::size_t i = 0; i < vMembers.size(); ++i) {
        if (vObserved[i] && vViews[i].m_bVetoes) {
            result.m_eReason = GateReason::kMemberUnsupported;
            result.m_strFirstFailedMember = vMembers[i];
            return result;
        }
    }
    // 2) 其他不可确认错误：不豁免。
    for (std::size_t i = 0; i < vMembers.size(); ++i) {
        if (vObserved[i] && vViews[i].m_eView == CapabilityView::kInconclusive) {
            result.m_eReason = GateReason::kMemberInconclusive;
            result.m_strFirstFailedMember = vMembers[i];
            return result;
        }
    }
    // 3) 暂不可达：仅当证明覆盖当前提交配置**且**该观测本身可豁免（绑定有效）时豁免。
    //    vObserved 已要求绑定有效（见 resolveObservationStrict），此处再显式要求
    //    m_bExemptable，避免「仅把 m_bExempted 存 false 却仍走 kMayAttempt」的漏洞：
    //    不可豁免或证明不覆盖时直接拒绝，绝不放行。
    for (std::size_t i = 0; i < vMembers.size(); ++i) {
        if (!vObserved[i] || vViews[i].m_eView != CapabilityView::kUnreachable) {
            continue;
        }
        if (!bProofCovers || !vViews[i].m_bExemptable) {
            result.m_eReason = GateReason::kMemberUnreachable;
            result.m_strFirstFailedMember = vMembers[i];
            return result;
        }
        MemberGate gate;
        gate.m_strMemberId = vMembers[i];
        gate.m_eView = CapabilityView::kUnreachable;
        gate.m_bExempted = true;
        result.m_vMembers.push_back(gate);
    }
    // 4) 其余成员必须是绑定有效的显式支持。
    for (std::size_t i = 0; i < vMembers.size(); ++i) {
        if (vObserved[i] && vViews[i].m_eView == CapabilityView::kUnreachable) {
            continue;  // 已在 3) 登记（豁免或已返回）
        }
        if (!vObserved[i] || !vViews[i].m_bPositive) {
            result.m_eReason = GateReason::kMemberUnobserved;
            result.m_strFirstFailedMember = vMembers[i];
            return result;
        }
        MemberGate gate;
        gate.m_strMemberId = vMembers[i];
        gate.m_eView = CapabilityView::kSupported;
        result.m_vMembers.push_back(gate);
    }
    result.m_eVerdict = GateVerdict::kMayAttempt;
    result.m_eReason = GateReason::kOk;
    return result;
}

/**
 * @brief 成员变更：新 conf_index 下证明必然失效，必须重新取证。
 *
 * 独立条件：集合相同但索引不同同样需要重绑定（不能沿用旧证明）。
 * 本域只回答「是否必须重绑定」，不制定重绑定策略。
 */
inline bool requiresRebind(const AppliedProof &proof, const CommittedConf &newConf) {
    // proofCoversCommittedConf 已包含 conf_index 相等与成员集相等：集合相同但索引不同同样失效。
    return !proofCoversCommittedConf(proof, newConf);
}

// ---------------------------------------------------------------------------
// 未接入声明
// ---------------------------------------------------------------------------
// 本文件未接入任何生产路径：未改 CMake/command/raft/proto/MetaState，未注册命令，
// 未改全局最高版本或上报，未实现 Raft append 竞态、崩溃恢复、远端身份校验、快照携带证明，
// 也未实现成员变更后的重绑定策略。本轮未编译、未测试。

}  // namespace sp::engine::lineage_activation
