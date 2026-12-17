/**
 * @file engine_workflow.cpp
 * @brief 质检与训练工作流的 HTTP 侧处理：配置、状态流转与证据读取。
 *
 * 约束：
 *   - 角色与会话判定只依赖 (project, user, session, now)，与工作流类型无关。
 *   - 配置补丁按白名单、类型与范围校验，apply 侧按同一 helper 复检。
 *   - 证据正文按摘要索引逐文件校验后才交付，缺失或不符一律拒绝。
 */

#include "engine/distributed_engine.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <unistd.h>
#include "common/crypto.h"
#include "common/fsutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/permissions.h"
#include "common/timeutil.h"
#include "engine/annotationrec.h"
#include "engine/lineage.h"
#include "engine/lineage_adapters.h"
#include "engine/lineage_store.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/webrecord.h"
#include "engine/workflow.h"

namespace sp::engine {
namespace {
EngineResult workflowError(int nStatus, const std::string &strCode, const std::string &strMessage) {
    return {nStatus, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
}

std::string roundPrefix(const Json &jsFlow) {
    return "quality/round/" + encodeSegment(jsFlow.value("project_id", "")) +
        encodeSegment(jsFlow.value("package_id", "")) +
        encodeSegment(std::to_string(jsFlow.value("episode_index", uint64_t{0})));
}
// 单集质检报告的包内路径：序号补零到 6 位。
std::string qcEpisodeReportPath(uint64_t u64Episode) {
    std::string strPath = std::to_string(u64Episode);
    if (strPath.size() < 6) strPath.insert(0, 6 - strPath.size(), '0');
    return "qc/episodes/" + strPath + ".json";
}
// 把标量转成规范文本：整数取十进制，字符串原样；其它类型返回空串。
//
// 报告身份与任务冻结值来自不同序列化路径（数字/字符串），按文本比较避免同值被判不等。
std::string scalarText(const Json &jsValue) {
    if (jsValue.is_number_unsigned()) return std::to_string(jsValue.get<uint64_t>());
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        return i64Value < 0 ? std::string() : std::to_string(i64Value);
    }
    if (jsValue.is_string()) return jsValue.get<std::string>();
    return {};
}
// 从任务冻结字段拼出 schema=2 报告的期望值。
//
// - flow 只补任务未冻结的两项：提交时的 raw 摘要与标注版本；读取失败按不可得处理。
// - 能力集合来自 required_capabilities：任务未声明时集合为空，校验不额外限制版本。
workflow::MmReportExpectation mmReportExpectation(const Json &jsTask, uint64_t u64Episode,
                                                  const Json &jsParameters, const Json &jsFlow) {
    workflow::MmReportExpectation expect;
    const Json &jsMode = jsTask.value("quality_mode", Json());
    expect.m_bQualityMode = jsMode.is_string() && !jsMode.get<std::string>().empty();
    expect.m_strMode = jsTask.value("quality_mode", "");
    expect.m_strSchemaVersion = jsTask.value("quality_report_schema_version", "");
    expect.m_strProjectId = jsTask.value("project_id", "");
    expect.m_strPackageId = jsTask.value("source_package_id", "");
    expect.m_strEpisodeIndex = std::to_string(u64Episode);
    expect.m_strSubmissionId = jsParameters.value("submission_id", "");
    expect.m_strRound = scalarText(jsParameters.value("workflow_round", Json()));
    expect.m_strGeneration = scalarText(jsTask.value("quality_generation", Json()));
    expect.m_strAttempt = scalarText(jsTask.value("quality_attempt", Json()));
    expect.m_strTaskId = jsTask.value("task_id", "");
    // 冻结配置身份：任务顶层优先；旧任务把摘要放在 parameters 时回退读取。
    expect.m_strConfigId = jsTask.value("quality_config_id", "");
    expect.m_strConfigDigest = jsTask.value("quality_config_digest", "");
    if (expect.m_strConfigId.empty())
        expect.m_strConfigId = jsParameters.value("quality_config_id", "");
    if (expect.m_strConfigDigest.empty())
        expect.m_strConfigDigest = jsParameters.value("quality_config_digest", "");
    expect.m_strRawVersion = scalarText(jsTask.value("source_version", Json()));
    expect.m_strRawDigest = jsFlow.value("raw_digest", "");
    // 派生输入：提交时冻结在任务参数；不可得时保持空串（报告字段仍要求非空）。
    expect.m_strDerivedVersion = scalarText(jsParameters.value("derived_version", Json()));
    expect.m_strDerivedDigest = jsParameters.value("derived_digest", "");
    expect.m_strAnnotationVersion = scalarText(jsFlow.value("annotation_version", Json()));
    expect.m_strAnnotationDigest = jsParameters.value("annotation_digest", "");
    const Json jsCapabilities = jsTask.value("required_capabilities", Json::object());
    for (const Json &jsVersion : jsCapabilities.value("qc_rule_versions", Json::array()))
        if (jsVersion.is_string() && !jsVersion.get<std::string>().empty())
            expect.m_setRuleVersions.insert(jsVersion.get<std::string>());
    for (const Json &jsVersion : jsCapabilities.value("extractor_versions", Json::array()))
        if (jsVersion.is_string() && !jsVersion.get<std::string>().empty())
            expect.m_setExtractorVersions.insert(jsVersion.get<std::string>());
    for (const Json &jsVersion :
         jsCapabilities.value("config_contract_versions", Json::array()))
        if (jsVersion.is_string() && !jsVersion.get<std::string>().empty())
            expect.m_setContractVersions.insert(jsVersion.get<std::string>());
    // 契约 1 的冻结配置：把逐路/逐规则覆盖要求带进报告校验。
    const Json jsFrozenConfig = jsParameters.value("quality_config", Json());
    if (jsFrozenConfig.is_object() &&
        jsFrozenConfig.value("config_contract_version", "") == "1") {
        expect.m_bConfigCoverage = true;
        const Json jsLayout = jsFrozenConfig.value("layout", Json::object());
        for (const Json &jsCamera : jsLayout.value("cameras", Json::array())) {
            if (!jsCamera.is_object()) continue;
            const std::string strRole = jsCamera.value("role", "");
            if (strRole.empty() || !jsCamera.value("required", false)) continue;
            expect.m_mapRequiredCoverage["cameras/" + strRole] = "MM-C01";
        }
        if (jsLayout.value("arms", Json()).is_object()) {
            for (auto iterSide = jsLayout["arms"].begin(); iterSide != jsLayout["arms"].end();
                 ++iterSide)
                expect.m_mapRequiredCoverage["arm/" + iterSide.key()] = "MM-J01";
        }
        if (jsLayout.value("grippers", Json()).is_object()) {
            for (auto iterSide = jsLayout["grippers"].begin();
                 iterSide != jsLayout["grippers"].end(); ++iterSide)
                expect.m_mapRequiredCoverage["gripper/" + iterSide.key()] = "MM-G01";
        }
    }
    return expect;
}
// 把质检版本清单整理成证据校验上下文。
//
// - 持久化的清单条目只带 blob_id，大小与摘要取 Blob 对象元数据（与 getVersion 展示一致）。
// - 未提交或对象缺失的条目仍登记路径，但标记不可用：证据引用在核验时会被拒绝。
void fillManifestEvidence(MetaState &meta, const Json &jsManifest,
                          workflow::MmEvidenceExpectation &expect) {
    for (const Json &jsEntry : jsManifest.value("entries", Json::array())) {
        const std::string strBlob = jsEntry.value("blob_id", "");
        if (strBlob.empty()) continue;
        expect.m_setManifestBlobIds.insert(strBlob);
        const auto optObject = meta.getObject(strBlob);
        if (optObject.has_value() && optObject->m_eState == ObjectState::kCommitted)
            expect.m_setCommittedBlobIds.insert(strBlob);
        const std::string strPath = jsEntry.value("path", "");
        if (strPath.empty()) continue;
        workflow::QcManifestEntry entry;
        entry.m_strPath = strPath;
        entry.m_strBlobId = strBlob;
        if (optObject.has_value()) {
            entry.m_strSha256 = optObject->m_strSha256;
            entry.m_u64Size = optObject->m_u64Size;
            entry.m_bCommitted = optObject->m_eState == ObjectState::kCommitted;
        }
        expect.m_mapEntries[strPath] = entry;
    }
}
// 取流转当前任务冻结的项目配置正文；旧任务没有正文时返回空对象。
//
// 审核的定义绑定摘要只来自冻结正文：读任务记录失败时不伪造配置，摘要按空集合计算。
Json frozenQualityConfig(MetaState &meta, const Json &jsFlow) {
    const std::string strTaskId = jsFlow.value("task_id", "");
    if (strTaskId.empty()) return Json::object();
    Json jsTask;
    try {
        jsTask = workflow::read(meta, keyConversion(strTaskId));
    } catch (const std::exception &) {
        return Json::object();
    }
    if (!jsTask.is_object()) return Json::object();
    return jsTask.value("parameters", Json::object()).value("quality_config", Json::object());
}
void saveFlow(std::vector<MetaState::RawWrite> &vWrites, const std::string &strKey, const Json &jsFlow) {
    workflow::put(vWrites, strKey, jsFlow);
    workflow::put(vWrites, roundPrefix(jsFlow) + encodeSegment(std::to_string(jsFlow.value("round", uint64_t{0}))), jsFlow);
}
std::string snapshotPrefix(const std::string &strProject) { return "training/snapshot/" + encodeSegment(strProject); }
std::string snapshotKey(const std::string &strProject, const std::string &strId) { return snapshotPrefix(strProject) + encodeSegment(strId); }
// 方案 D：证据正文独立键；主记录只留摘要索引，list/get 不再拖动大字段。
std::string evidenceKey(const std::string &strProject, const std::string &strId) {
    return "training/snapshot-evidence/" + encodeSegment(strProject) + encodeSegment(strId);
}
bool validWorkflowInput(const Json &jsInput) {
    if (!jsInput.is_object()) return false;
    for (const char *szField : {"package_id", "snapshot_id", "user_id", "target_project_id", "state", "cursor", "task_id", "scene_id", "robot_id", "collection_batch_id", "decision", "reason", "lease_token", "assignee_id", "name", "config_id", "config_digest", "empty_event_basis", "must_handle", "rule"})
        if (jsInput.contains(szField) && !jsInput[szField].is_string()) return false;
    for (const char *szField : {"episode_index", "round", "expected_revision", "limit", "generation"})
        if (jsInput.contains(szField) && (!jsInput[szField].is_number_integer() || jsInput[szField].get<int64_t>() < 0)) return false;
    for (const char *szField : {"mine", "unassigned", "eligible", "disabled", "admin"})
        if (jsInput.contains(szField) && !jsInput[szField].is_boolean()) return false;
    for (const char *szField : {"members", "permissions", "issue_resolutions", "return_issues", "event_confirmations", "rule_resolutions"})
        if (jsInput.contains(szField) && !jsInput[szField].is_array()) return false;
    for (const char *szField : {"rework", "evidence", "selection", "qc_ref", "config"})
        if (jsInput.contains(szField) && !jsInput[szField].is_object()) return false;
    const Json jsEvidence = jsInput.value("evidence", Json::object());
    for (const char *szField : {"outcome", "control_mode", "instruction", "instruction_english", "instruction_source", "collection_batch_id", "robot_id", "task_id", "scene_id", "replay_status", "verified_by", "verified_at", "annotation_digest"})
        if (jsEvidence.contains(szField) && !jsEvidence[szField].is_string()) return false;
    for (const char *szField : {"english_verified", "conflicting_control"}) if (jsEvidence.contains(szField) && !jsEvidence[szField].is_boolean()) return false;
    if (jsEvidence.contains("control_evidence") && !jsEvidence["control_evidence"].is_array()) return false;
    for (const Json &jsProof : jsEvidence.value("control_evidence", Json::array())) {
        if (!jsProof.is_object()) return false;
        for (const char *szField : {"package_id", "path", "coverage"}) if (!jsProof.value(szField, Json()).is_string()) return false;
        if (!jsProof.value("version", Json()).is_number_integer() || jsProof["version"].get<int64_t>() < 1) return false;
    }
    for (const Json &jsMember : jsInput.value("members", Json::array())) {
        if (!jsMember.is_object() || !jsMember.value("package_id", Json()).is_string() || !jsMember.value("episode_index", Json()).is_number_integer() || jsMember["episode_index"].get<int64_t>() < 0) return false;
    }
    const Json jsRework = jsInput.value("rework", Json::object());
    if (jsRework.contains("summary") && !jsRework["summary"].is_string()) return false;
    if (jsRework.contains("responses") && !jsRework["responses"].is_array()) return false;
    for (const Json &jsResponse : jsRework.value("responses", Json::array())) if (!jsResponse.is_object() || !jsResponse.value("issue_id", Json()).is_string() || !jsResponse.value("response", Json()).is_string()) return false;
    for (const char *szField : {"issue_resolutions", "return_issues"}) for (const Json &jsIssue : jsInput.value(szField, Json::array())) {
        if (!jsIssue.is_object() || !jsIssue.value("reason", Json()).is_string()) return false;
        for (const char *szString : {"issue_id", "status", "event_id"}) if (jsIssue.contains(szString) && !jsIssue[szString].is_string()) return false;
        if (jsIssue.contains("t_us") && (!jsIssue["t_us"].is_number_integer() || jsIssue["t_us"].get<int64_t>() < 0)) return false;
    }
    return true;
}
// 读取非负整数；缺省、浮点、布尔、字符串与负数一律返回 nullopt。
std::optional<uint64_t> nonNegativeUint(const Json &jsValue) {
    if (jsValue.is_number_unsigned()) return jsValue.get<uint64_t>();
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value < 0) return std::nullopt;
        return static_cast<uint64_t>(i64Value);
    }
    return std::nullopt;
}
// 报告是否把该问题标记为可接受限制（§8.1）。
bool issueAllowsAcceptedLimitation(const Json &jsIssue) {
    if (!jsIssue.is_object()) return false;
    const Json jsFlag = jsIssue.value("acceptable_limitation", Json());
    return jsFlag.is_boolean() && jsFlag.get<bool>();
}
// 硬拒绝、身份/摘要与配置类问题不能被“限制”换取批准。
//
// - R15：完整性硬拒绝；R21：QC 依据过期或摘要/身份不匹配。
// - 报告可用 hard_reject / identity_error / config_error 或 category/class 显式标注同类。
bool issueForbidsAcceptedLimitation(const Json &jsIssue) {
    if (!jsIssue.is_object()) return true;
    const Json jsRule = jsIssue.value("rule", Json());
    const std::string strRule =
        jsRule.is_string() ? jsRule.get<std::string>() : std::string();
    if (strRule.starts_with("R15") || strRule.starts_with("R21")) return true;
    for (const char *szFlag : {"hard_reject", "identity_error", "config_error"}) {
        const Json jsFlag = jsIssue.value(szFlag, Json());
        if (jsFlag.is_boolean() && jsFlag.get<bool>()) return true;
    }
    const Json jsCategoryValue =
        jsIssue.contains("category") ? jsIssue["category"] : jsIssue.value("class", Json());
    const std::string strCategory =
        jsCategoryValue.is_string() ? jsCategoryValue.get<std::string>() : std::string();
    return strCategory == "hard_reject" || strCategory == "identity" ||
           strCategory == "config";
}
// 校验可接受限制的必填字段；证据 Blob 是否在质检版本清单内由调用方另行核验。
std::string validateAcceptedLimitationFields(const Json &jsResolution) {
    std::optional<uint64_t> optStart;
    std::optional<uint64_t> optEnd;
    const Json jsWindow = jsResolution.value("window_us", Json());
    if (jsWindow.is_array() && jsWindow.size() == 2) {
        optStart = nonNegativeUint(jsWindow[0]);
        optEnd = nonNegativeUint(jsWindow[1]);
    }
    if (!optStart.has_value() || !optEnd.has_value() || *optStart >= *optEnd)
        return "可接受限制必须提供 [起, 止) 两整数组成的 window_us";
    for (const char *szField : {"confirmed_facts", "unknown_facts"}) {
        const Json jsFacts = jsResolution.value(szField, Json());
        if (!jsFacts.is_array() || jsFacts.empty())
            return std::string("可接受限制必须提供非空 ") + szField;
        for (const Json &jsFact : jsFacts) {
            if (!jsFact.is_string() || jsFact.get<std::string>().empty())
                return std::string("可接受限制的 ") + szField + " 每项必须是非空字符串";
        }
    }
    const std::string strReason = jsResolution.value("reason", std::string());
    if (strReason.empty()) return "可接受限制必须填写理由";
    if (strReason.size() > 4096) return "可接受限制的理由最长4096字节";
    const Json jsEvidence = jsResolution.value("evidence", Json());
    if (!jsEvidence.is_array() || jsEvidence.empty()) return "可接受限制必须引用质检结果内的证据";
    for (const Json &jsItem : jsEvidence) {
        if (!jsItem.is_object()) return "可接受限制的每条证据必须是对象";
        // 新版证据是 path + sha256 + size（前端拿不到 blob_id）；旧报告仍可提交 blob_id。
        const std::string strBlob = jsItem.value("blob_id", std::string());
        if (!strBlob.empty()) {
            if (jsItem.contains("path") && !jsItem["path"].is_string())
                return "可接受限制证据的 path 必须是字符串";
            continue;
        }
        const std::string strPath = jsItem.value("path", std::string());
        if (strPath.empty()) return "可接受限制的每条证据必须带 blob_id 或 path";
        const std::string strSha = jsItem.value("sha256", std::string());
        if (strSha.empty()) return "可接受限制的 path 证据必须声明 sha256";
        if (!nonNegativeUint(jsItem.value("size", Json())).value_or(0))
            return "可接受限制的 path 证据必须声明正整数 size";
    }
    const Json jsTrainingImpact = jsResolution.value("training_impact", Json());
    if (!jsTrainingImpact.is_string() || jsTrainingImpact.get<std::string>().empty())
        return "可接受限制必须说明对训练用途的影响";
    return {};
}
// 限制依据与问题事实的共同事实校验；返回空串表示一致。
//
// - 请求声称的 unknown_facts 必须是该问题 unknown_facts 的子集：凭空补事实等于用
//   不存在的不确定性换取批准。
// - 问题的 training_impact 已标 blocks 时，限制必须显式写 blocks：把阻断训练的问题
//   标成可交付而请求里写 none，训练侧会拿错结论。
// - 问题事实缺 unknown_facts/training_impact 键时不做该向校验（旧报告没有这些字段）。
std::string limitationFactsError(const Json &jsResolution, const Json &jsIssueFact) {
    const Json jsIssueUnknown = jsIssueFact.value("unknown_facts", Json());
    if (jsIssueUnknown.is_array()) {
        std::set<std::string> setKnown;
        for (const Json &jsItem : jsIssueUnknown)
            if (jsItem.is_string()) setKnown.insert(jsItem.get<std::string>());
        for (const Json &jsItem : jsResolution.value("unknown_facts", Json::array())) {
            if (!jsItem.is_string()) continue;
            if (!setKnown.contains(jsItem.get<std::string>()))
                return "可接受限制的 unknown_facts 不在问题事实内："
                       + jsItem.get<std::string>();
        }
    }
    const Json jsIssueImpact = jsIssueFact.value("training_impact", Json());
    if (jsIssueImpact.is_string() &&
        jsIssueImpact.get<std::string>() == "blocks" &&
        jsResolution.value("training_impact", std::string()) != "blocks")
        return "该问题阻断训练，可接受限制必须如实说明训练影响";
    return {};
}
std::string permissionForOperation(const std::string &strOperation) {
    // 破坏性/全局性操作（配置更新、清单彻底清除）必须管理员，先于 snapshot- 前缀规则。
    if (strOperation == "config-update" || strOperation == "snapshot-purge") return "admin";
    // 项目质量配置与激活只属于管理员；读写都不下放给项目普通成员。
    if (strOperation.rfind("project-config-", 0) == 0 ||
        strOperation == "activation-set" || strOperation == "activation-get") return "admin";
    // 显式复检改变检查代次与任务身份，只允许项目管理员发起。
    if (strOperation == "recheck") return "admin";
    if (strOperation == "enable" || strOperation == "backfill" || strOperation.rfind("user-", 0) == 0) return "admin";
    if (strOperation.rfind("snapshot-", 0) == 0 || strOperation == "training-list") return "training.deliver";
    if (strOperation == "rework" || strOperation == "escalate" || strOperation == "evidence-save") return "annotation.edit";
    if (strOperation == "list" || strOperation == "get" || strOperation == "history" ||
        strOperation == "issues" || strOperation == "capability") return "data.read";
    return "quality.review";
}

// ---- QC Worker presence advisory（进程内，仅观察本 Leader 的 claim 轮询） ----
constexpr int64_t kWorkerPresenceWindowMs = 300 * 1000;
constexpr size_t kWorkerPresenceMaxEntries = 256;
constexpr size_t kWorkerPresenceMaxWorkerIdBytes = 128;
constexpr size_t kWorkerPresenceMaxDeclarationBytes = 16 * 1024;

int64_t workerPresenceNowMs(const std::function<int64_t()> &fnNowMs) {
    if (fnNowMs) return fnNowMs();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
Json workerPresenceBase() {
    return {{"scope", "leader_local"},
            {"source", "claim_poll"},
            {"self_reported", true},
            {"authoritative", false},
            {"window_seconds", 300},
            {"observed_workers", nullptr},
            {"compatible_workers", nullptr}};
}
}

void DistributedEngine::purgeExpiredWorkerPresenceLocked(int64_t i64NowMs) {
    const int64_t i64Oldest = i64NowMs - kWorkerPresenceWindowMs;
    for (auto iter = m_qualityWorkerPresence.m_map.begin();
         iter != m_qualityWorkerPresence.m_map.end();) {
        if (iter->second.m_i64LastSeenMs < i64Oldest)
            iter = m_qualityWorkerPresence.m_map.erase(iter);
        else
            ++iter;
    }
}

void DistributedEngine::observeQualityWorkerClaim(const std::string &strProjectId,
                                                  const std::string &strWorkerId,
                                                  const Json &jsCapabilities,
                                                  uint64_t u64LeaderTerm) {
    if (strWorkerId.empty()) return;
    QualityWorkerPresenceRegistry &registry = m_qualityWorkerPresence;
    std::lock_guard<std::mutex> lkGuard(registry.m_mtx);
    const int64_t i64NowMs = workerPresenceNowMs(registry.m_fnNowMsForTest);
    if (u64LeaderTerm < registry.m_u64LeaderTerm) return;
    if (u64LeaderTerm != registry.m_u64LeaderTerm) {
        registry.m_map.clear();
        registry.m_u64LeaderTerm = u64LeaderTerm;
        registry.m_i64PartialUntilMs = 0;
    }
    purgeExpiredWorkerPresenceLocked(i64NowMs);
    if (strWorkerId.size() > kWorkerPresenceMaxWorkerIdBytes) {
        registry.m_i64PartialUntilMs = i64NowMs + kWorkerPresenceWindowMs;
        return;
    }
    const bool bDeclared = jsCapabilities.is_object();
    const bool bUsableDeclaration =
        bDeclared && dumpJson(jsCapabilities).size() <= kWorkerPresenceMaxDeclarationBytes;
    if (bDeclared && !bUsableDeclaration) {
        // 超出单次声明上限：不能把它当成兼容，也不能让计数声称完整。
        registry.m_i64PartialUntilMs = i64NowMs + kWorkerPresenceWindowMs;
    }
    const std::pair<std::string, std::string> key{strProjectId, strWorkerId};
    const auto iterEntry = registry.m_map.find(key);
    if (iterEntry != registry.m_map.end()) {
        iterEntry->second.m_i64LastSeenMs = i64NowMs;
        // 以最近一次轮询声明为准：无能力声明/超限声明都不兼容；Worker 停止轮询时
        // 记录本身保留到 300s 窗口过期，而不是每轮都要求重新声明。
        iterEntry->second.m_bDeclared = bUsableDeclaration;
        iterEntry->second.m_jsCapabilities =
            bUsableDeclaration ? jsCapabilities : Json();
        return;
    }
    if (registry.m_map.size() >= kWorkerPresenceMaxEntries) {
        registry.m_i64PartialUntilMs = i64NowMs + kWorkerPresenceWindowMs;
        return;
    }
    QualityWorkerPresenceEntry entry;
    entry.m_i64LastSeenMs = i64NowMs;
    entry.m_bDeclared = bUsableDeclaration;
    if (bUsableDeclaration) entry.m_jsCapabilities = jsCapabilities;
    registry.m_map.emplace(key, std::move(entry));
}

Json DistributedEngine::qualityWorkerPresenceAdvisory(
    const std::string &strProjectId, bool bLocalLeader, uint64_t u64LeaderTerm,
    const Json &jsRequiredCapabilities) {
    Json jsOut = workerPresenceBase();
    if (!bLocalLeader) return jsOut;
    QualityWorkerPresenceRegistry &registry = m_qualityWorkerPresence;
    std::lock_guard<std::mutex> lkGuard(registry.m_mtx);
    const int64_t i64NowMs = workerPresenceNowMs(registry.m_fnNowMsForTest);
    if (u64LeaderTerm < registry.m_u64LeaderTerm) return jsOut;
    if (u64LeaderTerm != registry.m_u64LeaderTerm) {
        registry.m_map.clear();
        registry.m_u64LeaderTerm = u64LeaderTerm;
        registry.m_i64PartialUntilMs = 0;
    }
    purgeExpiredWorkerPresenceLocked(i64NowMs);
    // 曾因条目/声明上限丢弃过活跃观测：在窗口内不得声称计数完整。
    if (i64NowMs < registry.m_i64PartialUntilMs) return jsOut;
    uint64_t u64Observed = 0;
    uint64_t u64Compatible = 0;
    const bool bHaveConfig = jsRequiredCapabilities.is_object() &&
                             !jsRequiredCapabilities.empty();
    for (const auto &[key, entry] : registry.m_map) {
        if (key.first != strProjectId) continue;
        ++u64Observed;
        if (bHaveConfig && entry.m_bDeclared &&
            conversionCapabilitiesMatch(jsRequiredCapabilities, entry.m_jsCapabilities)) {
            ++u64Compatible;
        }
    }
    jsOut["observed_workers"] = u64Observed;
    if (bHaveConfig) jsOut["compatible_workers"] = u64Compatible;
    return jsOut;
}

bool DistributedEngine::workflowActorAllowed(const std::string &strProjectId, const std::string &strUserId,
                                             const std::string &strSessionDigest, const std::string &strPermission,
                                             int64_t i64NowMs) {
    Metrics::instance().increment("sp_workflow_actor_checks_total");
    const auto optUser = loadUserById(strUserId);
    if (!optUser.has_value() || optUser->m_bDisabled || strSessionDigest.empty()) return false;
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyWebSession(strSessionDigest));
    if (!optRaw.has_value()) return false;
    const auto optSession = decodeWebSession(*optRaw);
    // apply/复制路径只复核记录自带的绝对期限（命令携带时间），保持历史日志与混合版本
    // 重放的确定性；闲置期限与存量 absolute=0 的补界判定在 HTTP 入口的 webSession，
    // 这里不读本机配置。0 表示存量记录，不当作已过期（旧记录语义不变）。
    if (!optSession.has_value() || optSession->m_strUserId != strUserId ||
        optSession->m_bRevoked ||
        (i64NowMs > 0 && optSession->i64AbsoluteExpiresMs > 0 &&
         optSession->i64AbsoluteExpiresMs <= i64NowMs) ||
        sessionCredentialRevoked(*optSession)) {
        return false;
    }
    if (optUser->m_bAdmin) return strProjectId.empty() || m_meta->getProjectRecord(strProjectId).has_value();
    if (strPermission == "admin") return false;
    const auto optGrant = m_meta->getGeneric(MetaState::cfMeta(), keyUserProject(strUserId, strProjectId));
    if (!optGrant.has_value()) return false;
    const auto optProject = decodeUserProject(*optGrant);
    return optProject.has_value() && hasProjectPermission(projectPermissions(optProject->m_jsPermissions, optProject->m_bCanWrite), strPermission);
}

Json DistributedEngine::verifyWorkflowQc(const Json &jsTask, const std::string &strResultPackage,
                                     uint64_t u64ResultVersion,
                                     const std::string &strReportedConverter) {
    const std::string strProject = jsTask.value("project_id", "");
    const Json jsParameters = jsTask.value("parameters", Json::object());
    const Json jsEpisodes = jsParameters.value("episodes", Json::array());
    if (jsEpisodes.size() != 1 || !jsEpisodes[0].is_number_unsigned()) throw std::runtime_error("检查任务目标不明确");
    const uint64_t u64Episode = jsEpisodes[0].get<uint64_t>();
    const auto optVersion = m_meta->getPackageVersion(strResultPackage, u64ResultVersion);
    if (!optVersion.has_value()) throw std::runtime_error("检查结果版本不存在");
    const Json jsVersion = parseJsonStrict(*optVersion, "QC version");
    const Json jsSource = jsVersion.value("source", Json::object());
    if (jsSource.value("package_id", "") != jsTask.value("source_package_id", "") || jsSource.value("version", uint64_t{0}) != jsTask.value("source_version", uint64_t{0})) throw std::runtime_error("检查结果来源与任务不符");
    const Json jsManifest = jsVersion.value("manifest", Json::object());
    const Json jsTags = jsManifest.value("metadata", Json::object()).value("tags", Json::object());
    if (jsTags.value("source_task", "") != jsTask.value("task_id", "") || !jsTags.value("converted_by", "").starts_with("lerobot-event-qc@")) throw std::runtime_error("检查结果不是本任务的质检产物");
    const std::string strEpisodePath = qcEpisodeReportPath(u64Episode);
    Json jsReportEntry;
    auto fnRead = [&](const std::string &strPath) {
        for (const Json &jsEntry : jsManifest.value("entries", Json::array())) {
            if (jsEntry.value("path", "") != strPath) continue;
            std::string strBytes;
            if (!readBlobFromMetadata(strProject, jsEntry.value("blob_id", ""), strBytes, 4ULL << 20)) throw std::runtime_error("检查报告无法读取或过大");
            const auto optObject = m_meta->getObject(jsEntry.value("blob_id", ""));
            if (!optObject.has_value() || sha256Hex(strBytes) != optObject->m_strSha256) throw std::runtime_error("检查报告摘要不符");
            if (strPath == strEpisodePath) jsReportEntry = {{"blob_id", jsEntry["blob_id"]}, {"sha256", optObject->m_strSha256}};
            return parseJsonStrict(strBytes, "QC report");
        }
        throw std::runtime_error("检查产物缺少报告文件");
    };
    const Json jsIndex = fnRead("qc/index.json");
    Json jsReport = fnRead(strEpisodePath);
    // converter 版本三方必须一致：完成回报参数、结果包 converted_by 标签、报告 execution。
    //
    // - 新版报告（schema=2）三腿缺任一条即拒收：缺报告值无法证明产出者，缺标签或回报值
    //   则另两腿无法交叉核对，任一种都不允许把结果记到本任务上。
    // - 第三腿只取本次完成回报携带的值（`strReportedConverter`）；任务记录里的
    //   `converter_version` 由上一次结算写入，用它顶替会让旧值替代真实回报。
    // - 旧报告（schema=1）保留“三值都出现才比较”的兼容口径，避免历史任务完成时被新规则
    //   判成无效；缺任一条时 qc_ref 不写 converter_version（不把未核对标签值当成证据）。
    const std::string strConvertedBy = jsTags.value("converted_by", "");
    const std::size_t nAt = strConvertedBy.rfind('@');
    const std::string strTagConverter =
        nAt == std::string::npos ? std::string() : strConvertedBy.substr(nAt + 1);
    const Json jsExecution = jsReport.value("execution", Json::object());
    const Json jsExecutionConverter = jsExecution.value("converter_version", Json());
    const std::string strReportConverter = jsExecutionConverter.is_string()
                                               ? jsExecutionConverter.get<std::string>()
                                               : std::string();
    const std::string &strTaskConverter = strReportedConverter;
    const bool bNewSchema = jsReport.value("schema_version", uint64_t{1}) == 2;
    bool bConverterVerified = false;
    if (bNewSchema) {
        if (strReportConverter.empty())
            throw std::runtime_error("检查报告缺少 execution.converter_version");
        if (strTagConverter.empty())
            throw std::runtime_error("检查结果缺少 converted_by 转换器版本");
        if (strTaskConverter.empty())
            throw std::runtime_error("完成回报缺少 converter_version");
        if (strReportConverter != strTagConverter)
            throw std::runtime_error("检查报告与结果包的 converter 版本不一致");
        if (strTaskConverter != strReportConverter)
            throw std::runtime_error("完成回报的 converter 版本与报告不一致");
        bConverterVerified = true;
    } else if (!strTagConverter.empty() && !strReportConverter.empty() &&
               !strTaskConverter.empty()) {
        // 旧 schema=1 只在三条可比证据都出现时核对；任一条缺失保持历史接收路径，
        // 但缺失本身不构成“已核对”，不得把未核对的标签版本写进 qc_ref。
        if (strTagConverter != strReportConverter ||
            strTagConverter != strTaskConverter) {
            throw std::runtime_error("检查结果的 converter 版本不一致");
        }
        bConverterVerified = true;
    }
    // 问题分块（契约 §3）：报告可只保留空 `issues` 与 `issues_ref`。接收时一次读取全部分片
    // 并拼接，后续校验、流转与分页都使用完整列表；任一分片不可读即整份报告无效，不回退内联。
    Json jsIssuesRef;
    // 合并报告的原始明细（issues_ref 分片）；非合并报告保持空数组。
    Json jsOriginalIssues = Json::array();
    if (jsReport.contains("issues_ref")) {
        if (jsReport.value("schema_version", uint64_t{1}) != 2)
            throw std::runtime_error("issues_ref 只用于 schema=2 报告");
        workflow::MmEvidenceExpectation issuesExpect;
        fillManifestEvidence(*m_meta, jsManifest, issuesExpect);
        const Json jsIdentity = jsReport.value("identity", Json::object());
        issuesExpect.m_strEpisodeIndex =
            scalarText(jsIdentity.value("episode_index", Json()));
        const auto fnReadIssuesBlob = [&](const std::string &strBlobId, std::string &strOut) {
            return readBlobFromMetadata(strProject, strBlobId, strOut, 4ULL << 20);
        };
        const workflow::MmIssuesChunks chunks =
            workflow::loadChunkedIssues(jsReport, issuesExpect, fnReadIssuesBlob);
        if (!chunks.m_bOk) throw std::runtime_error(chunks.m_strError);
        jsIssuesRef = chunks.m_jsRef;
        // 合并报告：实现层内联的是合并后的区间问题，分片只是原始明细来源；
        // 不能用明细覆盖内联列表，摘要与审核 ID 都基于合并结果。
        if (!jsReport.value("issues_merged", false))
            jsReport["issues"] = chunks.m_jsIssues;
        else
            jsOriginalIssues = chunks.m_jsIssues;
    }
    // 索引与单集报告的格式版本必须配对：混合会让同一包走不同的核验口径。
    // schema=1 走既有校验链，schema=2 追加 §7.1 的结构与身份核验。
    // 依据：docs/ai-annotation-qc-p1-p2-implementation-plan.md §7.1。
    const std::string strSchemaError = workflow::validateQcSchemaPair(jsIndex, jsReport);
    if (!strSchemaError.empty()) throw std::runtime_error(strSchemaError);
    const uint64_t u64Schema = jsReport.value("schema_version", uint64_t{1});
    // 合并标记只属于 schema=2；旧报告带该字段说明版本/字段被混用，直接拒收。
    if (jsReport.contains("issues_merged")) {
        if (!jsReport["issues_merged"].is_boolean())
            throw std::runtime_error("报告 issues_merged 必须是布尔值");
        if (u64Schema != 2)
            throw std::runtime_error("报告 issues_merged 仅 schema=2 支持");
    }
    const Json jsIndexSource = jsIndex.value("source", Json::object());
    if (jsIndexSource.value("package_id", "") != jsTask.value("source_package_id", "") || jsIndexSource.value("version", uint64_t{0}) != jsTask.value("source_version", uint64_t{0})) throw std::runtime_error("报告来源与任务不符");
    const auto optSourceVersion = m_meta->getPackageVersion(jsTask.value("source_package_id", ""), jsTask.value("source_version", uint64_t{0}));
    if (!optSourceVersion.has_value() || jsIndexSource.value("manifest_digest", "") != parseJsonStrict(*optSourceVersion, "QC source").value("manifest_digest", "")) throw std::runtime_error("报告来源版本摘要不符");
    // schema=1 的集号与标注摘要写在报告顶层；schema=2 只在 identity/inputs 中，
    // 该路径由 validateMmReport 与本函数的索引行比对覆盖。
    if (u64Schema == 1 &&
        (jsReport.value("episode_index", ~uint64_t{0}) != u64Episode ||
         jsReport.value("annotation_digest", "") != jsParameters.value("annotation_digest", "")))
        throw std::runtime_error("报告集号或标注摘要不符");
    const Json jsRows = jsIndex.value("episodes", Json::array());
    const std::string strRowAnnotation = u64Schema == 1
        ? jsReport.value("annotation_digest", "")
        : jsParameters.value("annotation_digest", "");
    if (!jsRows.is_array() || jsRows.size() != 1 || jsRows[0].value("episode_index", ~uint64_t{0}) != u64Episode || jsRows[0].value("annotation_digest", "") != strRowAnnotation || jsRows[0].value("decision", "") != jsReport.value("decision", "")) throw std::runtime_error("报告并非只检查本次提交的集");
    Json jsVersions = Json::object();
    for (const char *szField : {"qc_rule_version", "ontology_version", "extractor_version", "binding_digest", "template_versions", "robot_profile_version", "robot_profile_digest", "calibration_version"}) jsVersions[szField] = jsIndex.value(szField, Json());
    // schema=1 仍按旧的全局配置/模板/profile 逐项核对；schema=2 的规则、提取器、模板与
    // 机器人参数都在冻结项目配置里，报告只按 configuration 与能力要求核验，旧全局配置
    // 缺失（qc_config_version/模板为空）不得阻断新版报告。
    if (u64Schema == 1) {
        for (const char *szField : {"qc_rule_version", "ontology_version", "extractor_version", "robot_profile_version", "template_versions"}) if (jsVersions[szField] != jsParameters.value(szField, Json())) throw std::runtime_error("实际检查规则与本次任务指定版本不同");
        const Json jsEffective = jsIndex.value("effective_config", Json::object());
        if (jsEffective.value("config_version", "") != jsParameters.value("qc_config_version", "") ||
            jsEffective.value("bindings", Json()) != jsParameters.value("bindings", Json())) throw std::runtime_error("实际检查配置与本次任务不符");
        // The built-in workflow configuration has no implicit label aliases. Its empty
        // binding map is canonicalized as an object by the Worker before hashing.
        if (jsParameters.value("bindings", Json::array()).empty() && jsVersions["binding_digest"] != sha256Hex("{}")) throw std::runtime_error("实际标签绑定摘要与指定配置不符");
        const Json jsProfile = jsEffective.value("robot_profile", Json::object());
        const Json jsTemplate = jsEffective.value("template", Json::object());
        const std::string strTemplate = jsTemplate.value("template", "");
        if (jsProfile.value("robot_profile_version", "") != jsParameters.value("robot_profile_version", "") ||
            strTemplate.empty() || !jsVersions["template_versions"].contains(strTemplate) ||
            jsTemplate.value("template_version", Json()) != jsVersions["template_versions"][strTemplate]) throw std::runtime_error("报告有效配置缺少对应版本的模板或机器人参数");
    }
    const std::string strDecision = jsReport.value("decision", "");
    if (strDecision != "PASS" && strDecision != "REVIEW" && strDecision != "REJECT") throw std::runtime_error("报告结论非法");
    Json jsIssues = jsReport.value("issues", Json::array());
    if (!jsIssues.is_array()) throw std::runtime_error("报告问题格式非法");
    // issue_id 只由 issueIdFor 生成：核验、Leader 冻结、分页与审核共用同一公式，任一处
    // 自造会让 ID 与流转内 must_handle_ids 对不上。
    const std::string strReportSha = jsReportEntry.value("sha256", "");
    for (size_t n = 0; n < jsIssues.size(); ++n) {
        if (!jsIssues[n].is_object()) throw std::runtime_error("报告问题格式非法");
        jsIssues[n]["issue_id"] = workflow::issueIdFor(strReportSha, jsIssues[n], n);
    }
    // 合并报告：内联投影是审核依据，明细在附件里。投影是否真实由复算裁决，Worker 的
    // merged_count/窗口/理由都不能自证；明细另走一次完整校验，两侧结论必须一致。
    if (jsReport.value("issues_merged", false)) {
        const workflow::MmMergedCoverage merged =
            workflow::validateMergedIssueProjection(jsReport, jsOriginalIssues);
        if (!merged.m_strError.empty()) throw std::runtime_error(merged.m_strError);
    }
    // 大问题集合不进流转/Raft（§7.4）：完整 issues 只留在报告 Blob，流转只取摘要与
    // 需处理子集；超过上限按硬错误拒绝，不截断审核依据。上限只针对合并后的审核项，
    // 原始明细数量由附件预算约束。
    const workflow::MmIssueDigest issueDigest = workflow::summarizeMmIssues(jsIssues);
    if (issueDigest.m_bExceedsReviewLimit)
        throw workflow::QcReviewLimitError(issueDigest.m_u64MustHandleCount);
    if (!issueDigest.m_strError.empty()) throw std::runtime_error(issueDigest.m_strError);
    const Json jsIssueSummary = issueDigest.m_jsSummary;
    const Json jsMustHandleIssues = issueDigest.m_jsMustHandleIssues;
    const Json jsMustHandleIds = issueDigest.m_jsMustHandleIds;
    const bool bIssuesTruncated = issueDigest.m_bTruncated;
    Json jsQcRef = {{"package_id", strResultPackage}, {"version", u64ResultVersion},
        {"source_package_id", jsTask["source_package_id"]}, {"source_version", jsTask["source_version"]}, {"task_id", jsTask["task_id"]},
        {"episode_index", u64Episode}, {"annotation_digest", strRowAnnotation}, {"report_blob_id", jsReportEntry["blob_id"]},
        {"report_sha256", jsReportEntry["sha256"]}, {"versions", jsVersions},
        {"effective_config", jsIndex.value("effective_config", Json::object())}};
    // 只有三腿都出现且一致才写该字段；旧报告缺腿时保持缺键，不写空串、也不写未经核对的标签值。
    if (bConverterVerified) jsQcRef["converter_version"] = strTagConverter;
    // qc_ref 只带小摘要与分块引用；must_handle ID 列表放 flow，避免 qc_ref 膨胀。
    jsQcRef["issue_summary"] = jsIssueSummary;
    jsQcRef["issues_truncated"] = bIssuesTruncated;
    if (!jsIssuesRef.empty()) jsQcRef["issues_ref"] = jsIssuesRef;
    if (u64Schema == 2) {
        // 期望值只取任务冻结字段；flow 补提交时的 raw 摘要与标注版本。
        Json jsFlowRecord;
        try {
            jsFlowRecord = workflow::read(*m_meta, workflow::key(strProject, jsTask.value("source_package_id", ""), u64Episode));
        } catch (const std::exception &) {
            // 流转记录不可读时不据此拒收报告：身份仍以任务冻结值为准。
        }
        if (!jsFlowRecord.is_object()) jsFlowRecord = Json::object();
        // 迟到任务的流转已属于新一轮，不能拿当前轮的摘要判旧任务；此时两项退化为非空校验，
        // 迟到保护仍由 appendTaskState 的 task_id/round 比较负责。
        const bool bCurrentRound = jsFlowRecord.value("task_id", std::string()) == jsTask.value("task_id", std::string()) &&
            jsFlowRecord.value("round", uint64_t{0}) == jsParameters.value("workflow_round", uint64_t{0});
        if (!bCurrentRound) jsFlowRecord = Json::object();
        const workflow::MmReportExpectation expect = mmReportExpectation(jsTask, u64Episode, jsParameters, jsFlowRecord);
        const std::string strReportError = workflow::validateMmReport(jsReport, expect);
        if (!strReportError.empty()) throw std::runtime_error(strReportError);
        // 证据与候选附件闭包：清单路径/摘要/大小、4MiB 正文复核与候选索引（证据契约 §2/§4）。
        workflow::MmEvidenceExpectation evidenceExpect;
        fillManifestEvidence(*m_meta, jsManifest, evidenceExpect);
        const Json jsReportIdentity = jsReport.value("identity", Json::object());
        const Json jsReportConfig = jsReport.value("configuration", Json::object());
        evidenceExpect.m_strEpisodeIndex =
            scalarText(jsReportIdentity.value("episode_index", Json()));
        evidenceExpect.m_strConfigDigest =
            jsReportConfig.value("config_digest", std::string());
        evidenceExpect.m_strExtractorVersion =
            jsReportConfig.value("extractor_version", std::string());
        if (const auto optEvents = submittedEventIds(strProject, jsFlowRecord);
            optEvents.has_value()) {
            evidenceExpect.m_setEventIds = *optEvents;
            evidenceExpect.m_bEventSetKnown = true;
        }
        const auto fnReadEvidenceBlob = [&](const std::string &strBlobId,
                                            std::string &strOut) {
            return readBlobFromMetadata(strProject, strBlobId, strOut, 4ULL << 20);
        };
        const std::string strEvidenceError = workflow::validateMmReportEvidence(
            jsReport, evidenceExpect, fnReadEvidenceBlob);
        if (!strEvidenceError.empty()) throw std::runtime_error(strEvidenceError);
        // 合并报告：明细单独完整校验一次（不拼接进内联，避免同一问题被计两次）。
        // 两侧都必须给出与内联相同的结论，否则明细里的硬拒绝被投影掩盖。
        if (jsReport.value("issues_merged", false)) {
            Json jsDetailReport = jsReport;
            jsDetailReport["issues"] = jsOriginalIssues;
            jsDetailReport.erase("issues_merged");
            jsDetailReport.erase("issues_ref");
            const std::string strDetailError =
                workflow::validateMmReport(jsDetailReport, expect);
            if (!strDetailError.empty())
                throw std::runtime_error("原始明细校验失败：" + strDetailError);
            const std::string strDetailEvidenceError = workflow::validateMmReportEvidence(
                jsDetailReport, evidenceExpect, fnReadEvidenceBlob);
            if (!strDetailEvidenceError.empty())
                throw std::runtime_error("原始明细证据校验失败：" + strDetailEvidenceError);
            if (jsDetailReport.value("decision", Json()) != Json(strDecision))
                throw std::runtime_error("原始明细推导的结论与报告结论不一致");
        }
        // 新版字段并入同一个 qc_ref：旧键不变，新键只在 schema=2 报告出现。
        const Json jsExtras = workflow::mmReportQcRef(jsReport);
        for (auto iterExtra = jsExtras.begin(); iterExtra != jsExtras.end(); ++iterExtra)
            jsQcRef[iterExtra.key()] = iterExtra.value();
    }
    return {{"decision", strDecision},
            // 裁剪后的问题集合：只保留需人工处理的对象（最多 200 条），完整集合在报告 Blob。
            {"issues", jsMustHandleIssues},
            {"issue_summary", jsIssueSummary},
            {"must_handle_ids", jsMustHandleIds},
            {"issues_truncated", bIssuesTruncated},
            {"issues_ref", jsIssuesRef},
            {"qc_ref", jsQcRef}};
}

std::optional<std::pair<Json, std::string>> DistributedEngine::readQcReport(
    const std::string &strProject, const std::string &strPackage, uint64_t u64Version,
    uint64_t u64Episode, std::string *pstrError) {
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackage);
    if (!optPackage.has_value() || packageFromJson(*optPackage).m_strProjectId != strProject)
        return std::nullopt;
    const auto optVersion = m_meta->getPackageVersion(strPackage, u64Version);
    if (!optVersion.has_value()) return std::nullopt;
    const VersionStore version = versionFromJson(*optVersion);
    // 只有已发布版本可读；被删除或未发布的版本按不存在处理，不泄露内部状态。
    if (version.m_strState != "PUBLISHED" || !version.m_optManifest.has_value())
        return std::nullopt;
    const std::string strPath = qcEpisodeReportPath(u64Episode);
    for (const Json &jsEntry : version.m_optManifest->value("entries", Json::array())) {
        if (jsEntry.value("path", "") != strPath) continue;
        const std::string strBlobId = jsEntry.value("blob_id", "");
        std::string strBytes;
        bool bTooLarge = false;
        // 与完成核验一致：超过 4MiB 的报告按不可读处理，不做分页截断。
        if (!readBlobFromMetadata(strProject, strBlobId, strBytes, 4ULL << 20, &bTooLarge)) {
            // 超限是产物不合法而不是"不存在"，让调用方给出可定位的状态冲突。
            if (bTooLarge && pstrError != nullptr) *pstrError = "质检报告超过 4MiB 读取上限";
            return std::nullopt;
        }
        const auto optObject = m_meta->getObject(strBlobId);
        if (!optObject.has_value() || sha256Hex(strBytes) != optObject->m_strSha256) {
            if (pstrError != nullptr) *pstrError = "质检报告摘要校验失败";
            return std::nullopt;
        }
        try {
            return std::make_pair(parseJsonStrict(strBytes, "QC report"), optObject->m_strSha256);
        } catch (const std::exception &) {
            if (pstrError != nullptr) *pstrError = "质检报告不是合法 JSON";
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<Json> DistributedEngine::readQcReportIssues(const std::string &strProject,
                                                          const Json &jsQcRef,
                                                          std::string *pstrError) {
    const std::string strPackage = jsQcRef.value("package_id", std::string());
    const uint64_t u64Version = jsQcRef.value("version", uint64_t{0});
    const uint64_t u64Episode = jsQcRef.value("episode_index", uint64_t{0});
    const std::string strReportSha = jsQcRef.value("report_sha256", std::string());
    if (strPackage.empty() || u64Version == 0) {
        if (pstrError != nullptr) *pstrError = "质检结果引用不完整，不能读取问题详情";
        return std::nullopt;
    }
    std::string strReadError;
    const auto optReport =
        readQcReport(strProject, strPackage, u64Version, u64Episode, &strReadError);
    if (!optReport.has_value()) {
        if (pstrError != nullptr)
            *pstrError = strReadError.empty() ? std::string("质检报告不可读取") : strReadError;
        return std::nullopt;
    }
    if (!strReportSha.empty() && optReport->second != strReportSha) {
        if (pstrError != nullptr) *pstrError = "质检报告已更新，请刷新后重试";
        return std::nullopt;
    }
    Json jsReport = optReport->first;
    if (jsReport.contains("issues_ref")) {
        // 分块报告：按清单核验分片后拼接；这里只读取审核需要的问题事实。
        const auto optVersion = m_meta->getPackageVersion(strPackage, u64Version);
        if (!optVersion.has_value()) {
            if (pstrError != nullptr) *pstrError = "质检报告清单不可读取";
            return std::nullopt;
        }
        const VersionStore version = versionFromJson(*optVersion);
        if (!version.m_optManifest.has_value()) {
            if (pstrError != nullptr) *pstrError = "质检报告清单不可读取";
            return std::nullopt;
        }
        workflow::MmEvidenceExpectation issuesExpect;
        fillManifestEvidence(*m_meta, *version.m_optManifest, issuesExpect);
        Json jsIdentity = jsReport.value("identity", Json::object());
        if (!jsIdentity.is_object()) jsIdentity = Json::object();
        issuesExpect.m_strEpisodeIndex = scalarText(
            jsIdentity.contains("episode_index") ? jsIdentity.value("episode_index", Json())
                                                 : jsReport.value("episode_index", Json()));
        const auto fnReadIssuesBlob = [&](const std::string &strBlobId, std::string &strOut) {
            return readBlobFromMetadata(strProject, strBlobId, strOut, 4ULL << 20);
        };
        const workflow::MmIssuesChunks chunks =
            workflow::loadChunkedIssues(jsReport, issuesExpect, fnReadIssuesBlob);
        if (!chunks.m_bOk) {
            if (pstrError != nullptr) *pstrError = "问题分片不可读取：" + chunks.m_strError;
            return std::nullopt;
        }
        // 合并报告：内联列表是审核依据，分片只做明细校验。
        if (!jsReport.value("issues_merged", false))
            jsReport["issues"] = chunks.m_jsIssues;
    }
    const Json jsIssues = jsReport.value("issues", Json::array());
    if (!jsIssues.is_array()) {
        if (pstrError != nullptr) *pstrError = "质检报告问题格式非法";
        return std::nullopt;
    }
    return jsIssues;
}

std::optional<std::set<std::string>> DistributedEngine::submittedEventIds(
    const std::string &strProject, const Json &jsFlow, bool bReadAnnotation) {
    Json jsEvents;
    const Json jsEpisode = jsFlow.value("submitted_episode", Json::object());
    if (jsEpisode.is_object() && jsEpisode.value("events", Json()).is_array()) {
        // 流转里已冻结事件时以它为准：不依赖标注 Blob 是否仍可读。
        jsEvents = jsEpisode["events"];
    } else if (bReadAnnotation) {
        const uint64_t u64Version = jsFlow.value("annotation_version", uint64_t{0});
        const std::string strPackage = jsFlow.value("package_id", "");
        const uint64_t u64Episode = jsFlow.value("episode_index", uint64_t{0});
        if (u64Version == 0 || strPackage.empty()) return std::nullopt;
        try {
            jsEvents = loadPublishedEvents(strProject, strPackage, u64Version, u64Episode);
        } catch (const std::exception &) {
            // 标注版本不可读时事件集不可判定：退化为结构校验，不凭缺失拒收审核。
            return std::nullopt;
        }
    } else {
        return std::nullopt;
    }
    std::set<std::string> setEventIds;
    for (const Json &jsEvent : jsEvents) {
        if (!jsEvent.is_object()) continue;
        const std::string strEventId = jsEvent.value("event_id", "");
        if (!strEventId.empty()) setEventIds.insert(strEventId);
    }
    return setEventIds;
}

// 质检命令的提交前故障注入：只在该命令对应的持久化边界前退出。
// STORAGE_FAILPOINT=quality_apply_before_commit 命中全部流转写命令；
// quality_apply_before_commit:<operation> 只命中指定操作。生产构建不启用。
static void qualityFailpointBeforeCommit(const std::string &strOperation) {
    if (!failpointEnabled()) return;
    const char *szValue = std::getenv("STORAGE_FAILPOINT");
    if (szValue == nullptr) return;
    const std::string strValue = szValue;
    const std::string strBase = "quality_apply_before_commit";
    if (strValue == strBase || strValue == strBase + ":" + strOperation) ::_exit(86);
}

EngineResult DistributedEngine::workflowRequest(const std::string &strProjectId, const std::string &strUserId,
                                                const std::string &strSessionDigest, const std::string &strOperation,
                                                const Json &jsInput, const std::string &strIdempotencyKey) {
    if (!ensureFreshRead()) return workflowError(503, "service_unavailable", "元数据尚未跟上主节点");
    if (!validWorkflowInput(jsInput)) return workflowError(422, "invalid_request", "请求字段格式不正确");
    const std::set<std::string> setOperations = {"capability", "user-projects", "list", "get", "history", "issues", "enable", "backfill", "user-permissions", "user-update", "config-update", "review", "recheck", "rework", "assign", "escalate", "retry", "restore", "evidence-save", "evidence-confirm", "training-list", "snapshot-list", "snapshot-get", "snapshot-export", "snapshot-create", "snapshot-update", "snapshot-freeze", "snapshot-withdraw", "snapshot-purge", "project-config-create", "project-config-get", "project-config-list", "activation-set", "activation-get"};
    if (!setOperations.contains(strOperation)) return workflowError(404, "not_found", "未知流转操作");
    const std::string strPermission = permissionForOperation(strOperation);
    if (!workflowActorAllowed(strProjectId, strUserId, strSessionDigest, strPermission, epochMsNow()))
        return workflowError(403, "forbidden", "没有执行此操作的项目权限，或登录已失效");
    const bool bEnabled = workflow::enabled(*m_meta);
    if (strOperation == "capability") {
        // 能力查询同时给出项目的新版质检启用状态：UI 据此决定是否请求 schema=2 字段，
        // 而不是靠请求失败来推断。Worker 就绪数没有注册表可查，本版不返回。
        const Json jsActivation = workflow::read(*m_meta, workflow::activationKey(strProjectId));
        const bool bActivated = jsActivation.is_object() && !jsActivation.empty();
        const bool bPaused = bActivated && !jsActivation.value("enabled", false) &&
                             jsActivation.value("revision", uint64_t{0}) >= 1 &&
                             !jsActivation.value("config_id", std::string()).empty();
        // 活动配置的 Worker 兼容要求：与 QC 任务冻结的 required_capabilities 同形。
        // 配置不可读、摘要不符、暂停或格式不合格时保持空对象，compatible 计数为 null。
        Json jsRequiredCapabilities;
        if (bActivated && jsActivation.value("enabled", false) && !bPaused) {
            const std::string strConfigId = jsActivation.value("config_id", "");
            const std::string strConfigDigest = jsActivation.value("config_digest", "");
            Json jsConfigRecord = strConfigId.empty()
                ? Json::object()
                : workflow::read(*m_meta, workflow::projectConfigKey(strProjectId, strConfigId));
            if (!jsConfigRecord.is_object()) jsConfigRecord = Json::object();
            const Json jsConfig = jsConfigRecord.value("config", Json::object());
            bool bConfigValid = !strConfigId.empty() && jsConfigRecord.is_object() &&
                jsConfigRecord.value("config_digest", std::string()) == strConfigDigest &&
                jsConfig.is_object() &&
                jsConfig.value("mode", std::string()) ==
                    workflow::kQualityModeAnnotatedMultimodalV1 &&
                jsConfig.value("report_schema_version", std::string()) == "2" &&
                !jsConfig.value("rules_version", std::string()).empty() &&
                !jsConfig.value("extractor_version", std::string()).empty();
            if (bConfigValid && workflow::validateProjectConfig(jsConfig).has_value())
                bConfigValid = false;
            std::string strContract = "0";
            if (bConfigValid && jsConfig.contains("config_contract_version")) {
                const Json &jsContract = jsConfig["config_contract_version"];
                bConfigValid = jsContract.is_string() &&
                               !jsContract.get<std::string>().empty();
                if (bConfigValid) strContract = jsContract.get<std::string>();
            }
            if (bConfigValid) {
                jsRequiredCapabilities = {
                    {"converter", "lerobot-event-qc"},
                    {"modes", Json::array({workflow::kQualityModeAnnotatedMultimodalV1})},
                    {"report_schema_versions", Json::array({"2"})},
                    {"qc_rule_versions",
                     Json::array({jsConfig.value("rules_version", std::string())})},
                    {"extractor_versions",
                     Json::array({jsConfig.value("extractor_version", std::string())})},
                    {"config_contract_versions", Json::array({strContract})}};
            }
        }
        Json jsOut = {{"enabled", bEnabled},
                      {"command_version", cmd::kCurrentCommandVersion},
                      {"worker_readiness", qcWorkerReadinessAdvisory(strProjectId)}};
        jsOut["worker_presence"] = qualityWorkerPresenceAdvisory(
            strProjectId, m_raft == nullptr || m_raft->isLeader(),
            m_raft != nullptr ? m_raft->currentTerm() : 0, jsRequiredCapabilities);
        if (bActivated) {
            jsOut["quality_mode"] = workflow::kQualityModeAnnotatedMultimodalV1;
            jsOut["report_schema_version"] = "2";
            jsOut["activation"] = {{"enabled", jsActivation.value("enabled", false)},
                                   {"revision", jsActivation.value("revision", uint64_t{0})},
                                   {"config_id", jsActivation.value("config_id", "")},
                                   {"submission_paused", bPaused}};
        } else {
            jsOut["quality_mode"] = nullptr;
            jsOut["report_schema_version"] = "1";
        }
        return {200, jsOut};
    }
    if (strOperation == "user-projects") {
        Json jsItems = Json::array();
        for (const std::string &strRaw : m_meta->scanGeneric(MetaState::cfMeta(), keyUserProjectPrefix(jsInput.value("user_id", "")))) {
            const auto optGrant = decodeUserProject(strRaw);
            if (optGrant.has_value()) jsItems.push_back({{"project_id", optGrant->m_strProjectId},
                {"permissions", projectPermissions(optGrant->m_jsPermissions, optGrant->m_bCanWrite)}});
        }
        return {200, {{"items", jsItems}}};
    }
    // 项目质量配置与激活的只读接口：不依赖旧 quality_workflow 开关，管理员按项目上下文读取。
    if (strOperation.rfind("project-config-", 0) == 0 || strOperation == "activation-get") {
        if (strProjectId.empty()) return workflowError(400, "invalid_request", "缺少项目上下文");
    }
    if (strOperation == "project-config-get") {
        const std::string strConfigId = jsInput.value("config_id", "");
        if (strConfigId.empty()) return workflowError(400, "invalid_request", "缺少配置 ID");
        const auto optRaw = m_meta->getGeneric(
            MetaState::cfMeta(), workflow::projectConfigKey(strProjectId, strConfigId));
        if (!optRaw.has_value()) return workflowError(404, "not_found", "项目质量配置不存在");
        return {200, parseJsonStrict(*optRaw, "project config")};
    }
    if (strOperation == "project-config-list") {
        const int nLimit = jsInput.value("limit", 50);
        if (nLimit < 1 || nLimit > 200) return workflowError(400, "invalid_request", "每页数量应为1至200");
        const std::string strAfter = jsInput.value("cursor", "");
        Json jsItems = Json::array();
        std::string strNext;
        bool bMore = false;
        for (const std::string &strRaw :
             m_meta->scanGeneric(MetaState::cfMeta(), workflow::projectConfigPrefix(strProjectId))) {
            const Json jsRecord = parseJsonStrict(strRaw, "project config");
            // 游标即配置 ID：键布局按 config_id 升序，扫描结果与游标比较即可稳定分页。
            const std::string strCursor = jsRecord.value("config_id", "");
            if (strCursor <= strAfter) continue;
            if (jsItems.size() >= static_cast<size_t>(nLimit)) { bMore = true; continue; }
            strNext = strCursor;
            jsItems.push_back(jsRecord);
        }
        return {200, {{"items", jsItems}, {"next_cursor", bMore ? Json(strNext) : Json()}}};
    }
    if (strOperation == "activation-get") {
        Json jsRecord = workflow::read(*m_meta, workflow::activationKey(strProjectId));
        if (jsRecord.empty()) {
            jsRecord = {{"schema_version", 1}, {"project_id", strProjectId}, {"enabled", false},
                        {"revision", uint64_t{0}}, {"config_id", ""}, {"config_digest", ""},
                        {"updated_at", ""}, {"updated_by", ""}};
        }
        return {200, jsRecord};
    }
    const std::string strPackage = jsInput.value("package_id", "");
    const uint64_t u64Episode = jsInput.value("episode_index", uint64_t{0});
    const std::string strFlowKey = workflow::key(strProjectId, strPackage, u64Episode);
    // 角色判定只依赖 (project, user, session, now)，与具体流无关：每请求算一次，
    // 不随列表条数放大；不做跨请求缓存；会话吊销/权限变更必须在下一条请求生效。
    const int64_t i64NowRequest = epochMsNow();
    const bool bActorReview = workflowActorAllowed(strProjectId, strUserId, strSessionDigest, "quality.review", i64NowRequest);
    const bool bActorAnnotate = workflowActorAllowed(strProjectId, strUserId, strSessionDigest, "annotation.edit", i64NowRequest);
    // 请求内记忆化：assignee → 是否仍具标注权限（列表中同一认领人只查一次库）。
    std::map<std::string, bool> mAssigneeAnnotatable;
    auto fnAssigneeAnnotatable = [&](const std::string &strAssignee) -> bool {
        const auto iterExisting = mAssigneeAnnotatable.find(strAssignee);
        if (iterExisting != mAssigneeAnnotatable.end()) return iterExisting->second;
        const auto optAssigned = loadUserById(strAssignee);
        bool bAnnotatable = false;
        if (optAssigned.has_value() && !optAssigned->m_bDisabled) {
            if (optAssigned->m_bAdmin) bAnnotatable = true;
            else {
                const auto optGrant = m_meta->getGeneric(MetaState::cfMeta(), keyUserProject(strAssignee, strProjectId));
                const auto optProject = optGrant.has_value() ? decodeUserProject(*optGrant) : std::optional<WebUserProjectRecord>();
                bAnnotatable = optProject.has_value() &&
                    hasProjectPermission(projectPermissions(optProject->m_jsPermissions, optProject->m_bCanWrite), "annotation.edit");
            }
        }
        mAssigneeAnnotatable.emplace(strAssignee, bAnnotatable);
        return bAnnotatable;
    };
    auto fnDecorate = [&](Json jsFlow) {
        const std::string strAssignee = jsFlow.value("assignee_id", "");
        if (!strAssignee.empty() && !fnAssigneeAnnotatable(strAssignee)) jsFlow["assignee_id"] = "";
        const auto optEp = loadAnnotationEpisode(strProjectId, jsFlow.value("package_id", ""), jsFlow.value("episode_index", uint64_t{0}));
        jsFlow["has_draft"] = optEp.has_value() && !optEp->m_strDraftJson.empty();
        jsFlow["affected_snapshots"] = Json::array();
        if (jsFlow.value("state", "") == "QUARANTINED" || jsFlow.value("state", "") == "RETURNED" || jsFlow.value("state", "") == "NEEDS_CONFIRMATION") {
            for (const std::string &strRaw : m_meta->scanGeneric(MetaState::cfMeta(), snapshotPrefix(strProjectId))) {
                const Json jsSnapshot = parseJsonStrict(strRaw, "snapshot");
                if (jsSnapshot.value("state", "") != "FROZEN") continue;
                for (const Json &jsMember : jsSnapshot.value("frozen_members", Json::array())) {
                    if (jsMember.value("package_id", "") == jsFlow.value("package_id", "") && jsMember.value("episode_index", ~uint64_t{0}) == jsFlow.value("episode_index", uint64_t{0})) {
                        jsFlow["affected_snapshots"].push_back({{"snapshot_id", jsSnapshot["snapshot_id"]}, {"delivery_status", jsSnapshot.value("delivery_status", "")}});
                        break;
                    }
                }
            }
        }
        jsFlow["editing"] = optEp.has_value() && !optEp->m_strLeaseUserId.empty() && optEp->i64LeaseExpiresMs > epochMsNow();
        jsFlow["training"] = workflow::admission(jsFlow);
        jsFlow["actions"] = Json::array();
        const std::string strState = jsFlow.value("state", "");
        const bool bReview = bActorReview;
        const bool bAnnotate = bActorAnnotate;
        if (bReview) {
            if (strState == "AWAITING_REVIEW" || strState == "NEEDS_CONFIRMATION" || strState == "APPROVED") jsFlow["actions"].push_back("review");
            if (strState == "RETURNED" || strState == "NEEDS_CONFIRMATION") jsFlow["actions"].push_back("assign");
            // 问题集合超过审核上限时原输入不可重试：不暴露 retry/restore，否则按钮点了
            // 必然返回 409，审核会把状态机拒绝当成故障反复重试。
            const bool bIssueSetRetryable =
                !jsFlow.value("quality_issue_set_not_retryable", false);
            if ((strState == "QC_FAILED" || strState == "NEEDS_CONFIRMATION") && bIssueSetRetryable)
                jsFlow["actions"].push_back("retry");
            if (strState == "QUARANTINED" && bIssueSetRetryable)
                jsFlow["actions"].push_back("restore");
            if (strState == "APPROVED" || strState == "AWAITING_REVIEW") jsFlow["actions"].push_back("evidence-confirm");
        }
        if (bAnnotate && (strState == "UNSUBMITTED" || strState == "APPROVED" || (strState == "RETURNED" && (jsFlow.value("assignee_id", "").empty() || jsFlow["assignee_id"] == strUserId)))) jsFlow["actions"].push_back("annotate");
        if (bAnnotate && strState == "RETURNED") jsFlow["actions"].push_back("escalate");
        const Json jsTask = workflow::read(*m_meta, keyConversion(jsFlow.value("task_id", "")));
        jsFlow["progress"] = jsTask.value("progress", 0);
        return jsFlow;
    };
    if (strOperation == "get" || strOperation == "history") {
        const auto optPackage = readPackageMetaStrict(*m_meta, strPackage);
        if (!optPackage.has_value() || packageFromJson(*optPackage).m_strProjectId != strProjectId) return workflowError(404, "not_found", "数据不存在");
    }
    if (strOperation == "get") {
        Json jsFlow = workflow::read(*m_meta, strFlowKey);
        if (jsFlow.empty()) jsFlow = {{"project_id", strProjectId}, {"package_id", strPackage},
            {"episode_index", u64Episode}, {"state", "UNSUBMITTED"}, {"round", 0}, {"revision", 0}};
        return {200, fnDecorate(jsFlow)};
    }
    if (strOperation == "history") {
        Json jsItems = Json::array();
        const Json jsIdentity = {{"project_id", strProjectId}, {"package_id", strPackage}, {"episode_index", u64Episode}};
        for (const std::string &strRaw : m_meta->scanGeneric(MetaState::cfMeta(), roundPrefix(jsIdentity)))
            jsItems.push_back(parseJsonStrict(strRaw, "quality round"));
        std::sort(jsItems.begin(), jsItems.end(), [](const Json &jsA, const Json &jsB) { return jsA.value("round", 0) < jsB.value("round", 0); });
        Json jsActions = Json::array();
        for (const std::string &strRaw : m_meta->scanGeneric(MetaState::cfMeta(), "quality/action/" + encodeSegment(strProjectId))) {
            const Json jsAction = parseJsonStrict(strRaw, "quality action");
            if (jsAction.value("package_id", "") == strPackage && jsAction.value("episode_index", ~uint64_t{0}) == u64Episode) jsActions.push_back(jsAction);
        }
        std::sort(jsActions.begin(), jsActions.end(), [](const Json &jsA, const Json &jsB) { return jsA.value("revision", uint64_t{0}) < jsB.value("revision", uint64_t{0}); });
        return {200, {{"items", jsItems}, {"actions", jsActions}}};
    }
    if (strOperation == "issues") {
        // 只读当前流转绑定的报告：qc_ref 与 flow 逐字段一致才分页，避免读到新一轮报告。
        const Json jsFlow = workflow::read(*m_meta, strFlowKey);
        if (jsFlow.empty()) return workflowError(404, "not_found", "质量流转记录不存在");
        const Json jsFlowQcRef = jsFlow.value("qc_ref", Json());
        const Json jsInputQcRef = jsInput.value("qc_ref", Json());
        // 报告身份至少给 report_sha256（紧凑形态）；完整对象里出现的字段必须与流转一致，
        // 未出现的字段由流转补齐，避免客户端为了缩短请求行而编码整套 qc_ref。
        if (!jsFlowQcRef.is_object() || jsFlowQcRef.empty() || !jsInputQcRef.is_object() ||
            jsInputQcRef.value("report_sha256", std::string()).empty() ||
            jsInputQcRef.value("report_sha256", std::string()) !=
                jsFlowQcRef.value("report_sha256", std::string()))
            return workflowError(409, "qc_stale", "质检报告已更新，请刷新后重试");
        for (const char *szField : {"package_id", "version", "report_blob_id", "task_id",
                                    "episode_index", "source_package_id", "source_version",
                                    "annotation_digest"}) {
            if (jsInputQcRef.contains(szField) &&
                jsInputQcRef[szField] != jsFlowQcRef.value(szField, Json()))
                return workflowError(409, "qc_stale", "质检报告已更新，请刷新后重试");
        }
        const int nLimit = jsInput.value("limit", 50);
        if (nLimit < 1 || nLimit > 200) return workflowError(400, "invalid_request", "每页数量应为1至200");
        const std::string strQcPackage = jsFlowQcRef.value("package_id", "");
        const uint64_t u64QcVersion = jsFlowQcRef.value("version", uint64_t{0});
        const std::string strReportSha256 = jsFlowQcRef.value("report_sha256", "");
        if (strQcPackage.empty() || u64QcVersion == 0 || strReportSha256.empty())
            return workflowError(404, "not_found", "质检报告不存在");
        // 游标先于报告读取校验：绑定的是 qc_ref 里的报告摘要，非法游标不必等 I/O。
        uint64_t u64Offset = 0;
        const std::string strCursor = jsInput.value("cursor", "");
        if (!strCursor.empty()) {
            const workflow::IssuesCursor cursor =
                workflow::decodeIssuesCursor(strCursor, strReportSha256);
            if (cursor.m_eStatus == workflow::IssuesCursorStatus::kInvalid)
                return workflowError(400, "invalid_request", "游标非法");
            if (cursor.m_eStatus == workflow::IssuesCursorStatus::kStale)
                return workflowError(409, "qc_stale", "游标不属于当前报告");
            u64Offset = cursor.m_u64Offset;
        }
        std::string strReadError;
        const auto optReport =
            readQcReport(strProjectId, strQcPackage, u64QcVersion, u64Episode, &strReadError);
        if (!optReport.has_value()) {
            // 超限、摘要不符与正文损坏是状态冲突；条目缺失才是"不存在"。
            if (!strReadError.empty())
                return workflowError(409, "invalid_state", strReadError);
            return workflowError(404, "not_found", "质检报告不存在");
        }
        // 报告正文摘要必须与 qc_ref 一致：被替换过的报告不再对外提供分页。
        if (optReport->second != strReportSha256)
            return workflowError(409, "qc_stale", "质检报告已更新，请刷新后重试");
        Json jsReport = optReport->first;
        const bool bIssuesMerged = jsReport.value("issues_merged", false);
        if (jsReport.contains("issues_ref")) {
            // 分块报告：按 parts 顺序拼接后分页，total 是完整问题数；不把分片当独立报告。
            // 合并报告的内联列表就是分页依据：分片只做明细校验，不覆盖内联。
            const auto optQcVersion = m_meta->getPackageVersion(strQcPackage, u64QcVersion);
            if (!optQcVersion.has_value())
                return workflowError(409, "invalid_state", "质检报告清单不可读取");
            const VersionStore qcVersion = versionFromJson(*optQcVersion);
            if (!qcVersion.m_optManifest.has_value())
                return workflowError(409, "invalid_state", "质检报告清单不可读取");
            workflow::MmEvidenceExpectation issuesExpect;
            fillManifestEvidence(*m_meta, *qcVersion.m_optManifest, issuesExpect);
            Json jsIdentity = jsReport.value("identity", Json::object());
            if (!jsIdentity.is_object()) jsIdentity = Json::object();
            issuesExpect.m_strEpisodeIndex = scalarText(
                jsIdentity.contains("episode_index")
                    ? jsIdentity.value("episode_index", Json())
                    : jsReport.value("episode_index", Json()));
            const auto fnReadIssuesBlob = [&](const std::string &strBlobId,
                                              std::string &strOut) {
                return readBlobFromMetadata(strProjectId, strBlobId, strOut, 4ULL << 20);
            };
            const workflow::MmIssuesChunks chunks =
                workflow::loadChunkedIssues(jsReport, issuesExpect, fnReadIssuesBlob);
            if (!chunks.m_bOk)
                return workflowError(409, "invalid_state",
                                     "质检报告问题分片不可读取：" + chunks.m_strError);
            if (!bIssuesMerged) jsReport["issues"] = chunks.m_jsIssues;
        }
        // issue_id 的原始序号必须在过滤之前、从最终用于分页的数组里取：合并报告是内联投影，
        // 其余是分片拼接结果。过滤后的偏移不是稳定序号（翻页后同一问题会换 ID，与流转内
        // must_handle_ids 对不上），报告自带的 issue_id 也不可信，一律由已核验正文重算。
        // 过滤按原顺序取出条目，过滤后第 n 条就对应原数组中第 vIssueOrdinals[n] 条：只记
        // 位置、不留元素指针，避免分页数组被整体替换后引用失效。
        const Json &jsSourceIssues = jsReport["issues"];
        std::vector<size_t> vIssueOrdinals;
        for (size_t nOrdinal = 0; nOrdinal < jsSourceIssues.size(); ++nOrdinal)
            vIssueOrdinals.push_back(nOrdinal);
        // 审核页过滤：must_handle=1 只看未批量处置的问题，rule 进一步限定规则；
        // total 为过滤后的条数，cursor 仍绑定报告摘要与过滤后偏移。
        const std::string strMustHandle = jsInput.value("must_handle", "");
        const std::string strRuleFilter = jsInput.value("rule", "");
        if (!strMustHandle.empty() || !strRuleFilter.empty()) {
            if (!strMustHandle.empty() && strMustHandle != "1" && strMustHandle != "true")
                return workflowError(400, "invalid_request", "must_handle 只能为 1 或 true");
            Json jsFiltered = Json::array();
            std::vector<size_t> vKept;
            for (size_t nOrdinal = 0; nOrdinal < jsSourceIssues.size(); ++nOrdinal) {
                const Json &jsIssue = jsSourceIssues[nOrdinal];
                if (!jsIssue.is_object()) continue;
                if (!strMustHandle.empty() && jsIssue.value("must_handle", true) == false)
                    continue;
                if (!strRuleFilter.empty() &&
                    jsIssue.value("rule", std::string()) != strRuleFilter)
                    continue;
                jsFiltered.push_back(jsIssue);
                vKept.push_back(nOrdinal);
            }
            jsReport["issues"] = jsFiltered;
            vIssueOrdinals = std::move(vKept);
        }
        // 告知 mmIssuesPage 每条在分页依据数组里的位置；该数组不是 vIssueOrdinals 的长度时
        // 传空函数，让纯函数回落到它自己的页内位置语义，而不是越界取序号。
        std::function<size_t(size_t)> fnOriginalIndex;
        if (vIssueOrdinals.size() == jsReport["issues"].size()) {
            fnOriginalIndex = [&vIssueOrdinals](size_t nPosition) -> size_t {
                return nPosition < vIssueOrdinals.size() ? vIssueOrdinals[nPosition] : nPosition;
            };
        }
        // 摘要以已核验的 blob 摘要为准：报告正文里即便出现同名字段也不参与 issue_id。
        Json jsPage = jsReport;
        jsPage["report_sha256"] = strReportSha256;
        const workflow::MmIssuesPage page = workflow::mmIssuesPage(
            jsPage, u64Offset, static_cast<uint64_t>(nLimit), fnOriginalIndex);
        if (!page.m_bOk) return workflowError(400, "invalid_request", page.m_strError);
        Json jsNext = nullptr;
        if (page.m_bMore)
            jsNext = workflow::encodeIssuesCursor(
                strReportSha256, u64Offset + static_cast<uint64_t>(page.m_jsItems.size()));
        return {200, {{"items", page.m_jsItems}, {"next_cursor", jsNext},
                      {"total", page.m_u64Total}}};
    }
    if (strOperation == "list" || strOperation == "training-list") {
        const int nLimit = jsInput.value("limit", 50);
        if (nLimit < 1 || nLimit > 200) return workflowError(400, "invalid_request", "每页数量应为1至200");
        Json jsItems = Json::array();
        Json jsCounts = Json::object();
        std::string strNext;
        bool bMore = false;
        std::vector<Json> vFlows;
        std::set<std::string> setExisting;
        for (const std::string &strRaw : m_meta->scanGeneric(MetaState::cfMeta(), workflow::prefix(strProjectId))) {
            Json jsFlow = fnDecorate(parseJsonStrict(strRaw, "workflow"));
            setExisting.insert(jsFlow.value("package_id", "") + "/" + std::to_string(jsFlow.value("episode_index", uint64_t{0})));
            vFlows.push_back(std::move(jsFlow));
        }
        if (strOperation == "list") {
            for (const std::string &strRaw : m_meta->scanGeneric(MetaState::cfMeta(), std::string(kPrefixAnnotationWorkspace) + encodeSegment(strProjectId) + "/")) {
                const auto optWorkspace = decodeAnnotationWorkspace(strRaw);
                if (!optWorkspace.has_value()) continue;
                const AnnotationWorkspaceRecord workspace = resolveWorkspaceState(*optWorkspace);
                if (workspace.m_strPrepState != "READY") continue;
                const auto optIndex = loadPreviewIndex(workspace);
                if (!optIndex.has_value()) continue;
                for (const Json &jsEp : optIndex->value("episodes", Json::array())) {
                    const uint64_t u64Index = jsEp.value("episode_index", uint64_t{0});
                    if (setExisting.contains(workspace.m_strPackageId + "/" + std::to_string(u64Index))) continue;
                    const auto optEpisode = loadAnnotationEpisode(strProjectId, workspace.m_strPackageId, u64Index);
                    if (optEpisode.has_value() && optEpisode->m_u64PublishedVersion > 0) continue;
                    vFlows.push_back(fnDecorate({{"project_id", strProjectId}, {"package_id", workspace.m_strPackageId}, {"episode_index", u64Index},
                        {"state", "UNSUBMITTED"}, {"round", 0}, {"revision", 0}, {"annotation_version", workspace.m_u64SourceVersion}, {"assignee_id", ""}}));
                }
            }
        }
        auto fnCursor = [](const Json &jsFlow) { return jsFlow.value("package_id", "") + "/" + std::to_string(jsFlow.value("episode_index", uint64_t{0})); };
        std::sort(vFlows.begin(), vFlows.end(), [&](const Json &jsA, const Json &jsB) { return fnCursor(jsA) < fnCursor(jsB); });
        for (Json &jsFlow : vFlows) {
            const std::string strState = jsFlow.value("state", "");
            jsCounts[strState] = jsCounts.value(strState, 0) + 1;
            if (strState != "UNSUBMITTED") jsCounts["SUBMITTED"] = jsCounts.value("SUBMITTED", 0) + 1;
            if (strState == "RETURNED" && jsFlow.value("assignee_id", "") == strUserId) jsCounts["MINE"] = jsCounts.value("MINE", 0) + 1;
            if (strState == "RETURNED" && jsFlow.value("assignee_id", "").empty()) jsCounts["PUBLIC"] = jsCounts.value("PUBLIC", 0) + 1;
            if (jsInput.value("state", "") == "SUBMITTED") { if (strState == "UNSUBMITTED") continue; }
            else if (!jsInput.value("state", "").empty() && jsInput["state"] != strState) continue;
            if (!jsInput.value("package_id", "").empty() && jsInput["package_id"] != jsFlow["package_id"]) continue;
            if (jsInput.value("mine", false) && jsFlow.value("assignee_id", "") != strUserId) continue;
            if (jsInput.value("unassigned", false) && !jsFlow.value("assignee_id", "").empty()) continue;
            if (strOperation == "training-list" && jsInput.contains("eligible") && jsInput["eligible"] != jsFlow["training"]["eligible"]) continue;
            const Json jsEv = jsFlow.value("training_evidence", Json::object());
            bool bMatch = true;
            for (const char *szFilter : {"task_id", "scene_id", "robot_id", "collection_batch_id"})
                if (!jsInput.value(szFilter, "").empty() && jsInput[szFilter] != jsEv.value(szFilter, "")) bMatch = false;
            if (!bMatch) continue;
            const std::string strCursor = jsFlow.value("package_id", "") + "/" + std::to_string(jsFlow.value("episode_index", uint64_t{0}));
            if (strCursor <= jsInput.value("cursor", "")) continue;
            if (jsItems.size() >= static_cast<size_t>(nLimit)) { bMore = true; continue; }
            strNext = strCursor;
            jsItems.push_back(jsFlow);
        }
        return {200, {{"enabled", bEnabled}, {"items", jsItems}, {"counts", jsCounts}, {"next_cursor", bMore ? Json(strNext) : Json()}}};
    }
    if (strOperation == "snapshot-list") {
        Json jsItems = Json::array();
        for (const std::string &strRaw : m_meta->scanGeneric(MetaState::cfMeta(), snapshotPrefix(strProjectId))) { Json jsSnapshot = parseJsonStrict(strRaw, "snapshot"); jsSnapshot.erase("files"); jsSnapshot.erase("frozen_members"); jsSnapshot.erase("files_index"); jsItems.push_back(std::move(jsSnapshot)); }
        return {200, {{"items", jsItems}}};
    }
    if (strOperation == "snapshot-get" || strOperation == "snapshot-export") {
        const std::string strId = jsInput.value("snapshot_id", "");
        Json jsSnapshot = workflow::read(*m_meta, snapshotKey(strProjectId, strId));
        if (jsSnapshot.empty()) return workflowError(404, "not_found", "交付清单不存在");
        const Json jsIndex = jsSnapshot.value("files_index", Json::object());
        jsSnapshot.erase("files_index");
        if (strOperation == "snapshot-export") {
            if (jsSnapshot.value("state", "") != "FROZEN" || jsSnapshot.value("delivery_status", "") != "ACTIVE")
                return workflowError(409, "snapshot_withdrawn", "清单尚未冻结或已停用，不能正式交付");
            // 证据正文按摘要索引逐文件校验后才交付（方案 D）；正文缺失/不符一律拒绝，
            // 绝不静默降级；离线 export-training 具备从 ChunkStore 确定性重建的能力。
            const Json jsEvidence = workflow::read(*m_meta, evidenceKey(strProjectId, strId));
            if (jsEvidence.empty() || jsIndex.empty())
                return workflowError(409, "snapshot_evidence_unavailable", "证据正文缺失，请用停机 export-training 重建");
            for (auto iterFile = jsIndex.begin(); iterFile != jsIndex.end(); ++iterFile) {
                if (!jsEvidence.contains(iterFile.key()) ||
                    sha256Hex(jsEvidence[iterFile.key()].get<std::string>()) != iterFile.value().value("sha256", ""))
                    return workflowError(409, "snapshot_evidence_inconsistent", "证据正文与清单摘要不符，拒绝交付");
            }
            jsSnapshot["files"] = jsEvidence;
        }
        return {200, jsSnapshot};
    }
    // 项目质量配置是独立资源：旧 quality_workflow 开关只约束旧流转，启用新配置前就要能创建。
    const bool bProjectQuality =
        strOperation == "project-config-create" || strOperation == "activation-set";
    if (!bEnabled && !bProjectQuality && strOperation != "enable" && strOperation.rfind("user-", 0) != 0)
        return workflowError(409, "workflow_disabled", "请由管理员启用标注质检流程");
    if (strIdempotencyKey.empty() || strIdempotencyKey.size() > 128)
        return workflowError(400, "invalid_request", "写操作必须提供有效的防重复提交编号");
    if (dumpJson(jsInput).size() > 1024 * 1024) return workflowError(413, "request_too_large", "请求内容过大");
    const std::string strCommandOp =
        strOperation == "project-config-create" ? std::string(cmd::kCreateQualityProjectConfig)
        : strOperation == "activation-set" ? std::string(cmd::kSetQualityProjectActivation)
                                           : std::string("quality_workflow");
    // 训练冻结的逐集来源唯一性从 cv40 起生效；其它 quality_workflow 写请求仍用 cv10。
    // 历史 quality_workflow 最低版本（7）不变，旧日志按旧语义重放。
    // cv45：review 追加与 snapshot-freeze 是 native producer。marker 激活后即使
    // enabled=false 也必须使用精确 cv45；其它 quality_workflow 操作不因此抬高版本。
    const bool bLineageProducer =
        strOperation == "review" || strOperation == "snapshot-freeze";
    lineage::AtomicOutboxGateState lineageGate;
    if (bLineageProducer) {
        std::string strLineageGateError;
        if (!lineage::readAtomicOutboxGate(*m_meta, lineageGate, strLineageGateError)) {
            return workflowError(503, "database_unavailable", strLineageGateError);
        }
    }
    const uint64_t u64CommandVersion =
        bProjectQuality ? cmd::kQualityProjectConfigCommandVersion
        : lineageGate.m_bMarker ? cmd::kAtomicOutboxCommandVersion
        : strOperation == "snapshot-freeze" ? cmd::kTrainingFreezeUniqueSourceCommandVersion
                                            : cmd::kQualityWorkflowWriteCommandVersion;
    Json jsCmd = {{"op", strCommandOp}, {"cv", u64CommandVersion}, {"operation", strOperation},
        {"project_id", strProjectId}, {"actor_id", strUserId}, {"session_digest", strSessionDigest},
        {"input", jsInput}, {"now_ms", epochMsNow()}, {"created_at", nowRfc3339()},
        {"idempotency_tenant", strProjectId.empty() ? "admin" : strProjectId},
        {"idempotency_key", "workflow/" + strUserId + "/" + strOperation + "/" + strIdempotencyKey},
        {"idempotency_fingerprint", sha256Hex(dumpJson(jsInput))}, {"idempotency_status", 200}};
    // 解释版本：本轮修改了 retry/ACCEPT/recheck 的 apply 语义，新 Leader 显式写 2；
    // 旧日志没有该字段时按 1 确定性重放，不提升命令版本（cv 仍为 10）。
    if (!bProjectQuality) jsCmd["quality_interpretation_version"] = uint64_t{2};
    if (bProjectQuality) {
        if (strProjectId.empty()) return workflowError(400, "invalid_request", "缺少项目上下文");
        if (strOperation == "project-config-create") {
            // 请求侧预检：结构校验与 apply 侧同一 helper；非法配置不落日志、不写成功幂等记录。
            if (!jsInput.contains("config") || !jsInput["config"].is_object())
                return workflowError(422, "invalid_request", "config：配置内容必须是对象");
            const Json jsConfig = jsInput["config"];
            if (const auto optError = workflow::validateProjectConfig(jsConfig)) {
                const std::string strField =
                    optError->m_strField.empty() ? std::string("config") : optError->m_strField;
                return workflowError(422, "invalid_request", strField + "：" + optError->m_strMessage);
            }
            // 大小上限只在创建/合并边界校验：存量记录可能超限，读取侧不据此拒绝启用。
            if (const auto optError = workflow::validateProjectConfigSize(jsConfig)) {
                const std::string strField =
                    optError->m_strField.empty() ? std::string("config") : optError->m_strField;
                return workflowError(422, "invalid_request", strField + "：" + optError->m_strMessage);
            }
            jsCmd["config"] = jsConfig;
        } else {
            // 只对新操作校验新字段类型：旧 op 的输入校验保持原样，不受这次接线影响。
            for (const char *szField : {"config_id", "config_digest"})
                if (jsInput.contains(szField) && !jsInput[szField].is_string())
                    return workflowError(422, "invalid_request", std::string(szField) + " 必须为字符串");
            if (!jsInput.contains("expected_revision"))
                return workflowError(422, "invalid_request",
                                     "缺少 expected_revision（防并发修改），请刷新后重试");
            if (!jsInput.contains("enabled") || !jsInput["enabled"].is_boolean())
                return workflowError(422, "invalid_request", "enabled 必须为布尔值");
            const bool bEnable = jsInput["enabled"].get<bool>();
            const std::string strConfigId = jsInput.value("config_id", "");
            const std::string strConfigDigest = jsInput.value("config_digest", "");
            if (bEnable && (strConfigId.empty() || strConfigDigest.empty()))
                return workflowError(422, "invalid_request", "启用时必须提供 config_id 与 config_digest");
            jsCmd["expected_revision"] = jsInput["expected_revision"];
            jsCmd["enabled"] = bEnable;
            jsCmd["config_id"] = strConfigId;
            jsCmd["config_digest"] = strConfigDigest;
            jsCmd["updated_at"] = jsCmd["created_at"];
        }
    }
    if (strOperation == "backfill") {
        jsCmd["annotation_prefix"] = m_config.m_strAnnotationPathPrefixV2;
        jsCmd["legacy_annotation_prefix"] = m_config.m_strAnnotationPathPrefix;
    }
    if (strOperation == "config-update") {
        // 请求侧预检：cv=9 配置补丁按白名单/类型/范围校验，与 apply 侧同一 helper。
        // 通过之前不调用 commit()；非法补丁既不落日志，也不产生成功幂等记录。
        Json jsMerged;
        if (const auto optError = workflow::mergeConfig(workflow::config(*m_meta),
                                                        jsInput.value("config", Json::object()), jsMerged)) {
            const std::string strField = optError->m_strField.empty() ? std::string("config") : optError->m_strField;
            return workflowError(422, "invalid_request", strField + "：" + optError->m_strMessage);
        }
    }
    if (strOperation == "review") {
        // 人工语义确认（证据契约 §5）：事件覆盖与证据引用要读当前报告，只在请求侧预检。
        // 解析出的集合随命令下发，apply 不读报告与标注 Blob，重放得到同一结论。
        const Json jsFlow = workflow::read(
            *m_meta, workflow::key(strProjectId, jsInput.value("package_id", ""),
                                   jsInput.value("episode_index", uint64_t{0})));
        if (jsFlow.is_object() && !jsFlow.empty()) {
            const Json jsFlowMode = jsFlow.value("quality_mode", Json());
            const bool bQualityFlow =
                (jsFlowMode.is_string() &&
                 jsFlowMode.get<std::string>() == workflow::kQualityModeAnnotatedMultimodalV1) ||
                (jsFlow.value("quality_report_schema_version", Json()).is_string() &&
                 jsFlow.value("quality_report_schema_version", std::string()) == "2");
            if (bQualityFlow) {
                const Json jsFlowQcRef = jsFlow.value("qc_ref", Json());
                if (!jsFlowQcRef.is_object() || jsFlowQcRef.empty() ||
                    jsInput.value("qc_ref", Json()) != jsFlowQcRef)
                    return workflowError(409, "qc_stale", "审核依据已改变，请查看本轮检查结果");
                // 可接受限制的 path 证据：请求侧按 4MiB 读取正文复核摘要；apply 只核对
                // 清单路径与对象元数据，不在状态机内读 Blob。
                const auto optQcVersion = m_meta->getPackageVersion(
                    jsFlowQcRef.value("package_id", ""),
                    jsFlowQcRef.value("version", uint64_t{0}));
                if (optQcVersion.has_value()) {
                    const VersionStore qcVersion = versionFromJson(*optQcVersion);
                    workflow::MmEvidenceExpectation limitExpect;
                    if (qcVersion.m_optManifest.has_value())
                        fillManifestEvidence(*m_meta, *qcVersion.m_optManifest, limitExpect);
                    for (const Json &jsResolution :
                         jsInput.value("issue_resolutions", Json::array())) {
                        if (!jsResolution.is_object() ||
                            jsResolution.value("status", std::string()) != "accepted_limitation")
                            continue;
                        for (const Json &jsItem :
                             jsResolution.value("evidence", Json::array())) {
                            if (!jsItem.is_object() ||
                                !jsItem.value("blob_id", std::string()).empty())
                                continue;
                            const std::string strPath = jsItem.value("path", std::string());
                            const auto iterEntry = limitExpect.m_mapEntries.find(strPath);
                            if (iterEntry == limitExpect.m_mapEntries.end())
                                return workflowError(422, "invalid_request",
                                                     "限制证据不在本次质检结果清单内：" + strPath);
                            std::string strBytes;
                            if (!readBlobFromMetadata(strProjectId, iterEntry->second.m_strBlobId,
                                                      strBytes, 4ULL << 20))
                                return workflowError(422, "invalid_request",
                                                     "限制证据不可读取或超过 4MiB：" + strPath);
                            if (sha256Hex(strBytes) !=
                                jsItem.value("sha256", std::string()))
                                return workflowError(422, "invalid_request",
                                                     "限制证据摘要校验失败：" + strPath);
                        }
                    }
                }
                workflow::EventConfirmationExpectation confirmExpect;
                confirmExpect.m_bRequireCoverage =
                    jsInput.value("decision", std::string()) == "ACCEPT";
                if (const auto optEvents = submittedEventIds(strProjectId, jsFlow);
                    optEvents.has_value()) {
                    confirmExpect.m_setEventIds = *optEvents;
                    confirmExpect.m_bEventSetKnown = true;
                }
                // 报告只在需要核验证据 ID 时读取：退回/隔离不因报告暂时不可读被卡住。
                const Json jsConfirmations =
                    jsInput.value("event_confirmations", Json::array());
                if (jsConfirmations.is_array() && !jsConfirmations.empty()) {
                    const std::string strQcPackage = jsFlowQcRef.value("package_id", "");
                    const uint64_t u64QcVersion = jsFlowQcRef.value("version", uint64_t{0});
                    if (strQcPackage.empty() || u64QcVersion == 0)
                        return workflowError(409, "invalid_state",
                                             "质检报告不可读取，不能核验语义确认");
                    std::string strReadError;
                    const auto optReport = readQcReport(
                        strProjectId, strQcPackage, u64QcVersion,
                        jsInput.value("episode_index", uint64_t{0}), &strReadError);
                    if (!optReport.has_value())
                        return workflowError(409, "invalid_state",
                                             strReadError.empty()
                                                 ? std::string("质检报告不可读取")
                                                 : strReadError);
                    const std::string strReportSha = jsFlowQcRef.value("report_sha256", "");
                    if (!strReportSha.empty() && optReport->second != strReportSha)
                        return workflowError(409, "qc_stale", "质检报告已更新，请刷新后重试");
                    const Json jsEvidenceIndex =
                        optReport->first.value("evidence_index", Json::array());
                    for (const Json &jsItem : jsEvidenceIndex) {
                        if (!jsItem.is_object()) continue;
                        const std::string strEvidenceId = jsItem.value("evidence_id", "");
                        if (!strEvidenceId.empty())
                            confirmExpect.m_setEvidenceIds.insert(strEvidenceId);
                    }
                    confirmExpect.m_bEvidenceSetKnown = jsEvidenceIndex.is_array();
                }
                // 新请求由当前 Leader 生成，按新语义校验；旧日志走 apply 的解释版本分支。
                confirmExpect.m_bStrictAcceptSemantics = true;
                if (const std::string strConfirmError =
                        workflow::validateEventConfirmations(jsInput, confirmExpect);
                    !strConfirmError.empty())
                    return workflowError(422, "invalid_request", strConfirmError);
                Json jsEventIds = Json::array();
                for (const std::string &strId : confirmExpect.m_setEventIds)
                    jsEventIds.push_back(strId);
                Json jsEvidenceIds = Json::array();
                for (const std::string &strId : confirmExpect.m_setEvidenceIds)
                    jsEvidenceIds.push_back(strId);
                jsCmd["review_event_ids"] = jsEventIds;
                jsCmd["review_event_set_known"] = confirmExpect.m_bEventSetKnown;
                jsCmd["review_evidence_ids"] = jsEvidenceIds;
                jsCmd["review_evidence_set_known"] = confirmExpect.m_bEvidenceSetKnown;
                // 定义绑定：Leader 从冻结配置计算标签定义摘要，apply 用同一函数复核。
                const Json jsFrozenConfig = frozenQualityConfig(*m_meta, jsFlow);
                jsCmd["label_definitions_digest"] = workflow::labelDefinitionsDigest(
                    jsFrozenConfig.value("labels", Json::array()));
                // 需处理问题超过内联上限时，accepted_limitation 的事实从报告分片读取后
                // 冻结进命令（B）：apply 不读报告、不依赖 flow 是否保存了该问题对象。
                const Json jsResolutionsInput =
                    jsInput.value("issue_resolutions", Json::array());
                std::set<std::string> setInlineIssues;
                for (const Json &jsIssue : jsFlow.value("must_handle_issues", Json::array()))
                    if (jsIssue.is_object())
                        setInlineIssues.insert(jsIssue.value("issue_id", std::string()));
                bool bNeedIssueFacts = false;
                if (jsResolutionsInput.is_array()) {
                    for (const Json &jsResolution : jsResolutionsInput) {
                        if (!jsResolution.is_object() ||
                            jsResolution.value("status", std::string()) !=
                                "accepted_limitation")
                            continue;
                        if (!setInlineIssues.contains(
                                jsResolution.value("issue_id", std::string())))
                            bNeedIssueFacts = true;
                    }
                }
                Json jsIssueFacts = Json::array();
                if (bNeedIssueFacts) {
                    std::string strIssuesError;
                    const auto optIssues = readQcReportIssues(strProjectId, jsFlowQcRef,
                                                              &strIssuesError);
                    if (!optIssues.has_value())
                        return workflowError(409, "invalid_state",
                                             strIssuesError.empty()
                                                 ? std::string("质检报告不可读取，不能核验限制依据")
                                                 : strIssuesError);
                    // 报告正文不带 issue_id：用与核验、分页同一个 issueIdFor 重建映射。
                    // 自造公式会让除位置 0 以外的每条问题都对不上 must_handle_ids，审核被
                    // 判成 qc_stale 或拿不到问题事实。
                    const std::string strReportSha =
                        jsFlowQcRef.value("report_sha256", std::string());
                    std::map<std::string, Json> mapReportIssues;
                    for (size_t nIndex = 0; nIndex < optIssues->size(); ++nIndex) {
                        const Json &jsIssue = (*optIssues)[nIndex];
                        if (!jsIssue.is_object()) continue;
                        mapReportIssues.emplace(
                            workflow::issueIdFor(strReportSha, jsIssue, nIndex), jsIssue);
                    }
                    for (const Json &jsResolution : jsResolutionsInput) {
                        if (!jsResolution.is_object() ||
                            jsResolution.value("status", std::string()) !=
                                "accepted_limitation")
                            continue;
                        const std::string strIssueId =
                            jsResolution.value("issue_id", std::string());
                        if (setInlineIssues.contains(strIssueId)) continue;
                        const auto iterIssue = mapReportIssues.find(strIssueId);
                        if (iterIssue == mapReportIssues.end())
                            return workflowError(409, "qc_stale",
                                                 "问题不在当前报告中，请刷新后重试");
                        const Json &jsIssue = iterIssue->second;
                        // 冻结完整明细再叠加派生规则/类别：apply 只读冻结事实，
                        // 报告里没写的身份/配置/未知事实标记也必须随命令到达，否则
                        // 明细中“不能作为限制”的标记会在截断路径上丢失。
                        Json jsFact = jsIssue;
                        jsFact["issue_id"] = strIssueId;
                        jsFact["rule"] = jsIssue.value("rule", std::string());
                        jsFact["category"] =
                            jsIssue.value("category", jsIssue.value("class", Json("")));
                        jsIssueFacts.push_back(std::move(jsFact));
                    }
                }
                jsCmd["review_issue_facts"] = jsIssueFacts;
            } else if (jsInput.value("decision", std::string()) == "ACCEPT" ||
                       jsInput.contains("event_confirmations")) {
                // attach the reviewer's per-event semantic/time/arm confirmations. Freeze the
                // submitted event IDs into the command so apply can verify exact coverage.
                workflow::EventConfirmationExpectation confirmExpect;
                confirmExpect.m_bRequireCoverage =
                    jsInput.value("decision", std::string()) == "ACCEPT";
                confirmExpect.m_bStrictAcceptSemantics = true;
                const auto optEvents = submittedEventIds(strProjectId, jsFlow);
                if (optEvents.has_value()) {
                    confirmExpect.m_setEventIds = *optEvents;
                    confirmExpect.m_bEventSetKnown = true;
                } else if (jsInput.value("decision", std::string()) == "ACCEPT") {
                    return workflowError(409, "invalid_state",
                                         "已提交事件集不可读取，不能逐段审核");
                }
                if (const std::string strConfirmError =
                        workflow::validateEventConfirmations(jsInput, confirmExpect);
                    !strConfirmError.empty())
                    return workflowError(422, "invalid_request", strConfirmError);
                Json jsEventIds = Json::array();
                for (const std::string &strId : confirmExpect.m_setEventIds)
                    jsEventIds.push_back(strId);
                jsCmd["review_event_ids"] = jsEventIds;
                jsCmd["review_event_set_known"] = confirmExpect.m_bEventSetKnown;
                jsCmd["review_evidence_ids"] = Json::array();
                jsCmd["review_evidence_set_known"] = false;
            }
        }
    }
    if (strOperation == "recheck") {
        // 显式复检可换配置（§4.2）：目标配置必须存在、摘要一致且结构合法，正文与能力要求
        // 随命令冻结，apply 只做确定性复核，不读文件/时钟。
        const std::string strConfigId = jsInput.value("config_id", std::string());
        const std::string strConfigDigest = jsInput.value("config_digest", std::string());
        const Json jsFlow = workflow::read(
            *m_meta, workflow::key(strProjectId, jsInput.value("package_id", ""),
                                   jsInput.value("episode_index", uint64_t{0})));
        const std::string strCurrentConfigId = jsFlow.value("quality_config_id", "");
        const std::string strCurrentConfigDigest = jsFlow.value("quality_config_digest", "");
        // 同配置复检保持旧表单兼容：只带当前 config_id（或当前 id+digest）视为沿用。
        const bool bSameConfig = !strConfigId.empty() &&
            strConfigId == strCurrentConfigId &&
            (strConfigDigest.empty() || strConfigDigest == strCurrentConfigDigest);
        if (strConfigId.empty() && !strConfigDigest.empty())
            return workflowError(422, "invalid_request",
                                 "更换配置必须同时提供 config_id 与 config_digest");
        if (!strConfigId.empty() && !bSameConfig && strConfigDigest.empty())
            return workflowError(422, "invalid_request",
                                 "更换配置必须同时提供 config_id 与 config_digest");
        if (!strConfigId.empty() && !bSameConfig) {
            const auto optRaw = m_meta->getGeneric(
                MetaState::cfMeta(), workflow::projectConfigKey(strProjectId, strConfigId));
            if (!optRaw.has_value())
                return workflowError(409, "invalid_state", "目标质量配置不存在");
            Json jsRecord;
            try {
                jsRecord = parseJsonStrict(*optRaw, "project config");
            } catch (const std::exception &) {
                return workflowError(409, "invalid_state", "目标质量配置损坏");
            }
            const Json jsConfig = jsRecord.value("config", Json::object());
            if (jsRecord.value("config_digest", std::string()) != strConfigDigest ||
                workflow::projectConfigDigest(jsConfig) != strConfigDigest)
                return workflowError(409, "invalid_state", "目标质量配置已变化或摘要不符");
            if (const auto optError = workflow::validateProjectConfig(jsConfig))
                return workflowError(422, "invalid_request",
                                     (optError->m_strField.empty() ? std::string("config")
                                                                   : optError->m_strField) +
                                         "：" + optError->m_strMessage);
            const std::string strReportSchema = jsConfig.value("report_schema_version", "");
            if (strReportSchema != "2")
                return workflowError(422, "invalid_request", "目标配置的报告格式版本不是 2");
            const std::string strContract = jsConfig.contains("config_contract_version")
                                                ? jsConfig.value("config_contract_version", "")
                                                : std::string("0");
            jsCmd["target_quality_config"] = jsConfig;
            jsCmd["target_quality_config_id"] = strConfigId;
            jsCmd["target_quality_config_digest"] = strConfigDigest;
            jsCmd["target_report_schema_version"] = strReportSchema;
            jsCmd["target_required_capabilities"] = {
                {"converter", "lerobot-event-qc"},
                {"modes", Json::array({workflow::kQualityModeAnnotatedMultimodalV1})},
                {"report_schema_versions", Json::array({strReportSchema})},
                {"qc_rule_versions", Json::array({jsConfig.value("rules_version", "")})},
                {"extractor_versions", Json::array({jsConfig.value("extractor_version", "")})},
                {"config_contract_versions", Json::array({strContract})}};
        }
    }
    if (strOperation == "snapshot-freeze") {
        const Json jsSnapshot = workflow::read(*m_meta, snapshotKey(strProjectId, jsInput.value("snapshot_id", "")));
        Json jsBlobs = Json::object();
        Json jsFreezeConfig;
        std::string strConfigError;
        if (!workflow::loadConfig(*m_meta, jsFreezeConfig, strConfigError))
            return workflowError(409, "config_unavailable", strConfigError);
        const uint64_t u64MaxFile = jsFreezeConfig.value("evidence_max_file_bytes", uint64_t{4} << 20);
        const uint64_t u64MaxTotal = jsFreezeConfig.value("evidence_max_total_bytes", uint64_t{16} << 20);
        uint64_t u64TotalBytes = 0;
        for (const Json &jsMember : jsSnapshot.value("members", Json::array())) {
            if (!jsMember.is_object() || !jsMember.value("package_id", Json()).is_string() || !jsMember.value("episode_index", Json()).is_number_unsigned()) return workflowError(422, "invalid_request", "清单成员格式错误");
            const Json jsFlow = workflow::read(*m_meta, workflow::key(strProjectId, jsMember["package_id"].get<std::string>(), jsMember["episode_index"].get<uint64_t>()));
            const auto optVersion = m_meta->getPackageVersion(jsMember["package_id"].get<std::string>(), jsFlow.value("annotation_version", uint64_t{0}));
            if (!optVersion.has_value()) return workflowError(409, "source_unavailable", "标注版本无法读取，草稿保留");
            const Json jsVersion = parseJsonStrict(*optVersion, "annotation version");
            std::vector<std::string> vIds;
            for (const Json &jsEntry : jsVersion.value("manifest", Json::object()).value("entries", Json::array())) {
                const auto optObject = m_meta->getObject(jsEntry.value("blob_id", ""));
                if (optObject.has_value() && (optObject->m_strSha256 == jsFlow.value("annotation_digest", "") || jsEntry.value("path", "") == "conversion/report.json")) vIds.push_back(jsEntry.value("blob_id", ""));
            }
            const Json jsQc = jsFlow.value("qc_ref", Json::object());
            vIds.push_back(jsQc.value("report_blob_id", ""));
            for (const std::string &strId : vIds) {
                if (jsBlobs.contains(strId)) continue;
                std::string strBytes;
                // 证据上限来自质检配置（方案 C/D）：请求侧预检，apply 侧按同一配置复检。
                // 先比较剩余额度再累加，避免加法溢出；读不到的配置在上方统一拒绝。
                if (strId.empty() || !readBlobFromMetadata(strProjectId, strId, strBytes, u64MaxFile)) return workflowError(409, "source_unavailable", "交付证据暂时无法读取，草稿保留");
                if (strBytes.size() > u64MaxTotal - u64TotalBytes) return workflowError(413, "request_too_large", "交付证据超过配置上限，请拆分选数草稿");
                u64TotalBytes += strBytes.size();
                jsBlobs[strId] = strBytes;
            }
        }
        jsCmd["evidence_blobs"] = jsBlobs;
    }
    jsCmd["idempotency_created_at_ms"] = jsCmd["now_ms"];
    qualityFailpointBeforeCommit(strOperation);
    // 首次执行标记由 apply 在幂等记录的分支里给出，请求前不查幂等键。
    //
    // - 提交前查键与提交之间没有其他写者，但多出一个请求周期、一次读路径和一条与业务无关
    //   的判定来源，且无法覆盖“同键并发两条请求都在提交前看到空”的窗口。
    // - apply 内先看幂等记录再决定是否首次执行，与写入同处一个确定性分支，Follower 重放
    //   同一日志得到同一结论；标记只随 apply 外层 envelope 返回，不写流转、不改响应正文。
    const auto optResult = commit(dumpJson(jsCmd));
    if (!optResult.has_value()) return workflowError(503, "database_unavailable", "操作尚未确认，请使用相同请求编号重试");
    const Json jsApplied = parseJsonStrict(*optResult, "workflow result");
    if (!jsApplied.value("ok", false)) {
        const std::string strCode = jsApplied.value("code", "invalid_state");
        // 提交侧版本门控与 cv45 过期生产者命令尚未写入日志，遵循管理接口可重试的 503 契约。
        const int nStatus =
            (strCode == lineage::kAtomicOutboxRequiredCode || strCode == "lineage_projection_required")
                ? 503
                : workflow::httpErrorStatus(strCode);
        EngineResult resError = workflowError(nStatus, strCode, jsApplied.value("message", "操作失败"));
        if (jsApplied.contains("response")) resError.m_jsBody["details"] = jsApplied["response"];
        return resError;
    }
    const Json jsAppliedResponse = jsApplied.value("response", Json::object());
    // 复检指标不再在这里计：本入口在接收转发结果的 Follower 上同样会执行，计在这里会把
    // 一次复检记到 Follower 头上。归属统一在真正完成 propose 的节点上结算
    // （engine_adminqueue.cpp 的本地 commit 与 engine_rpc_backend.cpp 的 onPropose），
    // 依据同一条命令的 apply 外层信封标记。
    return {200, jsAppliedResponse};
}

std::string DistributedEngine::applyWorkflowRequest(const Json &jsCmd) {
    const std::string strProject = jsCmd.value("project_id", "");
    const std::string strUser = jsCmd.value("actor_id", "");
    const std::string strOperation = jsCmd.value("operation", "");
    const Json jsInput = jsCmd.value("input", Json::object());
    if (!validWorkflowInput(jsInput)) return applyResult(false, "invalid_request", "请求格式错误", Json::object());
    // 解释版本决定 apply 语义：缺失按 1（旧日志），只接受 1 与 2。
    //
    // 先做类型判定再取值：直接 value<uint64_t>() 遇到字符串、布尔、null 或浮点会抛异常，
    // 状态机内抛异常会让整条日志重放中断，而不是确定性地拒绝这一条命令。
    uint64_t u64InterpretationVersion = 1;
    const auto iterInterpretation = jsCmd.find("quality_interpretation_version");
    if (iterInterpretation != jsCmd.end()) {
        // 只接受非负整数：字符串、布尔、null、浮点与负数都确定性拒绝，不取近似值。
        std::optional<uint64_t> optVersion;
        if (iterInterpretation->is_number_unsigned()) {
            optVersion = iterInterpretation->get<uint64_t>();
        } else if (iterInterpretation->is_number_integer()) {
            const int64_t i64Value = iterInterpretation->get<int64_t>();
            if (i64Value >= 0) optVersion = static_cast<uint64_t>(i64Value);
        }
        if (!optVersion.has_value())
            return applyResult(false, "invalid_request", "命令解释版本不受支持", Json::object());
        u64InterpretationVersion = *optVersion;
        if (u64InterpretationVersion != 1 && u64InterpretationVersion != 2)
            return applyResult(false, "invalid_request", "命令解释版本不受支持", Json::object());
    }
    const bool bInterpretationV2 = u64InterpretationVersion >= 2;
    const std::string strCreated = jsCmd.value("created_at", "");
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    if (!workflowActorAllowed(strProject, strUser, jsCmd.value("session_digest", ""), permissionForOperation(strOperation), i64Now))
        return applyResult(false, "forbidden", "权限或登录状态已改变", Json::object());
    if (idempotencyConflict(*m_meta, jsCmd)) return applyResult(false, "idempotency_conflict", "同一编号的请求内容不同", Json::object());
    // 首次执行判定只在这里做一次：与幂等记录读取同处一个确定性分支，Follower 重放同一
    // 日志得到同一结论。分支标记随后只进 apply 外层 envelope，不写流转、不进响应正文。
    bool bIdempotentReplay = false;
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        // 幂等重放返回首次响应原文，不加任何标记：同一请求两次响应的业务正文必须一致。
        bIdempotentReplay = true;
        return applyResult(true, "ok", "", *optReplay);
    }
    std::vector<MetaState::RawWrite> vWrites;
    Json jsResponse;
    auto fnFail = [](const std::string &strCode, const std::string &strMessage) { return applyResult(false, strCode, strMessage, Json::object()); };
    const std::string strPackage = jsInput.value("package_id", "");
    const uint64_t u64Episode = jsInput.value("episode_index", uint64_t{0});
    const std::string strFlowKey = workflow::key(strProject, strPackage, u64Episode);
    Json jsFlow = workflow::read(*m_meta, strFlowKey);
    auto fnUserCanAnnotate = [&](const std::string &strAssignee) {
        const auto optUser = loadUserById(strAssignee);
        if (!optUser.has_value() || optUser->m_bDisabled) return false;
        if (optUser->m_bAdmin) return true;
        const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyUserProject(strAssignee, strProject));
        const auto optGrant = optRaw.has_value() ? decodeUserProject(*optRaw) : std::optional<WebUserProjectRecord>();
        return optGrant.has_value() && hasProjectPermission(projectPermissions(optGrant->m_jsPermissions, optGrant->m_bCanWrite), "annotation.edit");
    };
    if (strOperation == "enable") {
        workflow::put(vWrites, workflow::kFeature, {{"enabled", true}, {"created_at", strCreated}, {"created_by", strUser}});
        // 幂等补写缺省质检配置（已有配置不动；enable 不得覆盖管理员的演进）。
        if (workflow::config(*m_meta).empty()) workflow::put(vWrites, workflow::kConfig, workflow::defaultConfig());
        jsResponse = {{"enabled", true}};
    } else if (strOperation == "user-permissions") {
        const std::string strTarget = jsInput.value("user_id", "");
        const std::string strTargetProject = jsInput.value("target_project_id", "");
        if (!loadUserById(strTarget).has_value() || !m_meta->getProjectRecord(strTargetProject).has_value()) return fnFail("not_found", "用户或项目不存在");
        if (!validProjectPermissions(jsInput.value("permissions", Json()))) return fnFail("invalid_request", "权限集合不合法");
        WebUserProjectRecord grant;
        grant.m_strUserId = strTarget;
        grant.m_strProjectId = strTargetProject;
        grant.m_jsPermissions = projectPermissions(jsInput["permissions"], false);
        grant.m_bCanWrite = grant.m_jsPermissions.size() > 1;
        workflow::put(vWrites, "feature/project_permissions_v1", {{"enabled", true}});
        if (grant.m_jsPermissions.empty()) vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(), keyUserProject(strTarget, strTargetProject)));
        else vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyUserProject(strTarget, strTargetProject), encodeUserProject(grant)));
        jsResponse = {{"user_id", strTarget}, {"project_id", strTargetProject}, {"permissions", grant.m_jsPermissions}, {"can_write", grant.m_bCanWrite}};
    } else if (strOperation == "user-update") {
        const std::string strTarget = jsInput.value("user_id", "");
        auto optTarget = loadUserById(strTarget);
        if (!optTarget.has_value()) return fnFail("not_found", "用户不存在");
        const bool bDisabled = jsInput.value("disabled", optTarget->m_bDisabled);
        const bool bAdmin = jsInput.value("admin", optTarget->m_bAdmin);
        if (optTarget->m_bAdmin && (bDisabled || !bAdmin) && !hasOtherEnabledAdmin(strTarget)) return fnFail("cannot_disable_last_admin", "不能停用或降级最后一个管理员");
        if (bDisabled && !optTarget->m_bDisabled) {
            const CredentialRevokeWater water = readUserSessionRevokeWater(strTarget);
            Json jsWater = {{"revoked_at_ms", std::max(water.m_i64RevokedAtMs, i64Now)}};
            if (credentialOrderEnabled()) jsWater["revoked_through_index"] = std::max(water.m_u64RevokedThroughIndex, jsCmd.value("apply_index", uint64_t{0}));
            else if (water.m_u64RevokedThroughIndex > 0) jsWater["revoked_through_index"] = water.m_u64RevokedThroughIndex;
            workflow::put(vWrites, keyUserSessionRevokeWater(strTarget), jsWater);
        }
        optTarget->m_bDisabled = bDisabled;
        optTarget->m_bAdmin = bAdmin;
        vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyUser(strTarget), encodeWebUser(*optTarget)));
        vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyUserName(optTarget->m_strUsernameNormalized), encodeWebUser(*optTarget)));
        jsResponse = {{"user_id", strTarget}, {"disabled", bDisabled}, {"admin", bAdmin}};
    } else if (strOperation == "config-update") {
        // 方案 C：质检配置演进（合并到当前记录，未给字段保留现值；首写落在缺省上）。
        const Json jsNext = jsInput.value("config", Json::object());
        if (!jsNext.is_object() || jsNext.empty()) return fnFail("invalid_request", "配置内容不能为空");
        if (commandVersionOf(jsCmd) >= cmd::kQualityWorkflowSafetyCommandVersion) {
            // cv=9：按声明字段白名单、类型/范围与跨字段约束校验；apply 侧基于施加时的
            // 最新配置重新合并校验，覆盖预检后配置变化的交错。
            Json jsMerged;
            if (const auto optError = workflow::mergeConfig(workflow::config(*m_meta), jsNext, jsMerged)) {
                const std::string strField = optError->m_strField.empty() ? std::string("config") : optError->m_strField;
                return fnFail("invalid_request", strField + "：" + optError->m_strMessage);
            }
            jsMerged["updated_at"] = strCreated; jsMerged["updated_by"] = strUser;
            workflow::put(vWrites, workflow::kConfig, jsMerged);
            jsResponse = jsMerged;
        } else {
            // 旧日志保留旧语义：原本能成功落库的输入仍原样合并落库
            //
            // - 只有旧实现会抛类型异常的窄形状（五个字符串字段出现非字符串）确定性转为invalid_requ
            // est，让 lastApplied 正常推进。
            // - 不得把 cv=9的白名单/范围/跨字段约束用于旧日志。
            std::string strLegacyField;
            if (workflow::hasLegacyInvalidConfigField(jsInput, strLegacyField)) {
                logWarn("engine.workflow_legacy_config_recovered",
                        {{"index", jsCmd.value("apply_index", uint64_t{0})},
                         {"op", "quality_workflow"}, {"operation", "config-update"},
                         {"field", strLegacyField},
                         {"reason", "legacy_type_error_deterministically_rejected"},
                         {"interpretation_version", cmd::kQualityWorkflowSafetyCommandVersion}});
                return fnFail("invalid_request", "配置字段类型不正确：" + strLegacyField);
            }
            const std::set<std::string> setAllowedConfigs = {"quality_workflow_defaults_v1"};
            const auto fnString = [&](const char *szField) { return jsNext.value(szField, ""); };
            if (jsNext.contains("qc_config_version") && !setAllowedConfigs.contains(fnString("qc_config_version")))
                return fnFail("invalid_request", "不支持的质检配置版本（Worker 未实现）");
            for (const char *szField : {"qc_rule_version", "extractor_version", "ontology_version", "robot_profile_version"})
                if (jsNext.contains(szField) && fnString(szField).empty()) return fnFail("invalid_request", std::string("配置字段不能为空：") + szField);
            if (jsNext.contains("template_versions")) {
                const Json jsTemplates = jsNext.value("template_versions", Json::object());
                if (!jsTemplates.is_object() || jsTemplates.empty()) return fnFail("invalid_request", "template_versions 必须是非空对象");
                for (auto iterTemplate = jsTemplates.begin(); iterTemplate != jsTemplates.end(); ++iterTemplate)
                    if (!iterTemplate.value().is_string()) return fnFail("invalid_request", "模板版本值必须是字符串");
            }
            for (const char *szField : {"evidence_max_total_bytes", "evidence_max_file_bytes"})
                if (jsNext.contains(szField) && (!jsNext[szField].is_number_unsigned() || jsNext[szField].get<uint64_t>() == 0))
                    return fnFail("invalid_request", std::string("证据上限必须为正整数：") + szField);
            if (jsNext.contains("purge_retention_days") && (!jsNext["purge_retention_days"].is_number_unsigned()))
                return fnFail("invalid_request", "purge_retention_days 必须为非负整数");
            Json jsMerged = workflow::config(*m_meta);
            if (jsMerged.empty()) jsMerged = workflow::defaultConfig();
            for (auto iterNext = jsNext.begin(); iterNext != jsNext.end(); ++iterNext) jsMerged[iterNext.key()] = iterNext.value();
            jsMerged["updated_at"] = strCreated; jsMerged["updated_by"] = strUser;
            workflow::put(vWrites, workflow::kConfig, jsMerged);
            jsResponse = jsMerged;
        }
    } else if (strOperation == "review" || strOperation == "recheck" || strOperation == "rework" || strOperation == "assign" || strOperation == "escalate" ||
               strOperation == "retry" || strOperation == "restore" || strOperation == "evidence-save" || strOperation == "evidence-confirm") {
        if (jsFlow.empty()) return fnFail("not_found", "这集数据尚未提交质检");
        // - 乐观并发为必填：漏带 expected_revision 的状态变更按 422 拒绝；否则两个
        // 并发操作会先后都成功、后者静默覆盖前者的判定；修订号不匹配才是 409 冲突。
        if (!jsInput.contains("expected_revision"))
            return fnFail("invalid_request", "缺少 expected_revision（防并发修改），请刷新后重试；草稿保留");
        if (jsInput["expected_revision"] != jsFlow.value("revision", uint64_t{0}))
            return fnFail("workflow_conflict", "流转状态已改变，请刷新后重试；草稿保留");
        const std::string strState = jsFlow.value("state", "");
        const std::string strReason = jsInput.value("reason", "");
        const bool bReasonRequired = strOperation == "assign" || strOperation == "escalate" || strOperation == "restore" || strOperation == "recheck" || (strOperation == "retry" && strState == "NEEDS_CONFIRMATION");
        if (strReason.size() > 4096 || (bReasonRequired && strReason.empty())) return fnFail("invalid_request", "请填写操作原因，最多4096字节");
        auto fnLeaseValid = [&]() {
            const auto optEp = loadAnnotationEpisode(strProject, strPackage, u64Episode);
            return optEp.has_value() && optEp->m_strLeaseUserId == strUser && optEp->i64LeaseExpiresMs > i64Now &&
                   optEp->m_strLeaseTokenDigest == tokenDigest(jsInput.value("lease_token", ""));
        };
        if (strOperation == "review") {
            if (strState != "AWAITING_REVIEW" && strState != "NEEDS_CONFIRMATION" && strState != "APPROVED") return fnFail("invalid_state", "当前阶段不能人工确认");
            if (!fnLeaseValid() || loadAnnotationEpisode(strProject, strPackage, u64Episode)->m_strLeasePurpose != "review") return fnFail("lease_conflict", "请先领取审核，或重新领取已过期任务");
            if (jsInput.value("round", uint64_t{0}) != jsFlow.value("round", uint64_t{0}) ||
                jsInput.value("qc_ref", Json()) != jsFlow.value("qc_ref", Json())) return fnFail("qc_stale", "审核依据已改变，请查看本轮检查结果");
            // 新版流转的审核必须绑定当前检查代次：复检后旧表单不能再提交旧判定。
            const Json jsFlowMode = jsFlow.value("quality_mode", Json());
            const Json jsFlowSchema = jsFlow.value("quality_report_schema_version", Json());
            const bool bQualityReview =
                (jsFlowMode.is_string() &&
                 jsFlowMode.get<std::string>() == workflow::kQualityModeAnnotatedMultimodalV1) ||
                (jsFlowSchema.is_string() && jsFlowSchema.get<std::string>() == "2");
            if (bQualityReview) {
                std::optional<uint64_t> optGeneration;
                if (jsInput.contains("generation"))
                    optGeneration = nonNegativeUint(jsInput["generation"]);
                if (!optGeneration.has_value())
                    return fnFail("invalid_request", "缺少 generation，请刷新后重新审核");
                if (*optGeneration != jsFlow.value("generation", uint64_t{0}))
                    return fnFail("qc_stale", "检查代次已变化，请查看当前检查结果");
            }
            // 可接受限制的证据只能引用本次质检结果版本里已提交的 Blob。
            auto fnLimitationEvidenceError = [&](const Json &jsResolution) -> std::string {
                const Json jsQcRef = jsFlow.value("qc_ref", Json::object());
                const std::string strQcPackage = jsQcRef.value("package_id", std::string());
                const uint64_t u64QcVersion = jsQcRef.value("version", uint64_t{0});
                if (strQcPackage.empty() || u64QcVersion == 0)
                    return "质检结果包不可读取，不能核验限制证据";
                const auto optVersion = m_meta->getPackageVersion(strQcPackage, u64QcVersion);
                if (!optVersion.has_value()) return "质检结果版本不存在，不能核验限制证据";
                const Json jsVersion = parseJsonStrict(*optVersion, "QC version");
                std::set<std::string> setManifestBlobs;
                std::map<std::string, Json> mapManifestEntries;
                for (const Json &jsEntry :
                     jsVersion.value("manifest", Json::object()).value("entries", Json::array())) {
                    if (jsEntry.value("blob_id", Json()).is_string())
                        setManifestBlobs.insert(jsEntry.value("blob_id", std::string()));
                    const std::string strEntryPath = jsEntry.value("path", std::string());
                    if (!strEntryPath.empty()) mapManifestEntries[strEntryPath] = jsEntry;
                }
                for (const Json &jsItem : jsResolution.value("evidence", Json::array())) {
                    const std::string strBlob = jsItem.value("blob_id", std::string());
                    if (!strBlob.empty()) {
                        // 旧报告：沿用 blob_id 形态（清单登记 + 已提交）。
                        if (!setManifestBlobs.contains(strBlob))
                            return "限制证据不在本次质检结果清单内：" + strBlob;
                        const auto optObject = m_meta->getObject(strBlob);
                        if (!optObject.has_value() || optObject->m_eState != ObjectState::kCommitted)
                            return "限制证据 Blob 未提交：" + strBlob;
                        continue;
                    }
                    // 路径证据是解释版本 2 的新形态；旧命令仍只用 blob_id。
                    if (!bInterpretationV2)
                        return "旧解释版本的命令只接受 blob_id 证据";
                    // 新版报告：path + sha256 + size，必须是清单精确条目且与对象元数据一致。
                    const std::string strPath = jsItem.value("path", std::string());
                    const auto iterEntry = mapManifestEntries.find(strPath);
                    if (iterEntry == mapManifestEntries.end())
                        return "限制证据不在本次质检结果清单内：" + strPath;
                    const std::string strEntryBlob = iterEntry->second.value("blob_id", "");
                    const auto optObject = m_meta->getObject(strEntryBlob);
                    if (!optObject.has_value() || optObject->m_eState != ObjectState::kCommitted)
                        return "限制证据 Blob 未提交：" + strPath;
                    const std::string strSha = jsItem.value("sha256", std::string());
                    const uint64_t u64Size = jsItem.value("size", uint64_t{0});
                    if (strSha.empty() || u64Size == 0 || strSha != optObject->m_strSha256 ||
                        u64Size != optObject->m_u64Size)
                        return "限制证据的摘要或大小与版本清单不符：" + strPath;
                    // 单文件 4MiB 上限按对象元数据拒绝；正文复核在请求侧完成。
                    if (optObject->m_u64Size > (4ULL << 20))
                        return "限制证据超过 4MiB：" + strPath;
                }
                return {};
            };
            const std::string strDecision = jsInput.value("decision", "");
            const std::map<std::string, std::string> mapDecisions = {{"ACCEPT", "APPROVED"}, {"RETURN_FOR_EDIT", "RETURNED"}, {"ESCALATE", "NEEDS_CONFIRMATION"}, {"REJECT_DATA", "QUARANTINED"}};
            const auto iterDecision = mapDecisions.find(strDecision);
            if (iterDecision == mapDecisions.end()) return fnFail("invalid_request", "请选择合格、退回修改、待进一步确认或隔离");
            if (strDecision != "ACCEPT" && strReason.empty()) return fnFail("invalid_request", "请填写处理原因");
            // 人工语义确认（证据契约 §5）：覆盖与证据引用由请求侧预检冻结在命令里。
            // apply 只做确定性复核：不读报告与标注 Blob，重放同一命令得到同一结论。
            if (bQualityReview || jsCmd.contains("review_event_set_known")) {
                workflow::EventConfirmationExpectation confirmExpect;
                confirmExpect.m_bRequireCoverage = strDecision == "ACCEPT";
                const Json jsFrozenEventKnown = jsCmd.value("review_event_set_known", Json());
                if (jsFrozenEventKnown.is_boolean()) {
                    confirmExpect.m_bEventSetKnown = jsFrozenEventKnown.get<bool>();
                    for (const Json &jsId : jsCmd.value("review_event_ids", Json::array()))
                        if (jsId.is_string())
                            confirmExpect.m_setEventIds.insert(jsId.get<std::string>());
                } else if (const auto optEvents = submittedEventIds(strProject, jsFlow, false);
                           optEvents.has_value()) {
                    // 直接投喂的旧命令没有预检字段：退化为流转内事件，仍不读 Blob。
                    confirmExpect.m_setEventIds = *optEvents;
                    confirmExpect.m_bEventSetKnown = true;
                }
                const Json jsFrozenEvidenceKnown =
                    jsCmd.value("review_evidence_set_known", Json());
                if (jsFrozenEvidenceKnown.is_boolean()) {
                    confirmExpect.m_bEvidenceSetKnown = jsFrozenEvidenceKnown.get<bool>();
                    for (const Json &jsId : jsCmd.value("review_evidence_ids", Json::array()))
                        if (jsId.is_string())
                            confirmExpect.m_setEvidenceIds.insert(jsId.get<std::string>());
                }
                confirmExpect.m_bStrictAcceptSemantics = bInterpretationV2;
                if (const std::string strConfirmError =
                        workflow::validateEventConfirmations(jsInput, confirmExpect);
                    !strConfirmError.empty())
                    return fnFail("invalid_request", strConfirmError);
            }
            // 定义绑定（§8.1）：从当前任务冻结配置重算标签定义摘要；Leader 冻结的值必须
            // 与重算一致，否则说明配置在审核表单打开后变过，拒绝写入旧定义下的确认。
            const Json jsFrozenConfig = frozenQualityConfig(*m_meta, jsFlow);
            const std::string strLabelDefinitionsDigest = workflow::labelDefinitionsDigest(
                jsFrozenConfig.value("labels", Json::array()));
            if (bInterpretationV2 && jsCmd.contains("label_definitions_digest")) {
                const Json &jsFrozenDigest = jsCmd["label_definitions_digest"];
                if (!jsFrozenDigest.is_string() ||
                    jsFrozenDigest.get<std::string>() != strLabelDefinitionsDigest)
                    return fnFail("invalid_state", "标注定义已变化，请刷新后重新审核");
            }
            Json jsAcceptedLimits = Json::array();
            if (strDecision == "ACCEPT") {
                if (!jsFlow.contains("qc_ref") || jsFlow.value("machine_decision", "") == "REJECT") return fnFail("invalid_state", "原始数据检查未通过，不能直接批准");
                const Json jsResolutions = jsInput.value("issue_resolutions", Json::array());
                // 摘要/批量处置/冻结事实都是解释版本 2 的新语义；旧命令走旧路径。
                if (bInterpretationV2 && jsFlow.contains("issue_summary")) {
                    // 新结构（§7.4）：逐条覆盖 must_handle_ids，按规则批量覆盖 by_rule。
                    const Json jsSummary = jsFlow.value("issue_summary", Json::object());
                    std::set<std::string> setMustIds;
                    for (const Json &jsId : jsFlow.value("must_handle_ids", Json::array()))
                        if (jsId.is_string()) setMustIds.insert(jsId.get<std::string>());
                    std::map<std::string, Json> mapIssues;
                    for (const Json &jsIssue :
                         jsFlow.value("must_handle_issues", Json::array())) {
                        if (jsIssue.is_object())
                            mapIssues.emplace(jsIssue.value("issue_id", std::string()), jsIssue);
                    }
                    // 非内联问题的事实由 Leader 预检从报告分片冻结；apply 不再读报告。
                    std::map<std::string, Json> mapIssueFacts;
                    for (const Json &jsFact : jsCmd.value("review_issue_facts", Json::array())) {
                        if (jsFact.is_object())
                            mapIssueFacts.emplace(jsFact.value("issue_id", std::string()), jsFact);
                    }
                    if (!jsResolutions.is_array() || jsResolutions.size() != setMustIds.size())
                        return fnFail("invalid_request", "请逐项确认本轮需处理的问题");
                    std::set<std::string> setResolved;
                    for (const Json &jsResolution : jsResolutions) {
                        if (!jsResolution.is_object())
                            return fnFail("invalid_request", "问题确认必须是对象");
                        const std::string strIssueId =
                            jsResolution.value("issue_id", std::string());
                        if (!setMustIds.contains(strIssueId) ||
                            !setResolved.insert(strIssueId).second)
                            return fnFail("invalid_request",
                                          "问题确认须与本轮需处理问题逐一对应");
                        if (jsResolution.value("reason", std::string()).empty())
                            return fnFail("invalid_request",
                                          "每个问题必须填写已核实或误报及依据");
                        const std::string strStatus =
                            jsResolution.value("status", std::string());
                        if (strStatus == "accepted_limitation") {
                            // 优先用流转内联对象；截断时用 Leader 冻结的问题事实。
                            Json jsIssueFact;
                            bool bHaveIssueFact = false;
                            const auto iterIssue = mapIssues.find(strIssueId);
                            if (iterIssue != mapIssues.end()) {
                                jsIssueFact = iterIssue->second;
                                bHaveIssueFact = true;
                            } else {
                                const auto iterFact = mapIssueFacts.find(strIssueId);
                                if (iterFact == mapIssueFacts.end())
                                    return fnFail("invalid_request",
                                                  "缺少问题事实，请刷新后重试");
                                const Json &jsFact = iterFact->second;
                                if (jsFact.value("rule", Json()).is_null() ||
                                    jsFact.value("category", Json()).is_null() ||
                                    !jsFact.value("hard_reject", Json()).is_boolean() ||
                                    !jsFact.value("acceptable_limitation", Json()).is_boolean())
                                    return fnFail("invalid_request",
                                                  "问题事实不完整，请刷新后重试");
                                // 原样使用冻结事实：Leader 已按原始明细冻结全部字段，
                                // 只挑四个字段会把 identity_error/config_error 丢掉，
                                // 让本应拒绝的限制依据通过 apply。
                                jsIssueFact = jsFact;
                                jsIssueFact["issue_id"] = strIssueId;
                                bHaveIssueFact = true;
                            }
                            if (!bHaveIssueFact)
                                return fnFail("invalid_request",
                                              "缺少问题事实，请刷新后重试");
                            if (!issueAllowsAcceptedLimitation(jsIssueFact))
                                return fnFail("invalid_request",
                                              "该问题未被报告标记为可接受限制");
                            if (issueForbidsAcceptedLimitation(jsIssueFact))
                                return fnFail("invalid_request",
                                              "硬拒绝、身份或配置类问题不能作为可接受限制");
                            if (const std::string strFieldError =
                                    validateAcceptedLimitationFields(jsResolution);
                                !strFieldError.empty())
                                return fnFail("invalid_request", strFieldError);
                            if (const std::string strFactError =
                                    limitationFactsError(jsResolution, jsIssueFact);
                                !strFactError.empty())
                                return fnFail("invalid_request", strFactError);
                            if (const std::string strEvidenceError =
                                    fnLimitationEvidenceError(jsResolution);
                                !strEvidenceError.empty())
                                return fnFail("invalid_request", strEvidenceError);
                            jsAcceptedLimits.push_back(jsResolution);
                        } else if (strStatus != "verified" && strStatus != "false_positive") {
                            return fnFail("invalid_request",
                                          "每个问题必须填写已核实、误报或可接受限制及依据");
                        }
                    }
                    // 按规则批量处置：必须覆盖摘要里所有出现过的规则，不多不少不重复。
                    std::set<std::string> setRules;
                    const Json jsByRule = jsSummary.value("by_rule", Json::object());
                    for (auto iterRule = jsByRule.begin(); iterRule != jsByRule.end(); ++iterRule)
                        if (iterRule.value().is_number_integer() &&
                            iterRule.value().get<int64_t>() > 0)
                            setRules.insert(iterRule.key());
                    const Json jsRuleResolutions =
                        jsInput.value("rule_resolutions", Json::array());
                    if (!jsRuleResolutions.is_array() ||
                        jsRuleResolutions.size() != setRules.size())
                        return fnFail("invalid_request", "请按规则逐条确认本轮检查问题");
                    std::set<std::string> setResolvedRules;
                    for (const Json &jsRuleResolution : jsRuleResolutions) {
                        if (!jsRuleResolution.is_object())
                            return fnFail("invalid_request", "规则确认必须是对象");
                        const std::string strRule =
                            jsRuleResolution.value("rule", std::string());
                        if (strRule.empty() || !setRules.contains(strRule) ||
                            !setResolvedRules.insert(strRule).second)
                            return fnFail("invalid_request",
                                          "规则确认须与本轮问题规则逐一对应");
                        const std::string strStatus =
                            jsRuleResolution.value("status", std::string());
                        if (strStatus != "verified" && strStatus != "false_positive")
                            return fnFail("invalid_request",
                                          "规则确认只能是已核实或误报");
                        if (jsRuleResolution.value("reason", std::string()).empty())
                            return fnFail("invalid_request", "规则确认必须填写依据");
                    }
                } else {
                    Json jsAllIssues = jsFlow.value("issues", Json::array());
                    if (!jsAllIssues.is_array()) jsAllIssues = Json::array();
                    std::set<std::string> setReportIssueIds;
                    for (const Json &jsIssue : jsAllIssues) {
                        if (jsIssue.is_object())
                            setReportIssueIds.insert(jsIssue.value("issue_id", std::string()));
                    }
                    const Json jsPreviousIssues = jsFlow.value("previous_issues", Json::array());
                    if (jsPreviousIssues.is_array()) {
                        for (const Json &jsIssue : jsPreviousIssues) jsAllIssues.push_back(jsIssue);
                    }
                    if (!jsResolutions.is_array() || jsResolutions.size() != jsAllIssues.size()) return fnFail("invalid_request", "请逐项确认本轮检查问题");
                    std::map<std::string, Json> mapIssues;
                    for (const Json &jsIssue : jsAllIssues) {
                        if (jsIssue.is_object())
                            mapIssues.emplace(jsIssue.value("issue_id", std::string()), jsIssue);
                    }
                    std::set<std::string> setResolved;
                    for (const Json &jsResolution : jsResolutions) {
                        if (!jsResolution.is_object())
                            return fnFail("invalid_request", "问题确认必须是对象");
                        const std::string strIssueId = jsResolution.value("issue_id", std::string());
                        const auto iterIssue = mapIssues.find(strIssueId);
                        if (iterIssue == mapIssues.end() || !setResolved.insert(strIssueId).second)
                            return fnFail("invalid_request", "问题确认须与本轮每个问题逐一对应");
                        if (jsResolution.value("reason", std::string()).empty())
                            return fnFail("invalid_request", "每个问题必须填写已核实或误报及依据");
                        const std::string strStatus = jsResolution.value("status", std::string());
                        if (strStatus == "accepted_limitation") {
                            // 只有报告标记可接受的问题能走限制；硬拒绝、身份/摘要与配置类
                            // 问题仍必须修复或走退回，不能用限制换取批准。
                            if (!setReportIssueIds.contains(strIssueId) ||
                                !issueAllowsAcceptedLimitation(iterIssue->second)) {
                                return fnFail("invalid_request", "该问题未被报告标记为可接受限制");
                            }
                            if (issueForbidsAcceptedLimitation(iterIssue->second))
                                return fnFail("invalid_request",
                                              "硬拒绝、身份或配置类问题不能作为可接受限制");
                            if (const std::string strFieldError =
                                    validateAcceptedLimitationFields(jsResolution);
                                !strFieldError.empty())
                                return fnFail("invalid_request", strFieldError);
                            if (const std::string strFactError =
                                    limitationFactsError(jsResolution, iterIssue->second);
                                !strFactError.empty())
                                return fnFail("invalid_request", strFactError);
                            if (const std::string strEvidenceError =
                                    fnLimitationEvidenceError(jsResolution);
                                !strEvidenceError.empty())
                                return fnFail("invalid_request", strEvidenceError);
                            jsAcceptedLimits.push_back(jsResolution);
                        } else if (strStatus != "verified" && strStatus != "false_positive") {
                            return fnFail("invalid_request",
                                          "每个问题必须填写已核实、误报或可接受限制及依据");
                        }
                    }
                }
            }
            if (strDecision == "RETURN_FOR_EDIT") {
                const Json jsIssues = jsInput.value("return_issues", Json::array());
                if (!jsIssues.is_array() || jsIssues.empty()) return fnFail("invalid_request", "退回必须指出至少一项修改要求");
                for (const Json &jsIssue : jsIssues) if (!jsIssue.is_object() || jsIssue.value("reason", "").empty()) return fnFail("invalid_request", "每项修改要求必须写清原因");
                Json jsNamedIssues = jsIssues;
                for (size_t n = 0; n < jsNamedIssues.size(); ++n) jsNamedIssues[n]["issue_id"] = sha256Hex(jsCmd.value("idempotency_key", "") + "/" + std::to_string(n)).substr(0,24);
                jsFlow["return_issues"] = jsNamedIssues;
                jsFlow["return_count"] = jsFlow.value("return_count", 0) + 1;
                jsFlow["assignee_id"] = fnUserCanAnnotate(jsFlow.value("annotator_id", "")) ? jsFlow.value("annotator_id", "") : "";
                jsFlow["rework"] = Json::object();
            }
            if (strDecision == "ACCEPT") jsFlow["return_count"] = 0;
            jsFlow["state"] = (strDecision == "RETURN_FOR_EDIT" && jsFlow.value("return_count", 0) >= 3) ? "NEEDS_CONFIRMATION" : iterDecision->second;
            auto episode = *loadAnnotationEpisode(strProject, strPackage, u64Episode);
            const uint64_t u64Seq = episode.m_u64ReviewSeq + 1;
            Json jsReview = {{"schema_version", 2}, {"review_id", sha256Hex(jsCmd.value("idempotency_key", "")).substr(0,32)}, {"review_seq", u64Seq},
                {"decision", strDecision}, {"reason", strReason}, {"reviewer_id", strUser}, {"annotator_id", jsFlow.value("annotator_id", "")},
                {"self_review", strUser == jsFlow.value("annotator_id", "")}, {"created_at", strCreated}, {"episode_index", u64Episode},
                {"round", jsFlow["round"]}, {"generation", jsFlow.value("generation", uint64_t{0})},
                {"qc_ref", jsFlow.value("qc_ref", Json())},
                {"old_annotation_digest", jsFlow["annotation_digest"]}, {"new_annotation_digest", jsFlow["annotation_digest"]},
                // 语义确认与依据绑定（证据契约 §5）：报告/标注依据变化后旧确认不得沿用。
                {"annotation_digest", jsFlow.value("annotation_digest", std::string())},
                // 定义绑定：审核所依据的配置与标签定义摘要，换配置/改定义后旧确认不可沿用。
                {"config_digest", jsFlow.value("quality_config_digest", std::string())},
                {"label_definitions_digest", strLabelDefinitionsDigest},
                {"event_confirmations", jsInput.value("event_confirmations", Json::array())},
                {"empty_event_basis", jsInput.value("empty_event_basis", Json(""))},
                {"rule_resolutions", jsInput.value("rule_resolutions", Json::array())},
                {"reviewed_at", strCreated},
                {"issue_resolutions", jsInput.value("issue_resolutions", Json::array())}, {"return_issues", jsFlow.value("return_issues", Json::array())}};
            AnnotationReviewRecord review;
            review.m_strProjectId = strProject; review.m_strPackageId = strPackage; review.m_u64EpisodeIndex = u64Episode; review.m_u64ReviewSeq = u64Seq; review.m_jsBody = jsReview;
            workflow::put(vWrites, keyAnnotationReview(strProject, strPackage, u64Episode, u64Seq), parseJsonStrict(encodeAnnotationReview(review), "review"));
            episode.m_u64ReviewSeq = u64Seq;
            episode.m_strLeaseUserId.clear(); episode.m_strLeaseTokenDigest.clear(); episode.i64LeaseExpiresMs = 0;
            vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackage, u64Episode), encodeAnnotationEpisode(episode)));
            jsFlow["review"] = jsReview;
            // 已接受限制按问题与报告累积；它们记录事实，不解除报告给出的训练阻断。
            if (!jsAcceptedLimits.empty()) {
                Json jsLimitations = jsFlow.value("limitations", Json::array());
                if (!jsLimitations.is_array()) jsLimitations = Json::array();
                for (Json jsLimit : jsAcceptedLimits) {
                    jsLimit["status"] = "accepted_limitation";
                    jsLimit["review_id"] = jsReview["review_id"];
                    jsLimit["reviewer_id"] = strUser;
                    jsLimit["created_at"] = strCreated;
                    jsLimit["round"] = jsFlow.value("round", uint64_t{0});
                    jsLimit["generation"] = jsFlow.value("generation", uint64_t{0});
                    jsLimit["qc_ref"] = jsFlow.value("qc_ref", Json::object());
                    bool bReplaced = false;
                    for (Json &jsExisting : jsLimitations) {
                        if (!jsExisting.is_object()) continue;
                        if (jsExisting.value("issue_id", std::string()) !=
                                jsLimit.value("issue_id", std::string()) ||
                            jsExisting.value("qc_ref", Json::object())
                                    .value("report_sha256", std::string()) !=
                                jsLimit.value("qc_ref", Json::object())
                                    .value("report_sha256", std::string())) {
                            continue;
                        }
                        jsExisting = jsLimit;
                        bReplaced = true;
                        break;
                    }
                    if (!bReplaced) jsLimitations.push_back(jsLimit);
                }
                jsFlow["limitations"] = jsLimitations;
            }
        } else if (strOperation == "rework") {
            if (strState != "RETURNED" || !fnLeaseValid()) return fnFail("lease_conflict", "请领取退回任务后保存修改说明");
            const Json jsRework = jsInput.value("rework", Json::object());
            if (!jsRework.is_object() || jsRework.value("summary", "").size() > 4096 || !jsRework.value("responses", Json::array()).is_array()) return fnFail("invalid_request", "修改说明格式不正确");
            jsFlow["rework"] = jsRework;
        } else if (strOperation == "assign") {
            if (strState != "RETURNED" && strState != "NEEDS_CONFIRMATION") return fnFail("invalid_state", "当前任务不能转交");
            const std::string strAssignee = jsInput.value("assignee_id", "");
            if (!strAssignee.empty() && !fnUserCanAnnotate(strAssignee)) return fnFail("invalid_request", "接收人没有本项目标注权限");
            jsFlow["assignee_id"] = strAssignee;
            if (auto optEpisode = loadAnnotationEpisode(strProject, strPackage, u64Episode); optEpisode.has_value()) {
                optEpisode->m_strLeaseUserId.clear(); optEpisode->m_strLeaseTokenDigest.clear(); optEpisode->i64LeaseExpiresMs = 0;
                vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackage, u64Episode), encodeAnnotationEpisode(*optEpisode)));
            }
            jsFlow.erase("migration_hold");
            if (strState == "NEEDS_CONFIRMATION") { jsFlow["state"] = "RETURNED"; jsFlow["return_count"] = 0; }
        } else if (strOperation == "escalate") {
            if (strState != "RETURNED" || !fnLeaseValid()) return fnFail("invalid_state", "请领取退回任务后提出异议");
            jsFlow["state"] = "NEEDS_CONFIRMATION";
        } else if (strOperation == "retry" || strOperation == "restore") {
            // 需处理问题超过审核上限：原输入不可重试，必须换配置/合并区间或人工处理。
            if (jsFlow.value("quality_issue_set_not_retryable", false))
                return fnFail("quality_issue_set_not_retryable",
                              "问题集合超过审核上限，不能重试原输入；请更换配置、合并区间或人工处理");
            if (strOperation == "restore" && strState != "QUARANTINED") return fnFail("invalid_state", "当前数据未隔离");
            if (strOperation == "retry" && strState != "QC_FAILED" && strState != "NEEDS_CONFIRMATION") return fnFail("invalid_state", "当前检查不能重试");
            const std::string strOldTask = jsFlow.value("task_id", "");
            const Json jsOldTask = workflow::read(*m_meta, keyConversion(strOldTask));
            if (jsOldTask.empty()) return fnFail("invalid_state", "原检查任务不存在，需要管理员补检");
            Json jsTask = jsOldTask;
            if (strOperation == "restore") {
                jsFlow["round"] = jsFlow.value("round", uint64_t{0}) + 1;
                jsTask["parameters"]["workflow_round"] = jsFlow["round"];
                jsFlow["previous_review"] = jsFlow.value("review", Json::object());
                jsFlow.erase("review");
            }
            jsFlow.erase("migration_hold");
            jsFlow.erase("training_evidence");
            jsFlow["attempt"] = jsFlow.value("attempt", 0) + 1;
            // 任务身份必须包含检查代次：复检（generation+1、attempt=1）后的第一次重试
            // 不能与上一代的第一次重试撞 ID；旧模式没有 generation 时沿用旧规则。
            std::string strTask;
            // 解释版本 1 用旧身份公式且不写新任务字段；版本 2 才按代次派生。
            if (bInterpretationV2 &&
                (jsFlow.contains("generation") || jsFlow.contains("quality_mode"))) {
                const uint64_t u64Generation = jsFlow.value("generation", uint64_t{0});
                const uint64_t u64Attempt = jsFlow.value("attempt", uint64_t{0});
                strTask = sha256Hex(jsFlow.value("submission_id", "") + "/qc/" +
                                    std::to_string(u64Generation) + "/" +
                                    std::to_string(u64Attempt))
                              .substr(0, 32);
                jsTask["quality_generation"] = u64Generation;
                jsTask["quality_attempt"] = u64Attempt;
            } else {
                strTask = sha256Hex(jsFlow.value("submission_id", "") + "/qc/" +
                                    std::to_string(jsFlow.value("attempt", uint64_t{0})))
                              .substr(0, 32);
            }
            jsTask["task_id"] = strTask; jsTask["state"] = "QUEUED"; jsTask["worker_id"] = ""; jsTask["progress"] = 0; jsTask["lease_expires_ms"] = 0; jsTask["error"] = nullptr; jsTask["created_at"] = strCreated;
            for (const char *szField : {"quality_result", "completed_at", "result_package_id", "result_version"}) jsTask.erase(szField);
            workflow::put(vWrites, keyConversion(strTask), jsTask);
            workflow::put(vWrites, keyConvIndex(strProject, strTask), Json::object());
            jsFlow["task_id"] = strTask; jsFlow["state"] = "QC_QUEUED";
            jsFlow.erase("qc_ref"); jsFlow.erase("machine_decision");
        } else if (strOperation == "recheck") {
            // 显式复检：管理员对同一提交新建检查代次（§5.3）。
            //
            // - 只换检查依据代次与任务身份，不重新提交标注、不增加返工次数。
            // - 沿用当前任务冻结的配置与能力要求；已冻结清单与交付状态不动。
            const Json jsFlowMode = jsFlow.value("quality_mode", Json());
            if (!jsFlowMode.is_string() ||
                jsFlowMode.get<std::string>() != workflow::kQualityModeAnnotatedMultimodalV1) {
                return fnFail("invalid_request", "只有新版质检模式支持显式复检");
            }
            // 客户端只提交配置引用；真正生效的是命令里 Leader 解析并冻结的正文。
            const std::string strInputConfigId = jsInput.value("config_id", std::string());
            const std::string strInputConfigDigest =
                jsInput.value("config_digest", std::string());
            const std::string strCurrentConfigId = jsFlow.value("quality_config_id", "");
            const std::string strCurrentConfigDigest =
                jsFlow.value("quality_config_digest", "");
            // 同配置复检保持旧表单兼容：只带当前 config_id（或当前 id+digest）视为沿用。
            const bool bSameConfigInput = !strInputConfigId.empty() &&
                strInputConfigId == strCurrentConfigId &&
                (strInputConfigDigest.empty() ||
                 strInputConfigDigest == strCurrentConfigDigest);
            if (!bInterpretationV2) {
                // 旧解释版本不接受更换配置：目标配置必须等于当前冻结值，命令里的
                // 目标正文不会生效（旧日志不携带该字段，这里只做防御性拒绝）。
                if (!strInputConfigId.empty() && strInputConfigId != strCurrentConfigId)
                    return fnFail("invalid_request", "目标配置与本次提交冻结的配置不符");
                if (!strInputConfigDigest.empty() &&
                    strInputConfigDigest != strCurrentConfigDigest)
                    return fnFail("invalid_request", "目标配置与本次提交冻结的配置不符");
            } else {
                if (strInputConfigId.empty() && !strInputConfigDigest.empty())
                    return fnFail("invalid_request",
                                  "更换配置必须同时提供 config_id 与 config_digest");
                if (!strInputConfigId.empty() && !bSameConfigInput &&
                    strInputConfigDigest.empty())
                    return fnFail("invalid_request",
                                  "更换配置必须同时提供 config_id 与 config_digest");
                if (!strInputConfigId.empty() && !bSameConfigInput &&
                    !jsCmd.contains("target_quality_config"))
                    return fnFail("invalid_request",
                                  "换配置复检必须由服务端解析目标配置后提交");
                if (!strInputConfigId.empty() && !bSameConfigInput &&
                    (strInputConfigId !=
                         jsCmd.value("target_quality_config_id", std::string()) ||
                     strInputConfigDigest !=
                         jsCmd.value("target_quality_config_digest", std::string())))
                    return fnFail("invalid_state", "目标配置与命令冻结值不符");
            }
            // 目标配置：命令携带冻结正文时换配置；缺省沿用当前冻结配置（行为不变）。
            const std::string strOldConfigId = jsFlow.value("quality_config_id", std::string());
            const std::string strOldConfigDigest =
                jsFlow.value("quality_config_digest", std::string());
            std::string strNewConfigId = strOldConfigId;
            std::string strNewConfigDigest = strOldConfigDigest;
            std::string strNewReportSchema =
                jsFlow.value("quality_report_schema_version", std::string());
            Json jsNewCapabilities = jsFlow.value("required_capabilities", Json::object());
            const bool bChangeConfig = bInterpretationV2 && jsCmd.contains("target_quality_config");
            if (bChangeConfig) {
                const Json jsConfig = jsCmd.value("target_quality_config", Json::object());
                const std::string strCmdConfigId =
                    jsCmd.value("target_quality_config_id", std::string());
                const std::string strCmdDigest =
                    jsCmd.value("target_quality_config_digest", std::string());
                if (strCmdConfigId.empty() || strCmdDigest.empty() ||
                    workflow::projectConfigDigest(jsConfig) != strCmdDigest)
                    return fnFail("invalid_state", "目标质量配置摘要不符，请刷新后重试");
                if (const auto optError = workflow::validateProjectConfig(jsConfig))
                    return fnFail("invalid_request",
                                  (optError->m_strField.empty() ? std::string("config")
                                                                : optError->m_strField) +
                                      "：" + optError->m_strMessage);
                strNewConfigId = strCmdConfigId;
                strNewConfigDigest = strCmdDigest;
                strNewReportSchema = jsCmd.value("target_report_schema_version", "2");
                jsNewCapabilities = jsCmd.value("target_required_capabilities", Json::object());
            }
            if (jsInput.value("qc_ref", Json()) != jsFlow.value("qc_ref", Json()))
                return fnFail("qc_stale", "复检依据已改变，请刷新后重试");
            const std::string strOldTaskId = jsFlow.value("task_id", std::string());
            const Json jsOldTask = workflow::read(*m_meta, keyConversion(strOldTaskId));
            if (jsOldTask.empty()) return fnFail("invalid_state", "原检查任务不存在，不能复检");
            const std::string strOldTaskState = jsOldTask.value("state", std::string());
            if (strOldTaskState == "QUEUED" || strOldTaskState == "RUNNING")
                return fnFail("invalid_state", "当前检查正在执行，不能创建复检");
            const uint64_t u64Generation =
                jsFlow.value("generation", jsOldTask.value("quality_generation", uint64_t{0})) + 1;
            // 任务身份按“提交 + 代次 + 尝试”派生：同一命令重放得到同一任务 ID。
            Json jsTask = jsOldTask;
            jsTask["task_id"] =
                sha256Hex(jsFlow.value("submission_id", "") + "/qc/" +
                          std::to_string(u64Generation) + "/1").substr(0, 32);
            jsTask["state"] = "QUEUED";
            jsTask["worker_id"] = "";
            jsTask["progress"] = 0;
            jsTask["lease_expires_ms"] = 0;
            jsTask["error"] = nullptr;
            jsTask["created_at"] = strCreated;
            jsTask["quality_generation"] = u64Generation;
            jsTask["quality_attempt"] = uint64_t{1};
            jsTask["quality_config_id"] = strNewConfigId;
            jsTask["quality_config_digest"] = strNewConfigDigest;
            jsTask["quality_report_schema_version"] = strNewReportSchema;
            if (!jsNewCapabilities.is_object() || jsNewCapabilities.empty())
                jsNewCapabilities = jsTask.value("required_capabilities", Json::object());
            if (!jsNewCapabilities.empty()) jsTask["required_capabilities"] = jsNewCapabilities;
            Json jsTaskParameters = jsTask.value("parameters", Json::object());
            if (jsTaskParameters.is_object()) {
                jsTaskParameters["workflow_round"] = jsFlow.value("round", uint64_t{0});
                if (bChangeConfig)
                    jsTaskParameters["quality_config"] =
                        jsCmd.value("target_quality_config", Json::object());
                jsTask["parameters"] = jsTaskParameters;
            }
            for (const char *szField :
                 {"quality_result", "completed_at", "result_package_id", "result_version"}) {
                jsTask.erase(szField);
            }
            // 新代次有自己的结论，上一代的精确失败码不能随任务拷贝继承。
            //
            // - jsTask 是 jsOldTask 的副本：上一代若以专用 error_code（如
            //   quality_issues_exceed_review_limit）结束，残留的错误码会让新代次的普通失败
            //   被 apply 读成同一专用结论，流转回到 NEEDS_CONFIRMATION 并拒绝 retry。
            // - 上面已把 error 重置为 null，这里同样清掉错误码：新代次是 QUEUED，既没有
            //   失败结论也不该带着上一代的结论。
            // - 只在解释版本 2 清除：旧解释版本（v1）必须保留原记录形状，历史日志重放要得到
            //   与当初相同的流转。
            // - 只动新建任务的这一份副本，旧任务记录不写回。
            if (bInterpretationV2) {
                jsTask.erase("error_code");
            }
            workflow::put(vWrites, keyConversion(jsTask["task_id"]), jsTask);
            workflow::put(vWrites, keyConvIndex(strProject, jsTask["task_id"]), Json::object());
            // 原审核保留为历史；当前批准与上一代检查结论失效。
            if (jsFlow.contains("review")) {
                jsFlow["previous_review"] = jsFlow["review"];
                jsFlow.erase("review");
            }
            jsFlow.erase("migration_hold");
            // 旧限制与训练证据归档（解释版本 2）：保留可查询，但不再参与当前训练判定。
            if (bInterpretationV2) {
                if (jsFlow.contains("limitations"))
                    jsFlow["previous_limitations"] = jsFlow["limitations"];
                if (jsFlow.contains("training_evidence"))
                    jsFlow["previous_training_evidence"] = jsFlow["training_evidence"];
            }
            jsFlow["state"] = "QC_QUEUED";
            jsFlow["task_id"] = jsTask["task_id"];
            jsFlow["quality_config_id"] = strNewConfigId;
            jsFlow["quality_config_digest"] = strNewConfigDigest;
            jsFlow["quality_report_schema_version"] = strNewReportSchema;
            jsFlow["generation"] = u64Generation;
            jsFlow["attempt"] = 1;
            // 新代次建立时清掉上一代的失败事实（解释版本 2）。
            //
            // - 旧 error/error_code 会让审核页继续显示已失效的失败原因；不可重试标记会让
            //   retry 永久 409——新代次自己的失败还没发生，旧标记不能替它做决定。
            // - 只在换代同一个批次里清：如果留到新结果落盘时再清，新代次一旦普通失败就
            //   仍然被旧标记永久拦住。
            // - 旧解释版本（v1）保留原记录形状：历史日志重放必须得到与当初相同的流转。
            if (bInterpretationV2) {
                jsFlow.erase("error");
                jsFlow.erase("error_code");
                jsFlow.erase("quality_issue_set_not_retryable");
            }
            // 配置变更写入动作历史（old → new）；同配置复检不记录虚假变更。
            if (bInterpretationV2 &&
                (strNewConfigId != strOldConfigId ||
                 strNewConfigDigest != strOldConfigDigest)) {
                jsFlow["last_recheck_config_change"] = {
                    {"old_config_id", strOldConfigId},
                    {"old_config_digest", strOldConfigDigest},
                    {"new_config_id", strNewConfigId},
                    {"new_config_digest", strNewConfigDigest}};
            }
            for (const char *szField :
                 {"qc_ref", "machine_decision", "issues", "issue_summary",
                  "must_handle_issues", "must_handle_ids", "issues_truncated", "issues_ref",
                  "coverage", "training_blockers", "limitations", "training_evidence"}) {
                jsFlow.erase(szField);
            }
        } else {
            if (strState != "APPROVED" && strState != "AWAITING_REVIEW" && strState != "RETURNED") return fnFail("invalid_state", "当前阶段不能维护训练信息");
            Json jsEvidence = jsInput.value("evidence", Json::object());
            if (!jsEvidence.is_object()) return fnFail("invalid_request", "训练信息必须是对象");
            for (const char *szField : {"verified_by", "verified_at", "annotation_digest", "qc_ref"}) jsEvidence.erase(szField);
            if (strOperation == "evidence-confirm") {
                if (jsEvidence.value("instruction", "").empty() || jsEvidence.value("instruction_source", "").empty()) return fnFail("invalid_request", "请填写真实任务指令及来源");
                for (Json &jsProof : jsEvidence["control_evidence"]) {
                    const auto optProofPackage = readPackageMetaStrict(*m_meta, jsProof.value("package_id", ""));
                    const auto optProofVersion = m_meta->getPackageVersion(jsProof.value("package_id", ""), jsProof.value("version", uint64_t{0}));
                    if (!optProofPackage.has_value() || packageFromJson(*optProofPackage).m_strProjectId != strProject || !optProofVersion.has_value()) return fnFail("invalid_request", "控制来源证据不属于本项目或版本不存在");
                    const VersionStore proofVersion = versionFromJson(*optProofVersion);
                    if (proofVersion.m_strState != "PUBLISHED" || !proofVersion.m_optManifest.has_value() || jsProof.value("coverage", "") != "whole_episode") return fnFail("invalid_request", "控制证据必须来自已发布版本且覆盖整集");
                    bool bFound = false;
                    for (const Json &jsEntry : proofVersion.m_optManifest->value("entries", Json::array())) if (jsEntry.value("path", "") == jsProof.value("path", "")) {
                        const auto optObject = m_meta->getObject(jsEntry.value("blob_id", ""));
                        if (!optObject.has_value() || optObject->m_eState != ObjectState::kCommitted || optObject->m_strTenant != strProject) return fnFail("invalid_request", "控制证据文件不可读取");
                        jsProof["sha256"] = optObject->m_strSha256;
                        bFound = true;
                    }
                    if (!bFound) return fnFail("invalid_request", "控制证据文件路径不存在");
                }
                jsEvidence["verified_by"] = strUser; jsEvidence["verified_at"] = strCreated;
                jsEvidence["annotation_digest"] = jsFlow["annotation_digest"]; jsEvidence["qc_ref"] = jsFlow.value("qc_ref", Json());
            }
            jsFlow["training_evidence"] = jsEvidence;
        }
        if ((strOperation == "review" && jsFlow.value("state", "") != "APPROVED") || strOperation == "escalate") {
            for (const std::string &strRaw : m_meta->scanGeneric(MetaState::cfMeta(), snapshotPrefix(strProject))) {
                Json jsSnapshot = parseJsonStrict(strRaw, "snapshot");
                if (jsSnapshot.value("state", "") != "FROZEN") continue;
                bool bAffected = false;
                for (const Json &jsFrozen : jsSnapshot.value("frozen_members", Json::array())) {
                    if (jsFrozen.value("package_id", "") == strPackage && (jsFlow.value("state", "") == "QUARANTINED" ||
                        (jsFrozen.value("episode_index", ~uint64_t{0}) == u64Episode && jsFrozen.value("annotation_digest", "") == jsFlow.value("annotation_digest", "")))) bAffected = true;
                }
                if (!bAffected) continue;
                const bool bSafetySemantics = commandVersionOf(jsCmd) >= cmd::kQualityWorkflowSafetyCommandVersion;
                workflow::WithdrawTime withdrawTime;
                if (bSafetySemantics) {
                    // - cv=9：自动撤回也必须写确定性起算时间；已 WITHDRAWN 的有效时间不重置。
                    withdrawTime = workflow::resolveWithdrawTime(jsSnapshot, i64Now);
                    if (!withdrawTime.m_bOk) return fnFail("invalid_state", withdrawTime.m_strError);
                    jsSnapshot["withdrawn_at_ms"] = withdrawTime.m_i64WithdrawnAtMs;
                }
                jsSnapshot["delivery_status"] = "WITHDRAWN";
                jsSnapshot["revision"] = jsSnapshot.value("revision", uint64_t{0}) + 1;
                if (!jsSnapshot.contains("withdrawals")) jsSnapshot["withdrawals"] = Json::array();
                Json jsWithdrawal = {{"reason", strReason}, {"created_by", strUser}, {"created_at", strCreated}, {"quality_review", jsFlow.value("review", Json::object())}};
                if (bSafetySemantics) {
                    jsWithdrawal["retention_restarted"] = withdrawTime.m_bRestartedRetention;
                    if (withdrawTime.m_bRestartedRetention)
                        jsWithdrawal["retention_note"] = "停用时间缺失或非法，按本次命令时间重新起算保留期";
                }
                jsSnapshot["withdrawals"].push_back(jsWithdrawal);
                workflow::put(vWrites, snapshotKey(strProject, jsSnapshot.value("snapshot_id", "")), jsSnapshot);
            }
        }
        jsFlow["revision"] = jsFlow.value("revision", uint64_t{0}) + 1;
        jsFlow["updated_at"] = strCreated;
        jsFlow["last_action"] = {{"operation", strOperation}, {"actor_id", strUser}, {"reason", strReason}, {"created_at", strCreated}};
        // 复检换配置：动作历史记录 old → new 配置身份，便于追溯本轮判定依据。
        if (jsFlow.contains("last_recheck_config_change")) {
            jsFlow["last_action"]["config_change"] = jsFlow["last_recheck_config_change"];
            jsFlow.erase("last_recheck_config_change");
        }
        workflow::put(vWrites, "quality/action/" + encodeSegment(strProject) + encodeSegment(sha256Hex(jsCmd.value("idempotency_key", ""))),
                      {{"package_id", strPackage}, {"episode_index", u64Episode}, {"round", jsFlow["round"]}, {"action", jsFlow["last_action"]}, {"revision", jsFlow["revision"]}});
        saveFlow(vWrites, strFlowKey, jsFlow);
        // 血缘 outbox：review 追加后投影 platform_review（同批写条目）。
        // QC 摘要从已登记的 platform_qc 实体取；未登记时只保留 review 主体并留 gap。
        if (jsFlow.contains("review") && jsFlow["review"].is_object()) {
            lineage::AtomicOutboxGateState lineageGate;
            std::string strLineageGateError;
            if (!lineage::readAtomicOutboxGate(*m_meta, lineageGate, strLineageGateError)) {
                return applyStorageFailureResult(strLineageGateError);
            }
            const bool bCv45 = commandVersionOf(jsCmd) >= cmd::kAtomicOutboxCommandVersion;
            if (lineageGate.m_bMarker && !bCv45) {
                return applyResult(false, lineage::kAtomicOutboxRequiredCode,
                                   "原子 outbox 已激活，review 追加必须使用精确 cv45",
                                   Json::object());
            }
            if (!lineageGate.m_bMarker && bCv45) {
                return applyResult(false, lineage::kAtomicOutboxRequiredCode,
                                   "原子 outbox 尚未激活，拒绝 cv45 review 追加",
                                   Json::object());
            }
            lineage::LineageStore lineageStore(*m_meta);
            if (lineageGate.m_bEnabled) {
                lineage::AdapterContext lineageCtx;
                const Json jsQcRef = jsFlow.value("qc_ref", Json::object());
                if (!jsQcRef.empty()) {
                    const uint64_t u64QcVersion = jsQcRef.value("version", uint64_t{0});
                    const uint64_t u64QcEpisode = jsQcRef.value("episode_index", uint64_t{0});
                    const std::string strQcId = jsQcRef.value("package_id", "");
                    Json jsQcEntityRef = {{"kind", "qc"},
                                          {"id", strQcId},
                                          {"version", u64QcVersion},
                                          {"episode_index", u64QcEpisode}};
                    const std::string strQcNode = lineage::nodeId(strProject, jsQcEntityRef);
                    if (const auto optEntity = lineageStore.readEntity(strProject, strQcNode);
                        optEntity.has_value()) {
                        const Json jsRef = optEntity->value("ref", Json::object());
                        if (jsRef.contains("digest")) {
                            jsQcEntityRef["digest"] = jsRef["digest"];
                        }
                    }
                    lineageCtx.m_jsEvidenceRefs["qc/" + strQcId + "/v" +
                                                std::to_string(u64QcVersion) + "/episode/" +
                                                std::to_string(u64QcEpisode)] = jsQcEntityRef;
                }
                Json jsReviewBody = jsFlow["review"];
                // 审核正文落盘时不带包号（键里已含）；适配器要求正文自描述，这里补齐。
                if (!jsReviewBody.contains("package_id")) {
                    jsReviewBody["package_id"] = strPackage;
                }
                Json jsFact;
                std::string strAdapterError;
                const bool bProjected =
                    lineage::projectPlatformReview(jsReviewBody, lineageCtx, jsFact,
                                                   strAdapterError) &&
                    lineage::validateNativeFact(jsFact, strAdapterError);
                if (bProjected) {
                    const std::string strOutboxId =
                        sha256Hex(canonicalJson(jsFact)).substr(0, 32);
                    vWrites.push_back(MetaState::rawPut(
                        MetaState::cfMeta(),
                        "lineage/outbox/" + encodeSegment(strProject) + "/" + strOutboxId,
                        dumpJson({{"outbox_id", strOutboxId},
                                  {"fact", jsFact},
                                  {"created_at", strCreated}})));
                } else if (lineageGate.m_bMarker) {
                    return applyResult(false, "lineage_projection_required",
                                       "review 已追加但 platform_review 事实生成失败: " +
                                           strAdapterError,
                                       Json::object());
                } else {
                    logWarn("engine.lineage_review_projection_failed",
                            {{"project_id", strProject}, {"error", strAdapterError}});
                }
            }
        }
        // 业务响应仍是完整流转：客户端按它刷新审核页（onChanged），裁剪字段会改变既有
        // HTTP 契约，也让旧命令重放拿到与当初不同的响应正文。内部标记只走外层 envelope。
        jsResponse = jsFlow;
    } else {
        return applyTrainingWorkflow(jsCmd);
    }
    workflow::put(vWrites, "quality/audit/" + encodeSegment(sha256Hex(jsCmd.value("idempotency_key", ""))),
                  {{"actor_id", strUser}, {"operation", strOperation}, {"created_at", strCreated}, {"project_id", strProject}});
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(jsResponse));
    if (!m_meta->applyBatch(vWrites)) return applyStorageFailureResult("流转状态保存失败");
    // 首次执行与复检新建标记只走 apply 外层 envelope：写进业务响应就会进入幂等记录，
    // 重放时被当成“本次又执行了一次”，指标重复计数，回给客户端的正文也被污染。
    return applyResult(true, "ok", "", jsResponse, !bIdempotentReplay,
                       strOperation == "recheck" ? std::optional<bool>(true) : std::nullopt);
}

// 不可变项目质量配置与项目激活（cv=10）。
//
// - 配置 ID 与摘要由 apply 对配置正文重算：重放同一命令得到同一键与同一响应。
// - 已存在的配置 ID 不覆盖：同内容重复创建返回首次记录（创建时间与操作者保持原值）。
// - 激活按 expected_revision 做 CAS；暂停只翻转 enabled，不清空配置引用。
std::string DistributedEngine::applyQualityProjectCommand(const Json &jsCmd) {
    const std::string strOp = stringOrEmpty(jsCmd, "op");
    const std::string strProject = stringOrEmpty(jsCmd, "project_id");
    const std::string strActor = stringOrEmpty(jsCmd, "actor_id");
    const std::string strCreatedAt = stringOrEmpty(jsCmd, "created_at");
    if (strProject.empty()) return applyResult(false, "invalid_request", "缺少项目上下文", Json::object());
    if (!workflowActorAllowed(strProject, strActor, stringOrEmpty(jsCmd, "session_digest"), "admin",
                              jsCmd.value("now_ms", int64_t{0})))
        return applyResult(false, "forbidden", "权限或登录状态已改变", Json::object());
    if (idempotencyConflict(*m_meta, jsCmd))
        return applyResult(false, "idempotency_conflict", "同一编号的请求内容不同", Json::object());
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value())
        return applyResult(true, "ok", "", *optReplay);
    std::vector<MetaState::RawWrite> vWrites;
    Json jsResponse;
    if (strOp == cmd::kCreateQualityProjectConfig) {
        const Json jsConfig = jsCmd.value("config", Json::object());
        if (const auto optError = workflow::validateProjectConfig(jsConfig)) {
            const std::string strField =
                optError->m_strField.empty() ? std::string("config") : optError->m_strField;
            return applyResult(false, "invalid_request", strField + "：" + optError->m_strMessage,
                               Json::object());
        }
        if (const auto optError = workflow::validateProjectConfigSize(jsConfig)) {
            const std::string strField =
                optError->m_strField.empty() ? std::string("config") : optError->m_strField;
            return applyResult(false, "invalid_request", strField + "：" + optError->m_strMessage,
                               Json::object());
        }
        const std::string strDigest = workflow::projectConfigDigest(jsConfig);
        const std::string strConfigId = strDigest.substr(0, 32);
        const std::string strKey = workflow::projectConfigKey(strProject, strConfigId);
        const auto optExisting = m_meta->getGeneric(MetaState::cfMeta(), strKey);
        if (optExisting.has_value()) {
            // 配置创建后不可修改：同一 ID 只回放原记录，不改写创建时间与操作者。
            const Json jsStored = parseJsonStrict(*optExisting, "project config");
            if (jsStored.value("config_digest", std::string()) != strDigest)
                return applyResult(false, "invalid_state", "配置 ID 已被不同内容占用，拒绝覆盖",
                                   Json::object());
            jsResponse = jsStored;
        } else {
            jsResponse = {{"schema_version", 1}, {"project_id", strProject},
                          {"config_id", strConfigId}, {"config_digest", strDigest},
                          {"config", jsConfig}, {"created_at", strCreatedAt},
                          {"created_by", strActor}};
            workflow::put(vWrites, strKey, jsResponse);
        }
    } else if (strOp == cmd::kSetQualityProjectActivation) {
        const auto iterExpected = jsCmd.find("expected_revision");
        if (iterExpected == jsCmd.end() || !iterExpected->is_number_unsigned())
            return applyResult(false, "invalid_request",
                               "缺少 expected_revision（防并发修改），请刷新后重试", Json::object());
        const auto iterEnabled = jsCmd.find("enabled");
        if (iterEnabled == jsCmd.end() || !iterEnabled->is_boolean())
            return applyResult(false, "invalid_request", "enabled 必须为布尔值", Json::object());
        const uint64_t u64Expected = iterExpected->get<uint64_t>();
        const std::string strActivationKey = workflow::activationKey(strProject);
        Json jsRecord = workflow::read(*m_meta, strActivationKey);
        if (jsRecord.empty()) {
            jsRecord = {{"schema_version", 1}, {"project_id", strProject}, {"enabled", false},
                        {"revision", uint64_t{0}}, {"config_id", ""}, {"config_digest", ""},
                        {"updated_at", ""}, {"updated_by", ""}};
        }
        if (jsRecord.value("revision", uint64_t{0}) != u64Expected)
            return applyResult(false, "workflow_conflict", "激活记录已改变，请刷新后重试",
                               Json::object());
        const bool bEnabled = iterEnabled->get<bool>();
        if (bEnabled) {
            const std::string strConfigId = stringOrEmpty(jsCmd, "config_id");
            const std::string strConfigDigest = stringOrEmpty(jsCmd, "config_digest");
            if (strConfigId.empty() || strConfigDigest.empty())
                return applyResult(false, "invalid_request", "启用时必须提供 config_id 与 config_digest",
                                   Json::object());
            const auto optConfig = m_meta->getGeneric(
                MetaState::cfMeta(), workflow::projectConfigKey(strProject, strConfigId));
            if (!optConfig.has_value())
                return applyResult(false, "not_found", "项目质量配置不存在", Json::object());
            const Json jsStored = parseJsonStrict(*optConfig, "project config");
            if (jsStored.value("config_digest", std::string()) != strConfigDigest)
                return applyResult(false, "invalid_request", "config_digest 与所选配置不符",
                                   Json::object());
            jsRecord["config_id"] = strConfigId;
            jsRecord["config_digest"] = strConfigDigest;
        }
        jsRecord["enabled"] = bEnabled;
        jsRecord["revision"] = u64Expected + 1;
        const std::string strUpdatedAt = stringOrEmpty(jsCmd, "updated_at");
        jsRecord["updated_at"] = strUpdatedAt.empty() ? strCreatedAt : strUpdatedAt;
        jsRecord["updated_by"] = strActor;
        workflow::put(vWrites, strActivationKey, jsRecord);
        jsResponse = jsRecord;
    } else {
        return applyResult(false, "invalid_request", "未知项目质量配置命令", Json::object());
    }
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(jsResponse));
    if (!m_meta->applyBatch(vWrites)) return applyStorageFailureResult("项目质量配置保存失败");
    return applyResult(true, "ok", "", jsResponse);
}
}  // namespace sp::engine
