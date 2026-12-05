/**
 * @file workflow.cpp
 * @brief 质检工作流状态记录、配置校验与准入判定的实现。
 *
 * 约束：
 *   - 写入一律追加到调用方的 MetaState::RawWrite 批次，本文件不单独落库。
 *   - 开关关闭（`kFeature` 的 `enabled` 不是 true）时判断全部放行，行为回到旧流程；
 *     提交命令另有 `cv >= 7` 的要求。
 *   - 校验与裁决函数不读时钟、不以异常作正常分支；请求侧与 apply 侧共用同一组结论。
 *   - 状态键为 `quality/episode/<project>/<package>/<episode>`，每轮另存
 *     `quality/round/...` 历史副本。
 */
#include "engine/workflow.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <tuple>
#include <vector>
#include "common/crypto.h"
#include "common/metrics.h"
#include "engine/keycodec.h"

namespace sp::engine::workflow {
int httpErrorStatus(const std::string &strCode) {
    if (strCode == "cluster_version_too_old") return 503;
    if (strCode == "forbidden") return 403;
    if (strCode == "not_found") return 404;
    if (strCode == "invalid_request") return 422;
    // 已清除的清单 ID 是终态：创建必须换新键，重试不会成功。
    if (strCode == "snapshot_purged") return 410;
    return 409;
}

std::string prefix(const std::string &strProjectId) { return "quality/episode/" + encodeSegment(strProjectId); }
std::string key(const std::string &strProjectId, const std::string &strPackageId, uint64_t u64Episode) {
    return prefix(strProjectId) + encodeSegment(strPackageId) + encodeSegment(std::to_string(u64Episode));
}
std::string projectConfigPrefix(const std::string &strProjectId) {
    return "quality/project-config/" + encodeSegment(strProjectId) + "/";
}
std::string projectConfigKey(const std::string &strProjectId, const std::string &strConfigId) {
    return projectConfigPrefix(strProjectId) + encodeSegment(strConfigId);
}
std::string activationKey(const std::string &strProjectId) {
    return "quality/activation/" + encodeSegment(strProjectId);
}
std::string projectConfigDigest(const Json &jsConfig) { return sha256Hex(canonicalJson(jsConfig)); }
std::string projectConfigId(const Json &jsConfig) { return projectConfigDigest(jsConfig).substr(0, 32); }
Json read(MetaState &meta, const std::string &strKey) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(), strKey);
    return optRaw.has_value() ? parseJsonStrict(*optRaw, "workflow") : Json::object();
}
bool enabled(MetaState &meta) { return read(meta, kFeature).value("enabled", false); }
SubmissionQuality submissionQuality(MetaState &meta, const std::string &strProjectId) {
    SubmissionQuality quality;
    Json jsActivation;
    try {
        jsActivation = read(meta, activationKey(strProjectId));
    } catch (const std::exception &) {
        quality.m_strError = "项目质量激活记录不可解析，请联系管理员";
        return quality;
    }
    if (jsActivation.empty()) return quality;
    const Json jsEnabled = jsActivation.value("enabled", Json());
    if (!jsEnabled.is_boolean()) {
        quality.m_strError = "项目质量激活记录缺少可用开关，请联系管理员";
        return quality;
    }
    const std::string strConfigId = jsActivation.value("config_id", std::string());
    const std::string strConfigDigest = jsActivation.value("config_digest", std::string());
    if (!jsEnabled.get<bool>()) {
        // 只有曾启用的项目才按暂停拒绝；从未启用的记录保持旧模式。
        if (jsActivation.value("revision", uint64_t{0}) >= 1 && !strConfigId.empty())
            quality.m_bPaused = true;
        return quality;
    }
    if (strConfigId.empty() || strConfigDigest.empty()) {
        quality.m_strError = "项目质量激活记录缺少配置引用，请联系管理员";
        return quality;
    }
    Json jsRecord;
    try {
        jsRecord = read(meta, projectConfigKey(strProjectId, strConfigId));
    } catch (const std::exception &) {
        quality.m_strError = "项目质量配置不可解析，请联系管理员";
        return quality;
    }
    if (jsRecord.empty()) {
        quality.m_strError = "项目质量配置不存在，请联系管理员";
        return quality;
    }
    if (jsRecord.value("config_digest", std::string()) != strConfigDigest) {
        quality.m_strError = "项目质量配置摘要与激活记录不一致，请联系管理员";
        return quality;
    }
    const Json jsConfig = jsRecord.value("config", Json::object());
    if (const auto optError = validateProjectConfig(jsConfig)) {
        const std::string strField =
            optError->m_strField.empty() ? std::string("config") : optError->m_strField;
        quality.m_strError = "项目质量配置不可用（" + strField + "）：" + optError->m_strMessage;
        return quality;
    }
    // 摘要覆盖配置正文：内容被改写但记录摘要未变时同样拒绝，不按改写后的内容提交。
    if (projectConfigDigest(jsConfig) != strConfigDigest) {
        quality.m_strError = "项目质量配置内容与摘要不一致，请联系管理员";
        return quality;
    }
    quality.m_bNewMode = true;
    quality.m_strMode = jsConfig.value("mode", std::string());
    quality.m_strConfigId = strConfigId;
    quality.m_strConfigDigest = strConfigDigest;
    quality.m_strReportSchemaVersion = jsConfig.value("report_schema_version", std::string());
    quality.m_strRulesVersion = jsConfig.value("rules_version", std::string());
    quality.m_strExtractorVersion = jsConfig.value("extractor_version", std::string());
    return quality;
}
// 生成质检配置缺省值。
//
// - 六个版本字段与旧硬编码逐字一致，行为不变。
// - 证据上限与保留期是运行参数，缺省沿用旧值；读取方一律 .value(field, 默认)，
//   容忍旧记录缺字段。
Json defaultConfig() {
    return {{"qc_rule_version", "qc_v2.0"}, {"extractor_version", "fx_v1.3"},
            {"ontology_version", "event_v2.0"}, {"robot_profile_version", "robot02_v3"},
            {"template_versions", {{"pick_place_single_arm", "tpl_v1"}}},
            {"qc_config_version", "quality_workflow_defaults_v1"},
            {"evidence_max_total_bytes", 16LL << 20}, {"evidence_max_file_bytes", 4LL << 20},
            {"purge_retention_days", 30}};
}
Json config(MetaState &meta) { return read(meta, kConfig); }
void put(std::vector<MetaState::RawWrite> &vWrites, const std::string &strKey, const Json &jsValue) {
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), strKey, dumpJson(jsValue)));
}
// 生成某一轮的归档键。
//
// - 轮次与集号来自记录本身，调用方先归档旧记录再推进轮次。
// - 同一轮重复归档得到同一键，值被覆盖，不追加重复历史。
static std::string historyKey(const Json &jsFlow) {
    return "quality/round/" + encodeSegment(jsFlow.value("project_id", "")) +
           encodeSegment(jsFlow.value("package_id", "")) +
           encodeSegment(std::to_string(jsFlow.value("episode_index", uint64_t{0}))) +
           encodeSegment(std::to_string(jsFlow.value("round", uint64_t{0})));
}
std::string submitError(MetaState &meta, const Json &jsCmd) {
    const bool bQualityMode =
        jsCmd.value("quality_mode", std::string()) == kQualityModeAnnotatedMultimodalV1;
    if (!enabled(meta) && !bQualityMode) return {};
    Json jsConfig;
    std::string strConfigError;
    // 旧模式仍依赖全局配置；新版模式的规则与提取器版本随命令冻结，不读旧配置。
    if (!bQualityMode) {
        if (!loadConfig(meta, jsConfig, strConfigError)) return strConfigError;
        if (jsCmd.value("cv", uint64_t{0}) < 7) return "新流程已启用，请升级客户端后提交";
    }
    const Json jsFlow = read(meta, key(jsCmd.value("project_id", ""), jsCmd.value("package_id", ""),
                                     jsCmd.value("episode_index", uint64_t{0})));
    const std::string strState = jsFlow.value("state", "");
    if (strState == "QC_QUEUED" || strState == "QC_RUNNING" || strState == "AWAITING_REVIEW" || strState == "QC_FAILED") return "请等待本轮质检处理完成后再修改提交";
    if (strState == "QUARANTINED") return "数据已隔离，请先由质检人员处理";
    if (strState == "NEEDS_CONFIRMATION") return "数据待进一步确认，请先由质检人员处理";
    if (strState == "RETURNED" && jsFlow.value("rework", Json::object()).value("summary", "").empty())
        return "请填写并保存本次修改说明";
    if (strState == "RETURNED") {
        const Json jsResponses = jsFlow.value("rework", Json::object()).value("responses", Json::array());
        for (const Json &jsIssue : jsFlow.value("return_issues", Json::array())) {
            bool bFound = false;
            for (const Json &jsResponse : jsResponses) if (jsResponse.value("issue_id", "") == jsIssue.value("issue_id", "") && !jsResponse.value("response", "").empty()) bFound = true;
            if (!bFound) return "请逐项填写退回问题的修改回应";
        }
    }
    if (strState == "RETURNED" && jsCmd.value("blob_sha256", "") == jsFlow.value("annotation_digest", ""))
        return "标注内容没有变化；如有异议，请申请进一步确认";
    return {};
}
std::string appendSubmission(MetaState &meta, const Json &jsCmd, uint64_t u64Version,
                             std::vector<MetaState::RawWrite> &vWrites, Json &jsResponse) {
    const std::string strQualityMode = jsCmd.value("quality_mode", std::string());
    const bool bQualityMode = strQualityMode == kQualityModeAnnotatedMultimodalV1;
    // 新版模式由项目激活记录决定，不受旧总开关影响；旧模式仍要求总开关与 cv>=7。
    if (!bQualityMode && (!enabled(meta) || jsCmd.value("cv", uint64_t{0}) < 7)) return {};
    const std::string strProject = jsCmd.value("project_id", "");
    Json jsFrozenConfig;
    // 冻结配置正文：命令只携带引用，apply 从状态机读取并按上限复核，避免日志正文与
    // 激活记录出现两份可漂移的副本。读取与重放都是确定性的。
    if (bQualityMode) {
        // 命令冻结的配置必须仍是当前激活配置：暂停、换配置或记录损坏后不得再落旧依据。
        Json jsActivation;
        try {
            jsActivation = read(meta, activationKey(strProject));
        } catch (const std::exception &) {
            return "激活配置已变化";
        }
        if (jsActivation.empty() || !jsActivation.value("enabled", false) ||
            jsActivation.value("config_id", std::string()) !=
                jsCmd.value("quality_config_id", std::string()) ||
            jsActivation.value("config_digest", std::string()) !=
                jsCmd.value("quality_config_digest", std::string())) {
            return "激活配置已变化";
        }
        Json jsProjectConfig;
        try {
            jsProjectConfig = read(
                meta, projectConfigKey(strProject, jsCmd.value("quality_config_id", std::string())));
        } catch (const std::exception &) {
            return "激活配置已变化";
        }
        if (jsProjectConfig.empty() ||
            jsProjectConfig.value("config_digest", std::string()) !=
                jsCmd.value("quality_config_digest", std::string()))
            return "激活配置已变化";
        jsFrozenConfig = jsProjectConfig.value("config", Json::object());
        if (projectConfigDigest(jsFrozenConfig) !=
            jsCmd.value("quality_config_digest", std::string()))
            return "激活配置已变化";
        // 存量配置可能超过 128 KiB：冻结会让任务正文超出跨语言可处理范围，整次提交失败。
        if (canonicalJson(jsFrozenConfig).size() > kProjectConfigMaxCanonicalBytes)
            return "项目质量配置正文超过 128 KiB 上限，请联系管理员重新创建配置";
    }
    const std::string strPackage = jsCmd.value("package_id", "");
    const uint64_t u64Episode = jsCmd.value("episode_index", uint64_t{0});
    const std::string strKey = key(strProject, strPackage, u64Episode);
    const Json jsOld = read(meta, strKey);
    if (!jsOld.empty()) put(vWrites, historyKey(jsOld), jsOld);
    const uint64_t u64Round = jsOld.value("round", uint64_t{0}) + 1;
    const std::string strSubmission = jsCmd.value("submission_id", "");
    const std::string strTask = sha256Hex(strSubmission + "/qc/1").substr(0, 32);
    Json jsConfig;
    std::string strConfigError;
    // 提交入口已由 submitError 拦截配置错误；此处早退，避免写出半配置的质检任务。
    // 新版模式的版本要求已随命令冻结，缺旧配置时仍按冻结值建任务。
    if (!loadConfig(meta, jsConfig, strConfigError) && !bQualityMode) return {};
    // 派生输入冻结：被检派生版本就是本次提交的标注版本；摘要取该版本记录的清单摘要，
    // 记录不可读时留空（报告仍要求非空，核验范围不靠猜测补齐）。
    std::string strDerivedDigest = jsCmd.value("derived_digest", std::string());
    if (strDerivedDigest.empty()) {
        if (const auto optSubmittedVersion = meta.getPackageVersion(strPackage, u64Version);
            optSubmittedVersion.has_value()) {
            try {
                strDerivedDigest = parseJsonStrict(*optSubmittedVersion, "derived version")
                                       .value("manifest_digest", "");
            } catch (const std::exception &) {
                strDerivedDigest.clear();
            }
        }
    }
    Json jsParams = {{"bindings", Json::array()}, {"qc_config_version", jsConfig.value("qc_config_version", "")},
        {"robot_profile_version", jsConfig.value("robot_profile_version", "")},
        {"template_versions", jsConfig.value("template_versions", Json::object())},
        {"episodes", Json::array({u64Episode})}, {"workflow_round", u64Round},
        {"annotation_digest", jsCmd.value("blob_sha256", "")},
        {"submission_id", strSubmission}, {"qc_rule_version", jsConfig.value("qc_rule_version", "")},
        {"extractor_version", jsConfig.value("extractor_version", "")}, {"ontology_version", jsConfig.value("ontology_version", "")}};
    // 新版模式随任务冻结配置正文与派生输入；旧模式不写这些键，任务形状保持不变。
    if (bQualityMode) {
        jsParams["quality_config"] = jsFrozenConfig;
        jsParams["derived_version"] = u64Version;
        jsParams["derived_digest"] = strDerivedDigest;
    }
    Json jsFlow = {{"project_id", strProject}, {"package_id", strPackage}, {"episode_index", u64Episode},
        {"state", "QC_QUEUED"}, {"round", u64Round}, {"revision", jsOld.value("revision", uint64_t{0}) + 1},
        {"attempt", 1}, {"task_id", strTask}, {"submission_id", strSubmission},
        {"annotation_path", jsCmd.value("annotation_path", "")}, {"legacy_annotation_path", jsCmd.value("legacy_annotation_path", "")},
        {"submitted_episode", jsCmd.value("submitted_episode", Json::object())},
        {"input_manifest_digest", jsCmd.value("source_manifest_digest", "")}, {"raw_digest", jsCmd.value("raw_digest", "")},
        {"annotation_version", u64Version}, {"annotation_digest", jsCmd.value("blob_sha256", "")},
        {"annotator_id", jsCmd.value("annotator_id", "")}, {"assignee_id", ""},
        {"return_count", jsOld.value("return_count", 0)}, {"created_at", jsCmd.value("created_at", "")},
        {"updated_at", jsCmd.value("created_at", "")}, {"issues", Json::array()},
        {"submitted_rework", jsOld.value("rework", Json::object())},
        {"previous_issues", jsOld.value("return_issues", Json::array())},
        {"previous_review", jsOld.value("review", Json::object())},
        {"previous_annotation_version", jsOld.value("annotation_version", uint64_t{0})}};
    // 新版模式冻结提交依据；旧模式不写这些键，任务与流转 JSON 保持原形状。
    uint64_t u64QualityGeneration = 0;
    uint64_t u64QualityAttempt = 0;
    if (bQualityMode) {
        u64QualityGeneration = jsCmd.value("quality_generation", kQualityFirstGeneration);
        u64QualityAttempt = jsCmd.value("quality_attempt", uint64_t{1});
        jsFlow["quality_mode"] = strQualityMode;
        jsFlow["quality_config_id"] = jsCmd.value("quality_config_id", std::string());
        jsFlow["quality_config_digest"] = jsCmd.value("quality_config_digest", std::string());
        jsFlow["quality_report_schema_version"] =
            jsCmd.value("quality_report_schema_version", std::string());
        jsFlow["generation"] = u64QualityGeneration;
    }
    Json jsTask = {{"task_id", strTask}, {"project_id", strProject}, {"state", "QUEUED"},
        {"source_package_id", strPackage}, {"source_version", u64Version},
        {"converter", "lerobot-event-qc"}, {"parameters", jsParams}, {"worker_id", ""},
        {"progress", 0}, {"attempts", 0}, {"lease_expires_ms", 0},
        {"created_at", jsCmd.value("created_at", "")}, {"error", nullptr}};
    if (bQualityMode) {
        // 能力要求是领取侧的匹配依据：converter、模式、报告格式与规则/提取器版本全部冻结。
        jsTask["quality_mode"] = strQualityMode;
        jsTask["quality_config_id"] = jsCmd.value("quality_config_id", std::string());
        jsTask["quality_config_digest"] = jsCmd.value("quality_config_digest", std::string());
        jsTask["quality_report_schema_version"] =
            jsCmd.value("quality_report_schema_version", std::string());
        jsTask["quality_generation"] = u64QualityGeneration;
        jsTask["quality_attempt"] = u64QualityAttempt;
        jsTask["required_capabilities"] = {
            {"converter", "lerobot-event-qc"},
            {"modes", Json::array({strQualityMode})},
            {"report_schema_versions",
             Json::array({jsCmd.value("quality_report_schema_version", std::string())})},
            {"qc_rule_versions", Json::array({jsCmd.value("quality_rules_version", std::string())})},
            {"extractor_versions",
             Json::array({jsCmd.value("quality_extractor_version", std::string())})},
            // 契约 0 的存量配置只声明 "0"：Worker 据此拒绝按 v1 语义解释缺字段的配置。
            {"config_contract_versions",
             Json::array({jsFrozenConfig.contains("config_contract_version") ? std::string("1")
                                                                            : std::string("0")})}};
    }
    put(vWrites, keyConversion(strTask), jsTask);
    put(vWrites, keyConvIndex(strProject, strTask), Json::object());
    put(vWrites, strKey, jsFlow);
    put(vWrites, historyKey(jsFlow), jsFlow);
    put(vWrites, "quality/action/" + encodeSegment(strProject) + encodeSegment(sha256Hex(strSubmission)),
        {{"package_id", strPackage}, {"episode_index", u64Episode}, {"round", u64Round}, {"revision", jsFlow["revision"]},
         {"action", {{"operation", "submit"}, {"actor_id", jsFlow["annotator_id"]}, {"created_at", jsFlow["created_at"]}, {"reason", u64Round > 1 ? "提交修改，等待复核" : "提交标注，开始自动检查"}}}});
    jsResponse["workflow"] = jsFlow;
    if (bQualityMode) {
        // 提交响应回带冻结身份；流转详情本来就会原样返回这些字段。
        jsResponse["generation"] = u64QualityGeneration;
        jsResponse["quality_mode"] = strQualityMode;
        jsResponse["quality_config_id"] = jsFlow["quality_config_id"];
        jsResponse["quality_config_digest"] = jsFlow["quality_config_digest"];
    }
    return {};
}
bool appendTaskState(MetaState &meta, const Json &jsTask,
                     std::vector<MetaState::RawWrite> &vWrites, bool bClearStaleFailure) {
    const Json jsParams = jsTask.value("parameters", Json::object());
    if (!jsParams.contains("workflow_round")) return false;
    const Json jsEpisodes = jsParams.value("episodes", Json::array());
    if (jsEpisodes.size() != 1) return false;
    const std::string strKey = key(jsTask.value("project_id", ""), jsTask.value("source_package_id", ""),
                                   jsEpisodes[0].get<uint64_t>());
    Json jsFlow = read(meta, strKey);
    // 迁移期间清单由迁移流程独占，任务状态不得改写。
    if (jsFlow.value("migration_hold", false)) return false;
    // 迟到的旧任务不能覆盖新一轮的状态：任务 ID 与轮次都必须与当前记录一致。
    if (jsFlow.value("task_id", "") != jsTask.value("task_id", "") ||
        jsFlow.value("round", uint64_t{0}) != jsParams.value("workflow_round", uint64_t{0})) {
        // 终态结果被更晚的任务取代：返回迟到标记，由 Leader 完成回报路径计数。
        const std::string strLateState = jsTask.value("state", "");
        // 迟到标记随 apply 结果返回，由 Leader 完成回报路径计一次指标；apply 本身不计数。
        return !jsFlow.empty() && (strLateState == "SUCCEEDED" ||
                                   strLateState == "FAILED" ||
                                   strLateState == "CANCELED");
    }
    const std::string strState = jsTask.value("state", "");
    // 新一代检查成功时清掉上一代的失败事实：旧 error/error_code/不可重试标记若留着，
    // retry 会被旧标记永久拒绝，审核页也会继续显示已失效的失败原因。
    //
    // - 只在调用方按命令版本要求清理时执行：旧日志重放必须写出与当初相同的记录，
    //   否则同一命令在不同版本节点上得到不同流转。
    // - 只对成功落盘清理：执行中/排队中的新一代还没有结论，此时清掉失败事实＋禁止重试
    //   的标记，会让“仍在排队”的状态早于结论翻转，重试窗口与 fail-closed 语义被提前打开。
    if (bClearStaleFailure && strState == "SUCCEEDED") {
        jsFlow.erase("error");
        jsFlow.erase("error_code");
        jsFlow.erase("quality_issue_set_not_retryable");
    }
    if (strState == "RUNNING") jsFlow["state"] = "QC_RUNNING";
    else if (strState == "QUEUED") jsFlow["state"] = "QC_QUEUED";
    else if (strState == "FAILED" || strState == "CANCELED") {
        // 问题集合超过审核上限不是普通失败：进入待人工确认并禁止重试原输入。
        const std::string strErrorCode = jsTask.value("error_code", std::string());
        jsFlow["state"] = strErrorCode == "quality_issues_exceed_review_limit"
                              ? std::string("NEEDS_CONFIRMATION")
                              : std::string("QC_FAILED");
        if (!strErrorCode.empty()) jsFlow["error_code"] = strErrorCode;
        if (strErrorCode == "quality_issues_exceed_review_limit")
            jsFlow["quality_issue_set_not_retryable"] = true;
        jsFlow["error"] = jsTask.value("error", Json());
    } else if (strState == "SUCCEEDED") {
        const Json jsResult = jsTask.value("quality_result", Json::object());
        if (jsResult.empty()) {
            jsFlow["state"] = "QC_FAILED";
            jsFlow["error"] = "检查报告未通过服务端核验，请重试";
        } else {
            jsFlow["state"] = "AWAITING_REVIEW";
            jsFlow["machine_decision"] = jsResult.value("decision", "REVIEW");
            const Json jsQcRef = jsResult.value("qc_ref", Json::object());
            jsFlow["qc_ref"] = jsQcRef;
            if (jsResult.contains("issue_summary")) {
                // 新版报告：流转只保存摘要与需处理子集，完整集合留在报告 Blob（§7.4）。
                jsFlow["issue_summary"] = jsResult.value("issue_summary", Json::object());
                jsFlow["must_handle_issues"] = jsResult.value("issues", Json::array());
                jsFlow["must_handle_ids"] = jsResult.value("must_handle_ids", Json::array());
                jsFlow["issues_truncated"] = jsResult.value("issues_truncated", false);
                if (jsResult.value("issues_ref", Json()).is_object() &&
                    !jsResult.value("issues_ref", Json()).empty())
                    jsFlow["issues_ref"] = jsResult["issues_ref"];
                jsFlow.erase("issues");
            } else {
                // 旧报告（schema=1 / 无摘要）：保持原行为，完整问题进流转。
                jsFlow["issues"] = jsResult.value("issues", Json::array());
            }
            // schema=2 报告把运行身份与逐流覆盖同时写到流转顶层：审核页与训练判定直接读取，
            // 不必再穿透 qc_ref。身份字段在核验时已与任务冻结值逐项比较，这里只做投影。
            if (jsQcRef.value("quality_report_schema_version", std::string()) == "2") {
                jsFlow["generation"] = jsQcRef.value("quality_generation", uint64_t{0});
                jsFlow["quality_mode"] = jsQcRef.value("quality_mode", std::string());
                jsFlow["quality_config_id"] = jsQcRef.value("quality_config_id", std::string());
                jsFlow["quality_config_digest"] =
                    jsQcRef.value("quality_config_digest", std::string());
                jsFlow["quality_report_schema_version"] = std::string("2");
                jsFlow["quality_attempt"] = jsQcRef.value("quality_attempt", uint64_t{0});
                jsFlow["coverage"] = jsQcRef.value("coverage", Json::array());
                jsFlow["training_blockers"] = jsQcRef.value("training_blockers", Json::array());
            }
        }
    } else {
        return false;
    }
    // 心跳只更新进度不改状态，状态未变时不递增 revision，已打开的审核表单不会失效。
    if (jsFlow.value("state", "") != read(meta, strKey).value("state", "")) {
        jsFlow["revision"] = jsFlow.value("revision", uint64_t{0}) + 1;
        const std::string strTimeField = strState == "RUNNING" ? "started_at" : "completed_at";
        const Json jsTime = jsTask.value(strTimeField, Json());
        if (jsTime.is_string()) jsFlow["updated_at"] = jsTime;
        put(vWrites, "quality/action/" + encodeSegment(jsFlow.value("project_id", "")) +
            encodeSegment(sha256Hex(jsTask.value("task_id", "") + "/" + std::to_string(jsFlow["revision"].get<uint64_t>()))),
            {{"package_id", jsFlow["package_id"]}, {"episode_index", jsFlow["episode_index"]}, {"round", jsFlow["round"]}, {"revision", jsFlow["revision"]},
             {"action", {{"operation", jsFlow["state"]}, {"actor_id", jsTask.value("worker_id", "")}, {"created_at", jsFlow["updated_at"]}, {"reason", "自动检查状态更新"}, {"task_id", jsTask["task_id"]}}}});
    }
    put(vWrites, strKey, jsFlow);
    put(vWrites, historyKey(jsFlow), jsFlow);
    return false;
}

void recordQualityReportOutcome(const Json &jsQualityResult) {
    if (!jsQualityResult.is_object() || jsQualityResult.empty()) return;
    const std::string strDecision = jsQualityResult.value("decision", std::string());
    if (strDecision == "PASS") {
        Metrics::instance().increment("sp_quality_report_pass_total");
    } else if (strDecision == "REVIEW") {
        Metrics::instance().increment("sp_quality_report_review_total");
    } else if (strDecision == "REJECT") {
        Metrics::instance().increment("sp_quality_report_reject_total");
    }
    const Json jsQcRef = jsQualityResult.value("qc_ref", Json::object());
    // 覆盖不足按报告计数（任一流 execution=insufficient 只 +1），避免按流放大。
    for (const Json &jsCoverage : jsQcRef.value("coverage", Json::array())) {
        if (jsCoverage.is_object() &&
            jsCoverage.value("execution", std::string()) == "insufficient") {
            Metrics::instance().increment("sp_quality_coverage_insufficient_total");
            break;
        }
    }
    if (!jsQcRef.value("training_blockers", Json::array()).empty())
        Metrics::instance().increment("sp_quality_training_blocked_total");
}

void recordQualityQcFailed() { Metrics::instance().increment("sp_quality_report_qc_failed_total"); }
namespace {
// 训练阻断码归入固定类别；原码仍透传，未知码不丢弃。
//
// - 类别只用于前端分组与稳定判定：报告训练阻断是字符串，语义由码前缀约定。
// - 无法识别的码按训练输入不完整处理，保留原文，绝不因未知而放行。
std::string trainingBlockerCategory(const std::string &strCode) {
    if (strCode == "no_frames" || strCode.starts_with("camera_missing:") ||
        strCode.starts_with("stream_insufficient:cameras/")) {
        return "camera_incomplete";
    }
    if (strCode == "time_axis_unavailable" || strCode == "time_axis_columns_missing" ||
        strCode.starts_with("stream_insufficient:time_axis")) {
        return "time_mapping_unconfirmed";
    }
    if (strCode == "state_columns_missing" || strCode.starts_with("stream_insufficient:state")) {
        return "state_semantics_unconfirmed";
    }
    if (strCode.starts_with("stream_insufficient:") || strCode.ends_with("_columns_missing")) {
        return "key_semantics_unconfirmed";
    }
    return "training_input_incomplete";
}
std::string trainingBlockerMessage(const std::string &strCategory, const std::string &strCode) {
    if (strCategory == "camera_incomplete") return "三路相机输入不完整：" + strCode;
    if (strCategory == "time_mapping_unconfirmed") return "必要时间对应未确认：" + strCode;
    if (strCategory == "state_semantics_unconfirmed") return "必要状态含义未确认：" + strCode;
    if (strCategory == "key_semantics_unconfirmed") return "关键语义未确认：" + strCode;
    if (strCategory == "accepted_limitation_blocks_training")
        return "已接受限制声明阻断训练：" + strCode;
    if (strCategory == "review_or_report_stale") return "当前审核或报告已过期：" + strCode;
    return "训练输入未满足：" + strCode;
}
// 读取非负整数；缺失或类型非法按 0 处理，避免读路径因畸形记录抛异常。
uint64_t nonNegativeUintOrZero(const Json &jsValue) {
    if (jsValue.is_number_unsigned()) return jsValue.get<uint64_t>();
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        return i64Value < 0 ? 0 : static_cast<uint64_t>(i64Value);
    }
    return 0;
}
}  // namespace

Json admission(const Json &jsFlow) {
    Json jsReasons = Json::array();
    Json jsBlockers = Json::array();
    std::set<std::string> setBlockerCodes;
    // 每个阻断同时进入 blockers（带码与说明）与 reasons（兼容既有调用方）。
    auto fnAddBlocker = [&](const std::string &strCode, const std::string &strCategory) {
        if (strCode.empty() || !setBlockerCodes.insert(strCode).second) return;
        const std::string strMessage = trainingBlockerMessage(strCategory, strCode);
        jsBlockers.push_back(
            {{"code", strCode}, {"category", strCategory}, {"message", strMessage}});
        jsReasons.push_back("训练阻断：" + strMessage);
    };
    if (jsFlow.value("state", "") != "APPROVED") jsReasons.push_back("尚未质检合格");
    const Json jsEvidence = jsFlow.value("training_evidence", Json::object());
    if (jsFlow.value("submitted_episode", Json::object()).value("outcome", "") != "success") jsReasons.push_back("已提交标注的结果不是成功");
    if (!jsEvidence.value("english_verified", false)) jsReasons.push_back("英文指令尚未核验");
    if (jsEvidence.value("outcome", "") != "success") jsReasons.push_back("未确认任务成功");
    if (jsEvidence.value("control_mode", "") != "teleop_only" ||
        jsEvidence.value("control_evidence", Json::array()).empty()) jsReasons.push_back("缺少全程纯遥操作证据");
    if (jsEvidence.value("conflicting_control", false)) jsReasons.push_back("控制来源证据存在冲突");
    for (const char *szField : {"instruction", "instruction_english", "instruction_source", "collection_batch_id",
                                "robot_id", "task_id", "scene_id", "verified_by", "verified_at"}) {
        if (jsEvidence.value(szField, "").empty()) jsReasons.push_back(std::string("缺少训练信息：") + szField);
    }
    if (jsEvidence.value("annotation_digest", "") != jsFlow.value("annotation_digest", "") ||
        jsEvidence.value("qc_ref", Json()) != jsFlow.value("qc_ref", Json())) jsReasons.push_back("训练证据未针对当前标注及质检确认");
    if (!jsFlow.contains("qc_ref") || !jsFlow.contains("review")) jsReasons.push_back("缺少有效质检或审核依据");

    // schema=2 报告的训练阻断原样透传；顶层缺失时回退 qc_ref，兼容先于投影写入的记录。
    const Json jsQcRef = jsFlow.value("qc_ref", Json::object());
    Json jsReportBlockers = jsFlow.value("training_blockers", Json::array());
    if (!jsReportBlockers.is_array() || jsReportBlockers.empty()) {
        jsReportBlockers = jsQcRef.is_object()
            ? jsQcRef.value("training_blockers", Json::array())
            : Json::array();
    }
    for (const Json &jsBlocker : jsReportBlockers) {
        if (!jsBlocker.is_string()) continue;
        const std::string strCode = jsBlocker.get<std::string>();
        if (!strCode.empty()) fnAddBlocker(strCode, trainingBlockerCategory(strCode));
    }
    // 已接受限制只在 training_impact=blocks 时阻断，且不解除报告给出的阻断。
    const Json jsLimitations = jsFlow.value("limitations", Json::array());
    if (jsLimitations.is_array()) {
        for (const Json &jsLimit : jsLimitations) {
            if (!jsLimit.is_object()) continue;
            const Json jsImpact = jsLimit.value("training_impact", Json());
            if (!jsImpact.is_string() || jsImpact.get<std::string>() != "blocks") continue;
            const Json jsIssueValue = jsLimit.value("issue_id", Json());
            const std::string strIssue =
                jsIssueValue.is_string() ? jsIssueValue.get<std::string>() : std::string();
            fnAddBlocker(strIssue.empty() ? "accepted_limitation_blocks_training"
                                          : "accepted_limitation_blocks_training:" + strIssue,
                         "accepted_limitation_blocks_training");
        }
    }
    // 审核与报告必须仍指向当前依据；新版审核还要求代次一致。
    const Json jsReview = jsFlow.value("review", Json::object());
    if (!jsQcRef.empty() && jsReview.is_object()) {
        // 旧审核记录没有 qc_ref 字段：不能凭缺失判定过期，否则升级后历史合格数据
        // 会全部失去训练资格。只有记录里明确写了不同依据时才阻断。
        if (jsReview.contains("qc_ref") &&
            jsReview.value("qc_ref", Json()) != jsQcRef) {
            fnAddBlocker("review_qc_ref_mismatch", "review_or_report_stale");
        }
        const Json jsFlowSchema = jsFlow.value("quality_report_schema_version", Json());
        if (jsFlowSchema.is_string() && jsFlowSchema.get<std::string>() == "2" &&
            nonNegativeUintOrZero(jsReview.value("generation", Json())) !=
                nonNegativeUintOrZero(jsFlow.value("generation", Json()))) {
            fnAddBlocker("review_generation_mismatch", "review_or_report_stale");
        }
    }
    if (!jsEvidence.empty() && jsEvidence.value("qc_ref", Json()) != jsQcRef)
        fnAddBlocker("training_evidence_qc_ref_mismatch", "review_or_report_stale");
    // 本函数不读 jsFlow["eligible"]：前端布尔值不能豁免服务端判定。
    return {{"eligible", jsReasons.empty()}, {"reasons", jsReasons}, {"blockers", jsBlockers}};
}
bool versionPinned(MetaState &meta, const std::string &strPackageId, uint64_t u64Version) {
    return meta.getGeneric(MetaState::cfMeta(), "training/pin/" + encodeSegment(strPackageId) +
                           encodeSegment(std::to_string(u64Version))).has_value();
}
namespace {
// 活动质检流转状态：这些状态下报告及其证据仍会被审核/复检引用，版本不能删除。
//
// 运行中与失败待重试的流转同样持有冻结输入，删除版本会让重试无法开始，必须一并阻断。
const std::set<std::string> &activeQualityFlowStates() {
    static const std::set<std::string> s_setStates = {
        "QC_QUEUED", "QC_RUNNING", "QC_FAILED",  "AWAITING_REVIEW",
        "NEEDS_CONFIRMATION", "APPROVED",        "RETURNED", "QUARANTINED"};
    return s_setStates;
}
// 读流转里可能缺失或类型错误的文本；非法值返回空串。
std::string flowText(const Json &jsObject, const char *szField) {
    if (!jsObject.is_object()) return {};
    const Json &jsValue = jsObject.value(szField, Json());
    return jsValue.is_string() ? jsValue.get<std::string>() : std::string();
}
// 读流转里可能缺失或类型错误的版本号；非法值返回 0（0 不是任何真实版本）。
uint64_t flowVersionOf(const Json &jsObject, const char *szField) {
    if (!jsObject.is_object()) return 0;
    const Json &jsValue = jsObject.value(szField, Json());
    if (jsValue.is_number_unsigned()) return jsValue.get<uint64_t>();
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        return i64Value < 0 ? 0 : static_cast<uint64_t>(i64Value);
    }
    return 0;
}
}  // namespace

bool versionReferencedByActiveQualityFlow(MetaState &meta, const std::string &strProjectId,
                                          const std::string &strPackageId, uint64_t u64Version,
                                          std::string &strHolder) {
    if (strProjectId.empty() || strPackageId.empty() || u64Version == 0) return false;
    // 只扫描当前流转：历史轮次在 quality/round/ 下，已结束或被替代的判定不再阻断清理。
    for (const std::string &strRaw : meta.scanGeneric(MetaState::cfMeta(), prefix(strProjectId))) {
        Json jsFlow;
        try {
            jsFlow = parseJsonStrict(strRaw, "workflow");
        } catch (const std::exception &) {
            continue;
        }
        if (!jsFlow.is_object() || jsFlow.empty()) continue;
        const std::string strState = flowText(jsFlow, "state");
        if (!activeQualityFlowStates().contains(strState)) continue;
        const Json jsQcRef = jsFlow.value("qc_ref", Json());
        bool bHit = false;
        if (jsQcRef.is_object()) {
            // 质检结果版本：报告、证据与候选附件所在的版本。
            if (flowText(jsQcRef, "package_id") == strPackageId &&
                flowVersionOf(jsQcRef, "version") == u64Version)
                bHit = true;
            // 被检源版本：证据 source_refs 引用的原始/派生数据版本。
            if (!bHit && flowText(jsQcRef, "source_package_id") == strPackageId &&
                flowVersionOf(jsQcRef, "source_version") == u64Version)
                bHit = true;
        }
        // 被检派生版本：流转冻结的标注版本（提交时的输入包版本）。
        if (!bHit && flowText(jsFlow, "package_id") == strPackageId &&
            flowVersionOf(jsFlow, "annotation_version") == u64Version)
            bHit = true;
        if (!bHit) continue;
        strHolder = flowText(jsFlow, "package_id") + "/" +
                    std::to_string(flowVersionOf(jsFlow, "episode_index")) + "/" + strState;
        return true;
    }
    return false;
}

// ---- schema=2 质检报告校验（§7.1/§7.2/§7.3/§7.4） ----
namespace {
// 覆盖项的执行状态取值域；与 Worker 报告模型逐字一致。
const std::set<std::string> &mmExecutionValues() {
    static const std::set<std::string> s_setValues = {"completed", "not_applicable",
                                                      "insufficient", "not_run", "error"};
    return s_setValues;
}
// 覆盖项的结果取值域；空 issues 不代表没有未知，result 单独记录。
const std::set<std::string> &mmResultValues() {
    static const std::set<std::string> s_setValues = {"clear", "finding", "unknown"};
    return s_setValues;
}
// 提示级规则前缀：只提示标注待补齐，不把 PASS 降级（§7.2）。
const std::set<std::string> &mmHintRulePrefixes() {
    static const std::set<std::string> s_setValues = {"R20", "R23"};
    return s_setValues;
}
bool isHintRule(const std::string &strRule) {
    return mmHintRulePrefixes().contains(strRule.substr(0, 3));
}
// 非负整数转十进制文本；布尔、浮点、字符串一律返回 false。
bool canonicalUint(const Json &jsValue, std::string &strOut) {
    if (jsValue.is_number_unsigned()) {
        strOut = std::to_string(jsValue.get<uint64_t>());
        return true;
    }
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value < 0) return false;
        strOut = std::to_string(i64Value);
        return true;
    }
    return false;
}
// 非负整数取值；布尔、浮点、字符串与负数返回 nullopt。
std::optional<uint64_t> canonicalUintValue(const Json &jsValue) {
    if (jsValue.is_number_unsigned()) return jsValue.get<uint64_t>();
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value < 0) return std::nullopt;
        return static_cast<uint64_t>(i64Value);
    }
    return std::nullopt;
}
// 版本字段接受非空字符串或非负整数，统一成文本后比较。
bool canonicalVersion(const Json &jsValue, std::string &strOut) {
    if (jsValue.is_string()) {
        strOut = jsValue.get<std::string>();
        return !strOut.empty();
    }
    return canonicalUint(jsValue, strOut);
}
// 标识与摘要只接受非空字符串。
bool canonicalText(const Json &jsValue, std::string &strOut) {
    if (!jsValue.is_string()) return false;
    strOut = jsValue.get<std::string>();
    return !strOut.empty();
}
// 取报告格式版本；缺省按 1（旧报告兼容），非法类型返回 nullopt。
std::optional<uint64_t> qcSchemaVersion(const Json &jsValue) {
    if (!jsValue.is_object()) return std::nullopt;
    const auto iterSchema = jsValue.find("schema_version");
    if (iterSchema == jsValue.end()) return uint64_t{1};
    if (iterSchema->is_number_unsigned()) return iterSchema->get<uint64_t>();
    if (iterSchema->is_number_integer()) {
        const int64_t i64Value = iterSchema->get<int64_t>();
        if (i64Value < 0) return std::nullopt;
        return static_cast<uint64_t>(i64Value);
    }
    return std::nullopt;
}
// 读字段组中的非空文本；缺失或类型不符返回空串。
std::string textField(const Json &jsObject, const char *szField) {
    const Json &jsValue = jsObject.is_object() ? jsObject.value(szField, Json()) : Json();
    std::string strText;
    return canonicalText(jsValue, strText) ? strText : std::string();
}
}  // namespace

std::string issueIdFor(const std::string &strReportSha, const Json &jsIssue,
                       uint64_t u64Ordinal) {
    if (strReportSha.empty()) return {};
    // 标量文本化与核验/分页共用同一实现：对象、数组与布尔一律退化为空串，
    // 不引入新的编码分支，否则同一问题在不同路径得到不同 ID。
    const auto fnScalar = [](const Json &jsValue) {
        if (jsValue.is_number_unsigned()) return std::to_string(jsValue.get<uint64_t>());
        if (jsValue.is_number_integer()) {
            const int64_t i64Value = jsValue.get<int64_t>();
            return i64Value < 0 ? std::string() : std::to_string(i64Value);
        }
        if (jsValue.is_string()) return jsValue.get<std::string>();
        return std::string();
    };
    const Json &jsIssueBody = jsIssue.is_object() ? jsIssue : Json();
    const std::string strIssueKey = strReportSha + "/" +
        fnScalar(jsIssueBody.value("rule", Json())) + "|" +
        fnScalar(jsIssueBody.value("event_id", Json())) + "|" +
        fnScalar(jsIssueBody.value("stream", Json())) + "|" +
        fnScalar(jsIssueBody.value("window_us", Json())) + "/" + std::to_string(u64Ordinal);
    return sha256Hex(strIssueKey).substr(0, 24);
}

std::string validateQcSchemaPair(const Json &jsIndex, const Json &jsReport) {
    const std::optional<uint64_t> optIndex = qcSchemaVersion(jsIndex);
    const std::optional<uint64_t> optReport = qcSchemaVersion(jsReport);
    if (!optIndex.has_value() || !optReport.has_value()) return "报告或索引的格式版本字段非法";
    if (*optIndex != *optReport) return "报告与索引的格式版本不一致";
    // 只认已实现的 1 与 2：更高版本无法保证核验口径，不能按最新版静默放行。
    if (*optIndex != 1 && *optIndex != 2) return "不支持的报告格式版本";
    return {};
}

Json mmReportQcRef(const Json &jsReport) {
    const Json jsIdentity = jsReport.value("identity", Json::object());
    const Json jsConfig = jsReport.value("configuration", Json::object());
    return {{"quality_mode", jsReport.value("mode", std::string())},
            {"quality_config_id", jsConfig.value("config_id", std::string())},
            {"quality_config_digest", jsConfig.value("config_digest", std::string())},
            {"quality_report_schema_version", std::string("2")},
            {"quality_generation", jsIdentity.value("generation", uint64_t{0})},
            {"quality_attempt", jsIdentity.value("attempt", uint64_t{0})},
            {"coverage", jsReport.value("coverage", Json::array())},
            {"training_blockers", jsReport.value("training_blockers", Json::array())},
            {"limitations", jsReport.value("limitations", Json::array())}};
}

// ---- 证据与候选附件校验（证据契约 v1） ----
namespace {
// 包内相对路径：拒绝绝对路径、上级目录、URL 与空段。
std::string qcPathError(const std::string &strPath) {
    if (strPath.empty()) return "路径为空";
    if (strPath.front() == '/') return "路径是绝对路径";
    if (strPath.find("://") != std::string::npos) return "路径是 URL";
    if (strPath.find('\\') != std::string::npos) return "路径含反斜杠";
    size_t nStart = 0;
    while (nStart <= strPath.size()) {
        const size_t nEnd = strPath.find('/', nStart);
        const size_t nLength =
            (nEnd == std::string::npos ? strPath.size() : nEnd) - nStart;
        const std::string strSegment = strPath.substr(nStart, nLength);
        if (strSegment.empty()) return "路径含空段";
        if (strSegment == "." || strSegment == "..") return "路径含相对目录";
        if (nEnd == std::string::npos) break;
        nStart = nEnd + 1;
    }
    return {};
}
// 读 range_us：两个非负整数且起点小于止点（半开区间）。
bool rangeUsValid(const Json &jsValue, uint64_t &u64Start, uint64_t &u64End) {
    if (!jsValue.is_array() || jsValue.size() != 2) return false;
    const std::optional<uint64_t> optStart = canonicalUintValue(jsValue[0]);
    const std::optional<uint64_t> optEnd = canonicalUintValue(jsValue[1]);
    if (!optStart.has_value() || !optEnd.has_value() || *optStart >= *optEnd) return false;
    u64Start = *optStart;
    u64End = *optEnd;
    return true;
}
// 非空字符串数组。
bool nonEmptyTextArray(const Json &jsValue) {
    if (!jsValue.is_array() || jsValue.empty()) return false;
    for (const Json &jsItem : jsValue) {
        std::string strText;
        if (!canonicalText(jsItem, strText)) return false;
    }
    return true;
}
// `qc/candidates/<6 位集号>/` 前缀；集号不可得时返回空串，不做前缀约束。
std::string candidatesPrefix(const std::string &strEpisodeIndex) {
    if (strEpisodeIndex.empty()) return {};
    std::string strEpisode = strEpisodeIndex;
    if (strEpisode.size() < 6) strEpisode.insert(0, 6 - strEpisode.size(), '0');
    return "qc/candidates/" + strEpisode + "/";
}
// ---- 审核曲线附件（契约 v1）：固定路径、JS 安全整数与 MM-T02 约束 ----
constexpr uint64_t kCurvesMaxSafeInteger = 9007199254740991ULL;
constexpr uint64_t kCurvesMaxBytes = 2097152ULL;
constexpr size_t kCurvesMaxSeries = 8;
constexpr size_t kCurvesMaxDims = 64;
// 非负安全整数；布尔、浮点、字符串、负数与超过 2^53-1 一律 false。
bool curvesSafeUint(const Json &jsValue, uint64_t &u64Out) {
    const std::optional<uint64_t> optValue = canonicalUintValue(jsValue);
    if (!optValue.has_value() || *optValue > kCurvesMaxSafeInteger) return false;
    u64Out = *optValue;
    return true;
}
bool curvesText(const Json &jsValue, std::string &strOut) {
    return canonicalText(jsValue, strOut) &&
           strOut.find_first_not_of(" \t\r\n") != std::string::npos;
}
bool curvesSha256(const std::string &strValue) {
    if (strValue.size() != 64) return false;
    for (const char cChar : strValue) {
        if ((cChar < '0' || cChar > '9') && (cChar < 'a' || cChar > 'f')) return false;
    }
    return true;
}
const std::set<std::string> &curvesUnavailableReasons() {
    static const std::set<std::string> s_setReasons = {
        "timebase_unavailable", "time_axis_invalid", "insufficient_samples",
        "no_streams", "budget_exceeded"};
    return s_setReasons;
}
// 逐集固定路径；集号不可得时返回空串，由调用方拒绝。
std::string curvesPath(const std::string &strEpisodeIndex) {
    if (strEpisodeIndex.empty()) return {};
    std::string strEpisode = strEpisodeIndex;
    if (strEpisode.size() < 6) strEpisode.insert(0, 6 - strEpisode.size(), '0');
    return "qc/episodes/" + strEpisode + ".curves.json";
}
// gaps_us：null 表示未核验；数组是 [起,止) 安全整数区间，按时间有序且不重叠。
struct CurvesGaps {
    bool m_bKnown = false;
    std::vector<std::pair<uint64_t, uint64_t>> m_vGaps;
};
std::string curvesGapsError(const Json &jsValue, CurvesGaps &jsOut,
                            const std::string &strWhere) {
    jsOut = CurvesGaps{};
    if (jsValue.is_null()) return {};
    if (!jsValue.is_array()) return strWhere + " 必须是 null 或 [[起,止],...] 数组";
    jsOut.m_bKnown = true;
    for (size_t nIndex = 0; nIndex < jsValue.size(); ++nIndex) {
        const Json &jsGap = jsValue[nIndex];
        const std::string strItem = strWhere + " 第 " + std::to_string(nIndex) + " 项";
        if (!jsGap.is_array() || jsGap.size() != 2) return strItem + "必须是 [起,止]";
        uint64_t u64Start = 0;
        uint64_t u64End = 0;
        if (!curvesSafeUint(jsGap[0], u64Start) || !curvesSafeUint(jsGap[1], u64End) ||
            u64Start >= u64End)
            return strItem + "必须是 JS 安全非负整数且起小于止";
        if (!jsOut.m_vGaps.empty() && u64Start < jsOut.m_vGaps.back().second)
            return strWhere + " 必须按时间有序且不重叠";
        jsOut.m_vGaps.emplace_back(u64Start, u64End);
    }
    return {};
}
// 曲线 sidecar 的形状与 MM-T02 一致性；不读 MetaState、不依赖异常做正常分支。
std::string validateCurvesSidecar(const Json &jsCurves, const Json &jsReport,
                                  const std::string &strEpisodeIndex) {
    if (!jsCurves.is_object()) return "曲线附件必须是对象";
    const auto optSchema = canonicalUintValue(jsCurves.value("schema_version", Json()));
    if (!optSchema.has_value() || *optSchema != 1) return "曲线附件 schema_version 必须是 1";
    uint64_t u64Episode = 0;
    if (!jsCurves.contains("episode_index") ||
        !curvesSafeUint(jsCurves["episode_index"], u64Episode) || strEpisodeIndex.empty() ||
        std::to_string(u64Episode) != strEpisodeIndex)
        return "曲线附件 episode_index 与目标集不符";
    const Json jsTimebase = jsCurves.value("timebase", Json());
    if (!jsTimebase.is_object()) return "曲线附件 timebase 必须是对象";
    if (textField(jsTimebase, "unit") != "us") return "曲线附件 timebase.unit 必须是 us";
    for (const char *szField : {"clock_domain", "timestamp_kind", "reference_stream"}) {
        std::string strValue;
        if (!jsTimebase.contains(szField) || !curvesText(jsTimebase[szField], strValue))
            return std::string("曲线附件 timebase.") + szField + " 必须是非空字符串";
    }
    if (!jsCurves.contains("t_us")) return "曲线附件缺少 t_us";
    const Json &jsTimes = jsCurves["t_us"];
    if (!jsTimes.is_array() || jsTimes.size() < 2) return "曲线附件 t_us 必须是至少 2 项的数组";
    std::vector<uint64_t> vTimes;
    vTimes.reserve(jsTimes.size());
    for (size_t nIndex = 0; nIndex < jsTimes.size(); ++nIndex) {
        uint64_t u64Time = 0;
        if (!curvesSafeUint(jsTimes[nIndex], u64Time))
            return "曲线附件 t_us 第 " + std::to_string(nIndex) + " 项必须是 JS 安全非负整数";
        if (nIndex == 0 && u64Time != 0) return "曲线附件 t_us 首项必须是 0";
        if (!vTimes.empty() && u64Time <= vTimes.back()) return "曲线附件 t_us 必须严格递增";
        vTimes.push_back(u64Time);
    }
    if (!jsCurves.contains("gaps_us")) return "曲线附件缺少 gaps_us";
    CurvesGaps jsGaps;
    if (const std::string strError =
            curvesGapsError(jsCurves["gaps_us"], jsGaps, "曲线附件 gaps_us");
        !strError.empty())
        return strError;
    if (jsGaps.m_bKnown) {
        size_t nFrame = 0;
        for (const auto &[u64Start, u64End] : jsGaps.m_vGaps) {
            while (nFrame + 1 < vTimes.size() &&
                   (vTimes[nFrame] != u64Start || vTimes[nFrame + 1] != u64End))
                ++nFrame;
            if (nFrame + 1 >= vTimes.size())
                return "曲线附件 gaps_us 必须由 t_us 的相邻帧时间对组成";
            ++nFrame;
        }
    }
    const Json &jsCoverage = jsReport.value("coverage", Json());
    if (!jsCoverage.is_array()) return "曲线附件要求报告 coverage 是数组";
    const Json *pTime02 = nullptr;
    for (const Json &jsItem : jsCoverage) {
        if (!jsItem.is_object()) continue;
        if (textField(jsItem, "stream") != "time_axis" ||
            textField(jsItem, "rule") != "MM-T02")
            continue;
        if (pTime02 != nullptr)
            return "报告存在多个 time_axis/MM-T02 覆盖项，无法核对曲线 gaps_us";
        pTime02 = &jsItem;
    }
    if (pTime02 == nullptr) return "报告缺少 time_axis/MM-T02 覆盖项，无法核对曲线 gaps_us";
    if (!pTime02->contains("gaps_us"))
        return "MM-T02 coverage 缺少 gaps_us，无法核对曲线";
    CurvesGaps jsCoverageGaps;
    if (const std::string strError =
            curvesGapsError((*pTime02)["gaps_us"], jsCoverageGaps, "MM-T02 coverage.gaps_us");
        !strError.empty())
        return strError;
    if (jsGaps.m_bKnown != jsCoverageGaps.m_bKnown ||
        jsGaps.m_vGaps != jsCoverageGaps.m_vGaps)
        return "曲线附件 gaps_us 与 MM-T02 coverage.gaps_us 不一致";
    uint64_t u64SampleCount = 0;
    if (!pTime02->contains("sample_count") ||
        !curvesSafeUint((*pTime02)["sample_count"], u64SampleCount) ||
        u64SampleCount != vTimes.size())
        return "MM-T02 coverage.sample_count 必须等于 t_us 长度";
    if (!jsCurves.contains("series")) return "曲线附件缺少 series";
    const Json &jsSeries = jsCurves["series"];
    if (!jsSeries.is_array() || jsSeries.empty() || jsSeries.size() > kCurvesMaxSeries)
        return "曲线附件 series 必须是 1..8 项的数组";
    const std::set<std::string> setStreams = {"arm/left", "arm/right", "gripper/left",
                                              "gripper/right"};
    std::set<std::pair<std::string, std::string>> setSeen;
    for (size_t nSeries = 0; nSeries < jsSeries.size(); ++nSeries) {
        const Json &jsOne = jsSeries[nSeries];
        const std::string strWhere = "曲线附件 series 第 " + std::to_string(nSeries) + " 项";
        if (!jsOne.is_object()) return strWhere + "必须是对象";
        const std::string strStream = textField(jsOne, "stream");
        const std::string strKind = textField(jsOne, "kind");
        if (!setStreams.contains(strStream)) return strWhere + "的 stream 非法";
        if (strKind != "recorded" && strKind != "command")
            return strWhere + "的 kind 必须是 recorded/command";
        if (!setSeen.insert({strStream, strKind}).second)
            return strWhere + "的 (stream,kind) 重复";
        if (!jsOne.contains("dims")) return strWhere + "缺少 dims";
        const Json &jsDims = jsOne["dims"];
        if (!jsDims.is_array() || jsDims.empty() || jsDims.size() > kCurvesMaxDims)
            return strWhere + "的 dims 必须是 1..64 项的数组";
        std::set<std::string> setDims;
        for (size_t nDim = 0; nDim < jsDims.size(); ++nDim) {
            std::string strDim;
            if (!curvesText(jsDims[nDim], strDim))
                return strWhere + "的 dims 元素必须是非空字符串";
            if (!setDims.insert(strDim).second) return strWhere + "的 dims 不能重复";
        }
        if (!jsOne.contains("values")) return strWhere + "缺少 values";
        const Json &jsValues = jsOne["values"];
        if (!jsValues.is_array() || jsValues.size() != vTimes.size())
            return strWhere + "的 values 行数必须等于 t_us 长度";
        bool bHasValue = false;
        for (size_t nRow = 0; nRow < jsValues.size(); ++nRow) {
            const Json &jsRow = jsValues[nRow];
            if (!jsRow.is_array() || jsRow.size() != jsDims.size())
                return strWhere + "的 values 每行长度必须等于 dims 长度";
            for (const Json &jsValue : jsRow) {
                if (jsValue.is_null()) continue;
                if (!jsValue.is_number())
                    return strWhere + "的 values 元素只能是有限数字或 null";
                if (jsValue.is_number_float() && !std::isfinite(jsValue.get<double>()))
                    return strWhere + "的 values 不能含非有限数字";
                bHasValue = true;
            }
        }
        if (!bHasValue) return strWhere + "没有可用数值，应在 series 中省略";
    }
    return {};
}
}  // namespace

static std::string validateMmReportEvidenceImpl(const Json &jsReport,
                                                const MmEvidenceExpectation &expect,
                                                const MmEvidenceBlobReader &fnReadBlob,
                                                MmEvidenceFailure &eFailure) {
    // 默认按证据结构/引用不符归因；读取失败与候选校验在具体分支覆盖。
    eFailure = MmEvidenceFailure::kInvalid;
    const Json jsEvidence = jsReport.value("evidence_index", Json());
    if (!jsEvidence.is_array()) return "质检报告 evidence_index 必须是数组";
    // 校验一个"清单内文件引用"：路径、摘要、大小、提交状态，必要时读正文复核。
    const auto fnManifestFileError = [&](const Json &jsItem, const std::string &strWhere,
                                         const std::string &strRequiredPrefix, bool bReadContent,
                                         std::string &strBytesOut) -> std::string {
        std::string strPath;
        if (!canonicalText(jsItem.value("path", Json()), strPath)) return strWhere + "缺少 path";
        const std::string strPathError = qcPathError(strPath);
        if (!strPathError.empty()) return strWhere + "的 path 非法：" + strPathError;
        if (!strRequiredPrefix.empty() && !strPath.starts_with(strRequiredPrefix))
            return strWhere + "的 path 不在 " + strRequiredPrefix + " 下";
        const auto iterEntry = expect.m_mapEntries.find(strPath);
        if (iterEntry == expect.m_mapEntries.end())
            return strWhere + "的 path 不在质检版本清单内：" + strPath;
        const QcManifestEntry &entry = iterEntry->second;
        if (entry.m_strBlobId.empty() || entry.m_strSha256.empty())
            return strWhere + "引用的清单条目缺少 Blob 元数据";
        if (!entry.m_bCommitted) return strWhere + "引用的 Blob 未提交";
        std::string strSha;
        if (!canonicalText(jsItem.value("sha256", Json()), strSha)) return strWhere + "缺少 sha256";
        if (strSha != entry.m_strSha256) {
            // 声明摘要与清单不符属于摘要不一致，与正文复核失败同归"读取失败"。
            eFailure = MmEvidenceFailure::kReadFailed;
            return strWhere + "的 sha256 与清单条目不符";
        }
        const std::optional<uint64_t> optSize =
            canonicalUintValue(jsItem.value("size", Json()));
        if (!optSize.has_value()) return strWhere + "缺少 size";
        if (*optSize != entry.m_u64Size) return strWhere + "的 size 与清单条目不符";
        if (!bReadContent) return {};
        strBytesOut.clear();
        if (!fnReadBlob(entry.m_strBlobId, strBytesOut)) {
            eFailure = MmEvidenceFailure::kReadFailed;
            return strWhere + "的文件不可读或超过 4MiB";
        }
        if (sha256Hex(strBytesOut) != strSha) {
            eFailure = MmEvidenceFailure::kReadFailed;
            return strWhere + "的文件摘要与声明不符";
        }
        return {};
    };
    std::set<std::string> setEvidenceIds;
    uint64_t u64TotalBytes = 0;
    for (size_t nIndex = 0; nIndex < jsEvidence.size(); ++nIndex) {
        const Json &jsItem = jsEvidence[nIndex];
        const std::string strWhere = "质检报告 evidence_index 第 " + std::to_string(nIndex) + " 项";
        if (!jsItem.is_object()) return strWhere + "不是对象";
        if (!jsItem.contains("path")) {
            // schema=2 只接受可复核的 path 引用：客户端与审核页拿不到 blob_id，
            // 旧形态无法核对正文摘要与大小，直接视为无效（schema=1 不走本函数）。
            return strWhere + "必须使用 path 引用（schema=2 不再接受 blob_id）";
        }
        std::string strBytes;
        if (const std::string strFileError =
                fnManifestFileError(jsItem, strWhere, std::string(), true, strBytes);
            !strFileError.empty())
            return strFileError;
        const std::string strEvidenceId = textField(jsItem, "evidence_id");
        if (strEvidenceId.empty()) return strWhere + "缺少 evidence_id";
        if (!setEvidenceIds.insert(strEvidenceId).second)
            return strWhere + "的 evidence_id 重复：" + strEvidenceId;
        if (textField(jsItem, "kind").empty()) return strWhere + "缺少 kind";
        const std::optional<uint64_t> optEpisode =
            canonicalUintValue(jsItem.value("episode_index", Json()));
        if (!optEpisode.has_value() ||
            (!expect.m_strEpisodeIndex.empty() &&
             std::to_string(*optEpisode) != expect.m_strEpisodeIndex))
            return strWhere + "的 episode_index 与目标集不符";
        const std::string strEventId = textField(jsItem, "event_id");
        if (strEventId.empty()) return strWhere + "缺少 event_id";
        // 事件集可得时要求命中已提交事件；不可得时退化为非空校验。
        if (expect.m_bEventSetKnown && !expect.m_setEventIds.contains(strEventId))
            return strWhere + "的 event_id 不在已提交事件集内：" + strEventId;
        if (!nonEmptyTextArray(jsItem.value("streams", Json())))
            return strWhere + "的 streams 必须是非空字符串数组";
        uint64_t u64Start = 0;
        uint64_t u64End = 0;
        if (!rangeUsValid(jsItem.value("range_us", Json()), u64Start, u64End))
            return strWhere + "的 range_us 非法";
        const Json jsTimebase = jsItem.value("timebase", Json());
        if (!jsTimebase.is_object()) return strWhere + "的 timebase 必须是对象";
        for (const char *szField : {"unit", "clock_domain", "timestamp_kind", "reference_stream"})
            if (textField(jsTimebase, szField).empty())
                return strWhere + "的 timebase 缺少 " + szField;
        const Json jsSourceRefs = jsItem.value("source_refs", Json());
        if (!jsSourceRefs.is_array()) return strWhere + "的 source_refs 必须是数组";
        for (size_t nRef = 0; nRef < jsSourceRefs.size(); ++nRef) {
            const Json &jsRef = jsSourceRefs[nRef];
            const std::string strRefWhere =
                strWhere + " 的 source_refs 第 " + std::to_string(nRef) + " 项";
            if (!jsRef.is_object()) return strRefWhere + "不是对象";
            if (textField(jsRef, "package_id").empty()) return strRefWhere + "缺少 package_id";
            if (!canonicalUintValue(jsRef.value("version", Json())).has_value())
                return strRefWhere + "缺少 version";
            std::string strRefPath;
            if (!canonicalText(jsRef.value("path", Json()), strRefPath))
                return strRefWhere + "缺少 path";
            const std::string strPathError = qcPathError(strRefPath);
            if (!strPathError.empty()) return strRefWhere + "的 path 非法：" + strPathError;
            uint64_t u64RefStart = 0;
            uint64_t u64RefEnd = 0;
            if (!rangeUsValid(jsRef.value("range_us", Json()), u64RefStart, u64RefEnd))
                return strRefWhere + "的 range_us 非法";
            if (textField(jsRef, "manifest_digest").empty())
                return strRefWhere + "缺少 manifest_digest";
        }
        const std::string strConfigDigest = textField(jsItem, "config_digest");
        if (strConfigDigest.empty()) return strWhere + "缺少 config_digest";
        if (!expect.m_strConfigDigest.empty() && strConfigDigest != expect.m_strConfigDigest)
            return strWhere + "的 config_digest 与报告配置不符";
        const std::string strExtractor = textField(jsItem, "extractor_version");
        if (strExtractor.empty()) return strWhere + "缺少 extractor_version";
        if (!expect.m_strExtractorVersion.empty() &&
            strExtractor != expect.m_strExtractorVersion)
            return strWhere + "的 extractor_version 与报告配置不符";
        // 单集证据合计上限：契约 §1 的 16 MiB，按清单声明大小累加。
        u64TotalBytes += canonicalUintValue(jsItem.value("size", Json())).value_or(0);
        if (u64TotalBytes > (16ULL << 20)) return "单集证据合计超过 16MiB 上限";
    }
    if (jsReport.contains("candidates_ref")) {
        // 候选索引/分块的形状、路径与计数不符按候选校验失败归因；索引正文读不到时
        // fnManifestFileError 会改写为读取失败。
        eFailure = MmEvidenceFailure::kCandidatesInvalid;
        const Json jsRef = jsReport.value("candidates_ref", Json());
        if (!jsRef.is_object()) return "质检报告 candidates_ref 必须是对象";
        const std::string strPrefix = candidatesPrefix(expect.m_strEpisodeIndex);
        std::string strIndexBytes;
        if (const std::string strIndexError =
                fnManifestFileError(jsRef, "candidates_ref", strPrefix, true, strIndexBytes);
            !strIndexError.empty())
            return strIndexError;
        Json jsIndex;
        try {
            jsIndex = parseJsonStrict(strIndexBytes, "candidates index");
        } catch (const std::exception &) {
            return "candidates index 不是合法 JSON";
        }
        if (!jsIndex.is_object()) return "candidates index 必须是对象";
        if (jsIndex.value("schema_version", uint64_t{0}) != 1)
            return "candidates index.schema_version 必须是 1";
        const std::optional<uint64_t> optIndexEpisode =
            canonicalUintValue(jsIndex.value("episode_index", Json()));
        if (!optIndexEpisode.has_value() ||
            (!expect.m_strEpisodeIndex.empty() &&
             std::to_string(*optIndexEpisode) != expect.m_strEpisodeIndex))
            return "candidates index.episode_index 与目标集不符";
        const std::optional<uint64_t> optCount =
            canonicalUintValue(jsIndex.value("count", Json()));
        const std::optional<uint64_t> optRefCount =
            canonicalUintValue(jsRef.value("count", Json()));
        if (!optCount.has_value() || !optRefCount.has_value() || *optCount != *optRefCount)
            return "candidates_ref.count 与索引 count 不符";
        const Json jsParts = jsIndex.value("parts", Json());
        if (!jsParts.is_array()) return "candidates index.parts 必须是数组";
        uint64_t u64Sum = 0;
        for (size_t nPart = 0; nPart < jsParts.size(); ++nPart) {
            const Json &jsPart = jsParts[nPart];
            const std::string strWhere =
                "candidates index.parts 第 " + std::to_string(nPart) + " 项";
            if (!jsPart.is_object()) return strWhere + "不是对象";
            const std::optional<uint64_t> optPartCount =
                canonicalUintValue(jsPart.value("count", Json()));
            if (!optPartCount.has_value()) return strWhere + "缺少 count";
            // 分块只核对清单路径/摘要/大小；正文不读，候选只供人工查看。
            std::string strUnused;
            if (const std::string strPartError =
                    fnManifestFileError(jsPart, strWhere, strPrefix, false, strUnused);
                !strPartError.empty())
                return strPartError;
            u64Sum += *optPartCount;
        }
        if (u64Sum != *optCount) return "candidates parts 的 count 之和与索引 count 不符";
    }
    // 曲线附件（契约 v1）：有 ref 才读正文；reason 可选但仅限枚举，历史无字段不变。
    if (jsReport.contains("curves_ref") || jsReport.contains("curves_unavailable_reason")) {
        eFailure = MmEvidenceFailure::kInvalid;
        if (jsReport.contains("curves_ref") && jsReport.contains("curves_unavailable_reason"))
            return "质检报告 curves_ref 与 curves_unavailable_reason 互斥";
        if (jsReport.contains("curves_unavailable_reason")) {
            std::string strReason;
            if (!canonicalText(jsReport["curves_unavailable_reason"], strReason) ||
                !curvesUnavailableReasons().contains(strReason))
                return "质检报告 curves_unavailable_reason 取值非法";
        } else {
            const Json &jsRef = jsReport["curves_ref"];
            if (!jsRef.is_object()) return "质检报告 curves_ref 必须是对象";
            const auto optSchema = canonicalUintValue(jsRef.value("schema_version", Json()));
            if (!optSchema.has_value() || *optSchema != 1)
                return "质检报告 curves_ref.schema_version 必须是 1";
            const std::string strFixedPath = curvesPath(expect.m_strEpisodeIndex);
            if (strFixedPath.empty())
                return "质检报告 curves_ref 无法核对固定路径（缺少目标集号）";
            std::string strPath;
            if (!canonicalText(jsRef.value("path", Json()), strPath) ||
                strPath != strFixedPath)
                return "质检报告 curves_ref.path 必须是 " + strFixedPath;
            std::string strSha;
            if (!canonicalText(jsRef.value("sha256", Json()), strSha) || !curvesSha256(strSha))
                return "质检报告 curves_ref.sha256 必须是 64 位小写十六进制";
            const auto optSize = canonicalUintValue(jsRef.value("size", Json()));
            if (!optSize.has_value() || *optSize == 0 || *optSize > kCurvesMaxBytes)
                return "质检报告 curves_ref.size 必须在 1..2097152 字节内";
            std::string strBytes;
            if (const std::string strRefError =
                    fnManifestFileError(jsRef, "curves_ref", std::string(), true, strBytes);
                !strRefError.empty())
                return strRefError;
            if (static_cast<uint64_t>(strBytes.size()) != *optSize) {
                eFailure = MmEvidenceFailure::kReadFailed;
                return "质检报告 curves_ref.size 与实际序列化字节数不符";
            }
            Json jsCurves;
            try {
                jsCurves = parseJsonStrict(strBytes, "curves");
            } catch (const std::exception &) {
                return "质检报告 curves_ref 指向的文件不是合法 JSON";
            }
            return validateCurvesSidecar(jsCurves, jsReport, expect.m_strEpisodeIndex);
        }
    }
    return {};
}

std::string validateMmReportEvidence(const Json &jsReport,
                                     const MmEvidenceExpectation &expect,
                                     const MmEvidenceBlobReader &fnReadBlob,
                                     MmEvidenceFailure *pFailure) {
    MmEvidenceFailure eFailure = MmEvidenceFailure::kInvalid;
    const std::string strError =
        validateMmReportEvidenceImpl(jsReport, expect, fnReadBlob, eFailure);
    if (strError.empty()) {
        if (pFailure != nullptr) *pFailure = MmEvidenceFailure::kNone;
        return {};
    }
    if (pFailure != nullptr) *pFailure = eFailure;
    // 一次失败只记一个计数器：读取失败优先于结构/引用不符。
    if (eFailure == MmEvidenceFailure::kReadFailed) {
        Metrics::instance().increment("sp_quality_evidence_read_failed_total");
    } else if (eFailure == MmEvidenceFailure::kCandidatesInvalid) {
        Metrics::instance().increment("sp_quality_candidates_invalid_total");
    } else {
        Metrics::instance().increment("sp_quality_evidence_invalid_total");
    }
    return strError;
}

// ---- 合并投影复算（问题区间合并契约，见 worker/qc/issue_merge.py） ----
namespace {
// 合并间隔上限：微秒。与 Worker 默认值一致，决定"相邻"。
constexpr int64_t kMergedMaxGapUs = 1'000'000;
// 参与分组的问题字段，顺序与 Worker 的 k_group_fields 一致。
//
// - `must_handle` / `training_impact` / `hard_reject` / `acceptable_limitation` 必须在键内，
//   否则跨这些取值的相邻窗口会被合成一条，投影只能留一个取值，等于隐藏硬拒绝或吞掉阻断。
// - `measure` / `threshold` / `unknown_facts` 虽是结构化事实，但一条投影只有一套，并入
//   不同测量值会让审核看到 A 的数值配 B 的证据；它们不参与分组，逐字段比较兜底。
constexpr const char *kMergedGroupFields[] = {"rule", "stream", "event_id", "severity",
                                              "category", "hard_reject", "must_handle",
                                              "training_impact", "acceptable_limitation"};
// Worker `_group_key` 把缺失与显式 null 归一空串的文本字段；其余字段保留三态。
//
// - `event_id` 故意不在其中：缺失/null 与空串在 Worker 属不同组。
// - 其余字段（含布尔）不做规范化，缺失、null 与 false 都是不同组。
constexpr const char *kMergedEmptyTextFields[] = {"rule", "severity", "category", "stream"};
// 人类可读与结构化定位字段：投影沿用模板成员的取值，因此内联项必须与期望逐字段相等。
//
// - 覆盖 measure/threshold/unknown_facts：它们决定“数值是否超标”“还有哪些未知”，
//   被改写等于让审核看到不属于该证据的测量值或缺失事实。
// - reason 与 s_events 可能是数字，按 JSON 文本比较，避免 1 与 1.0 被误判为不同。
constexpr const char *kMergedExactTextFields[] = {"reason", "s_events"};
constexpr const char *kMergedExactValueFields[] = {
    "event_type",      "jump_to_us",          "arm",
    "camera",          "measure",             "threshold",
    "unknown_facts",   "pending_confirmation", "attribution",
    "evidence_ids",    "merged_count",        "window_us",
};
// 组内一个成员：原序号 + 窗口 + 规范化分组键。
//
// 原序号是问题在原始明细里的位置，决定输出位置、证据并集顺序与 issue_id 的尾部序号。
struct MergedMember {
    uint64_t m_u64Index = 0;
    int64_t m_i64Start = 0;
    int64_t m_i64End = 0;
    std::string m_strGroupKey;
};
// 按 Python 语义取整浮点秒值：银行家舍入（半到偶数）并拒绝越界。
//
// - Worker 用 `int(round(float(v)))`，Python 3 的 round 是半到偶数；C 的 llround 是
//   半远离零，`.5` 上差 1 微秒会让服务端复算出的分组长与 Worker 不同，合法报告被拒。
// - 用 floor 与余数判断而非 `std::nearbyint`：取整模式随进程环境变化，apply 结果
//   必须在任何节点上相同。
// - 返回值可能超出 int64 可表示范围，调用方按范围校验后再转换。
double mergedRoundHalfEven(double dValue) {
    if (!std::isfinite(dValue)) return dValue;
    const double dFloor = std::floor(dValue);
    const double dRemainder = dValue - dFloor;
    if (dRemainder < 0.5) return dFloor;
    if (dRemainder > 0.5) return dFloor + 1.0;
    // 恰好一半：取偶。floor 已到 2^53 以上时加 1 不再改变值，结果满足偶数规则。
    return std::fmod(dFloor, 2.0) == 0.0 ? dFloor : dFloor + 1.0;
}
// 一个窗口端点：JSON 标量按 Worker `_normalize_window` 口径取整；不合法返回 nullopt。
//
// - 布尔、字符串、null 与对象都被 Worker 判为不合法窗口，不参与合并。
// - 整数直接取值；超出 int64 的整数区间在服务端不合并，避免与 Worker 的大整数比较分叉。
std::optional<int64_t> mergedWindowValue(const Json &jsValue) {
    constexpr int64_t kInt64Max = std::numeric_limits<int64_t>::max();
    if (jsValue.is_number_unsigned()) {
        const uint64_t u64Value = jsValue.get<uint64_t>();
        if (u64Value > static_cast<uint64_t>(kInt64Max)) return std::nullopt;
        return static_cast<int64_t>(u64Value);
    }
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value < 0) return std::nullopt;
        return i64Value;
    }
    if (!jsValue.is_number_float()) return std::nullopt;
    const double dValue = jsValue.get<double>();
    if (!std::isfinite(dValue) || dValue < 0.0) return std::nullopt;
    const double dRounded = mergedRoundHalfEven(dValue);
    // 减去方向必须与加法一致：dRounded 已是整数，2^63 刚好越界。
    if (dRounded >= 9223372036854775808.0) return std::nullopt;
    const int64_t i64Rounded = static_cast<int64_t>(dRounded);
    if (i64Rounded < 0) return std::nullopt;
    return i64Rounded;
}
// 合法窗口：两个端点都按 Worker 口径可取值且起不大于止；否则不参与合并。
bool mergedWindow(const Json &jsIssue, int64_t &i64Start, int64_t &i64End) {
    if (!jsIssue.is_object()) return false;
    const auto iterWindow = jsIssue.find("window_us");
    if (iterWindow == jsIssue.end() || !iterWindow->is_array() || iterWindow->size() != 2)
        return false;
    const std::optional<int64_t> optStart = mergedWindowValue((*iterWindow)[0]);
    const std::optional<int64_t> optEnd = mergedWindowValue((*iterWindow)[1]);
    if (!optStart.has_value() || !optEnd.has_value() || *optEnd < *optStart) return false;
    i64Start = *optStart;
    i64End = *optEnd;
    return true;
}
// 文本取值：null 记空串，标量按 JSON 文本；对象/数组返回 nullopt（由调用方拒绝）。
std::optional<std::string> mergedTextValue(const Json &jsValue) {
    if (jsValue.is_null()) return std::string();
    if (jsValue.is_string()) return jsValue.get<std::string>();
    if (jsValue.is_number_unsigned()) return std::to_string(jsValue.get<uint64_t>());
    if (jsValue.is_number_integer()) return std::to_string(jsValue.get<int64_t>());
    if (jsValue.is_number_float()) return dumpJson(jsValue);
    return std::nullopt;
}
// 该字段是否属于“缺失与 null 都归一为空串”的文本字段（Worker `_group_key` 口径）。
bool isMergedEmptyTextField(const char *szField) {
    for (const char *szName : kMergedEmptyTextFields)
        if (std::string_view(szName) == std::string_view(szField)) return true;
    return false;
}
// 分组键：结构化键（JSON 数组 + 类型前缀），避免分隔符拼接造成的跨字段碰撞。
//
// 旧实现用 `|` 连接字段文本，`rule="a|b"` 与 `rule="a"`+`severity="b"` 得到同一键，
// 两个不同规则的问题被并进一条投影，审核只看到其中一条事实。
// - 取值域由 validateMmReport 先行限定：文本字段只接受字符串，三个安全标记只接受布尔，
//   training_impact 只接受 none/blocks；越域即整份报告拒收，不落到这里做临时兼容。
// - rule/severity/category/stream 缺失与 null 归空串（记 `S`），与显式空串同组。
// - event_id 保留三态：缺失/null 记 `Z`，空串记 `S`，二者不同组。
// - 布尔记 `B1`/`B0`；数字按紧凑 JSON 记 `N…`，与同文本的字符串 `S…` 绝不相等，
//   因为 Worker 按原值分组，把 1 与 "1" 并组会改变投影事实。
// @return nullopt 表示该问题的分组字段取值不在上述域内（正常报告到不了这里）。
std::optional<std::string> mergedGroupKey(const Json &jsIssue) {
    Json jsParts = Json::array();
    for (const char *szField : kMergedGroupFields) {
        const auto iterField = jsIssue.find(szField);
        if (iterField == jsIssue.end() || iterField->is_null()) {
            const bool bEmptyText = isMergedEmptyTextField(szField);
            jsParts.push_back(bEmptyText ? std::string("S") : std::string("Z"));
            continue;
        }
        const Json &jsValue = *iterField;
        if (jsValue.is_boolean()) {
            jsParts.push_back(jsValue.get<bool>() ? "B1" : "B0");
            continue;
        }
        if (jsValue.is_string()) {
            jsParts.push_back("S" + jsValue.get<std::string>());
            continue;
        }
        // 数字、对象、数组按紧凑 JSON 原样进键：数字 1 与字符串 "1" 分属不同键，
        // 不把数值文本化成 S 前缀（那会让 1 与 "1" 同组，而 Worker 按原值分组）。
        if (jsValue.is_number()) {
            jsParts.push_back("N" + dumpJson(jsValue));
            continue;
        }
        return std::nullopt;
    }
    return dumpJson(jsParts);
}
// 组内期望投影：模板取时间排序首成员，窗口取 [最小起, 最大止]，证据按原序号并集。
Json mergedProjection(const std::vector<MergedMember> &vRun, const Json &jsDetails) {
    const Json &jsTemplate = jsDetails[static_cast<size_t>(vRun.front().m_u64Index)];
    Json jsOut = jsTemplate;
    int64_t i64MaxEnd = vRun.front().m_i64End;
    int64_t i64MinStart = vRun.front().m_i64Start;
    for (const MergedMember &member : vRun) {
        i64MaxEnd = std::max(i64MaxEnd, member.m_i64End);
        i64MinStart = std::min(i64MinStart, member.m_i64Start);
    }
    jsOut["window_us"] = Json::array({i64MinStart, i64MaxEnd});
    jsOut["merged_count"] = vRun.size();
    // reason 取模板成员的原文并追加计数：Worker 用 `str(x or "")`，缺失与 null 视为空串。
    const auto optReason = jsTemplate.contains("reason")
                               ? mergedTextValue(jsTemplate["reason"])
                               : std::optional<std::string>(std::string());
    const std::string strReason = optReason.has_value() ? *optReason : std::string();
    jsOut["reason"] = strReason + "（共 " + std::to_string(vRun.size()) + " 处）";
    // evidence_ids 取组内按原始序号顺序的稳定并集；全组都没有键时不写该键。
    // 旧实现按时间序取并集：同一组换输入顺序得到不同证据顺序，复算结果不稳定。
    std::vector<uint64_t> vOrdered;
    for (const MergedMember &member : vRun) vOrdered.push_back(member.m_u64Index);
    std::sort(vOrdered.begin(), vOrdered.end());
    Json jsEvidence = Json::array();
    bool bAnyEvidence = false;
    std::set<std::string> setSeen;
    for (const uint64_t u64Index : vOrdered) {
        const auto iterIds = jsDetails[static_cast<size_t>(u64Index)].find("evidence_ids");
        if (iterIds == jsDetails[static_cast<size_t>(u64Index)].end() || !iterIds->is_array())
            continue;
        bAnyEvidence = true;
        for (const Json &jsId : *iterIds) {
            const auto optId = mergedTextValue(jsId);
            if (!optId.has_value() || jsId.is_null()) continue;
            if (setSeen.insert(*optId).second) jsEvidence.push_back(*optId);
        }
    }
    if (bAnyEvidence) jsOut["evidence_ids"] = jsEvidence;
    return jsOut;
}
// 内联项与期望投影的逐字段比较；返回空串表示一致。
//
// 旧实现只比对分组键与四个派生字段，模板成员沿用的 measure/threshold/unknown_facts/
// event_type/arm 等可被随意改写而不被发现：审核看到的测量值或失败事实会脱离原始明细。
// - 分组字段与定位/测量字段都按 JSON 值比较（对象键顺序无关）；缺键与显式 null 不等。
// - `reason`、`s_events` 可为数字，用文本取值比较，避免 1 与 1.0 被误判为不同。
// - 其余未知键由调用方再比较键集合，投影既不能私藏字段也不能丢字段。
std::string mergedProjectionDiff(const Json &jsReported, const Json &jsWanted) {
    for (const char *szField : kMergedGroupFields) {
        if (jsReported.value(szField, Json()) != jsWanted.value(szField, Json()))
            return std::string("的 ") + szField + " 与原始明细不一致";
    }
    for (const char *szField : kMergedExactTextFields) {
        const auto iterReported = jsReported.find(szField);
        const auto iterWanted = jsWanted.find(szField);
        const std::optional<std::string> optReported =
            iterReported == jsReported.end() ? std::nullopt : mergedTextValue(*iterReported);
        const std::optional<std::string> optWanted =
            iterWanted == jsWanted.end() ? std::nullopt : mergedTextValue(*iterWanted);
        const bool bSame = optReported.has_value() == optWanted.has_value() &&
                           (!optReported.has_value() || *optReported == *optWanted);
        if (!bSame) return std::string("的 ") + szField + " 与原始明细不一致";
    }
    for (const char *szField : kMergedExactValueFields) {
        if (jsReported.value(szField, Json()) != jsWanted.value(szField, Json()))
            return std::string("的 ") + szField + " 与原始明细不一致";
    }
    return {};
}
}  // namespace

MmMergedCoverage validateMergedIssueProjection(const Json &jsReport, const Json &jsDetails) {
    MmMergedCoverage coverage;
    const auto fnFail = [&](const std::string &strError) {
        coverage.m_strError = strError;
        return coverage;
    };
    if (!jsReport.is_object()) return fnFail("质检报告必须是对象");
    if (jsReport.value("issues_merged", Json()) != Json(true))
        return fnFail("合并校验只能用于 issues_merged=true 的报告");
    const Json jsInline = jsReport.value("issues", Json());
    if (!jsInline.is_array() || jsInline.empty())
        return fnFail("合并报告必须保留非空的内联审核项");
    if (!jsDetails.is_array()) return fnFail("合并报告的原始明细必须是数组");
    // 原始明细不得自报合并：明细是未合并的单条事实，出现 merged_count 即来源不明。
    for (size_t nIndex = 0; nIndex < jsDetails.size(); ++nIndex) {
        const Json &jsDetail = jsDetails[nIndex];
        if (!jsDetail.is_object())
            return fnFail("原始明细第 " + std::to_string(nIndex) + " 项不是对象");
        if (jsDetail.contains("merged_count"))
            return fnFail("原始明细不能携带 merged_count（第 " + std::to_string(nIndex) + " 项）");
    }
    // 分组：合法窗口的问题进入分组，非法/缺窗口的问题不合并。
    std::map<std::string, std::vector<MergedMember>> mapGroups;
    for (size_t nIndex = 0; nIndex < jsDetails.size(); ++nIndex) {
        const Json &jsDetail = jsDetails[nIndex];
        int64_t i64Start = 0;
        int64_t i64End = 0;
        if (!mergedWindow(jsDetail, i64Start, i64End)) continue;
        MergedMember member;
        member.m_u64Index = nIndex;
        member.m_i64Start = i64Start;
        member.m_i64End = i64End;
        const std::optional<std::string> optKey = mergedGroupKey(jsDetail);
        // 越域取值已在 validateMmReport 阶段整份拒收；能到这里说明是空窗口等正常情形。
        // 仍保留兜底：拿不到合法键就不参与合并，绝不与别的组拼在一起。
        if (!optKey.has_value()) continue;
        member.m_strGroupKey = *optKey;
        mapGroups[member.m_strGroupKey].push_back(member);
    }
    // 期望投影：每组按 (起, 止, 原序) 排序后用 running max end 切分；输出占组内原序最小位置。
    std::map<uint64_t, Json> mapExpected;
    std::set<uint64_t> setAbsorbed;
    for (auto &[strKey, vMembers] : mapGroups) {
        std::sort(vMembers.begin(), vMembers.end(),
                  [](const MergedMember &left, const MergedMember &right) {
                      if (left.m_i64Start != right.m_i64Start)
                          return left.m_i64Start < right.m_i64Start;
                      if (left.m_i64End != right.m_i64End) return left.m_i64End < right.m_i64End;
                      return left.m_u64Index < right.m_u64Index;
                  });
        // 用已见最大 end 判连通，不与上一个成员比较：长窗口包含后续短窗口时，
        // 只比上一个成员会把本应一组的窗口拆开，复算出比 Worker 更多的审核项。
        std::vector<std::vector<MergedMember>> vRuns;
        int64_t i64RunMaxEnd = 0;
        for (const MergedMember &member : vMembers) {
            if (vRuns.empty() || member.m_i64Start - i64RunMaxEnd > kMergedMaxGapUs) {
                vRuns.push_back({member});
                i64RunMaxEnd = member.m_i64End;
                continue;
            }
            vRuns.back().push_back(member);
            i64RunMaxEnd = std::max(i64RunMaxEnd, member.m_i64End);
        }
        for (const std::vector<MergedMember> &vRun : vRuns) {
            if (vRun.size() < 2) continue;
            ++coverage.m_u64GroupCount;
            coverage.m_u64MergedMemberCount += vRun.size();
            uint64_t u64Anchor = vRun.front().m_u64Index;
            for (const MergedMember &member : vRun)
                u64Anchor = std::min(u64Anchor, member.m_u64Index);
            mapExpected.emplace(u64Anchor, mergedProjection(vRun, jsDetails));
            for (const MergedMember &member : vRun)
                if (member.m_u64Index != u64Anchor) setAbsorbed.insert(member.m_u64Index);
        }
    }
    // 期望内联序列：按原始序号遍历明细，被吸收项跳过，锚点输出投影，其余原样输出。
    Json jsExpected = Json::array();
    for (size_t nIndex = 0; nIndex < jsDetails.size(); ++nIndex) {
        if (setAbsorbed.contains(nIndex)) continue;
        const auto iterExpected = mapExpected.find(nIndex);
        jsExpected.push_back(iterExpected == mapExpected.end() ? jsDetails[nIndex]
                                                               : iterExpected->second);
    }
    coverage.m_u64ProjectionCount = jsExpected.size();
    if (jsExpected.size() != jsInline.size())
        return fnFail("合并投影条数与明细不一致：明细可合并为 " +
                      std::to_string(jsExpected.size()) + " 条，报告内联 " +
                      std::to_string(jsInline.size()) + " 条");
    // 逐位比对：位置与内容都必须相等，重排会让审核 ID 指向别的问题。
    for (size_t nIndex = 0; nIndex < jsInline.size(); ++nIndex) {
        const Json &jsReported = jsInline[nIndex];
        const Json &jsWanted = jsExpected[nIndex];
        const std::string strWhere = "内联审核项第 " + std::to_string(nIndex) + " 项";
        if (!jsReported.is_object()) return fnFail(strWhere + "不是对象");
        if (jsReported.contains("merged_count")) {
            const std::optional<uint64_t> optCount =
                canonicalUintValue(jsReported["merged_count"]);
            if (!optCount.has_value() || *optCount < 2)
                return fnFail(strWhere + "的 merged_count 必须是大于等于 2 的整数");
        }
        // 三个标记由报告顶层给出，内联项逐条重复会让明细与投影在同一处自相矛盾。
        for (const char *szField : {"issues_merged", "issues_ref"}) {
            if (jsReported.contains(szField))
                return fnFail(strWhere + "不能携带 " + szField);
        }
        // 锚点（合并投影）与明细逐字段全等比较；未合并项要求与原明细完全相等，
        // 这样任何私藏字段都会改变审核事实。唯一豁免是服务器在下发时补写的
        // issue_id：它由报告摘要与下标生成，不在原始明细里。
        Json jsStripped = jsReported;
        jsStripped.erase("issue_id");
        const std::string strDiff = mergedProjectionDiff(jsStripped, jsWanted);
        if (!strDiff.empty()) return fnFail(strWhere + strDiff);
        if (jsStripped != jsWanted) {
            // 字段集合与逐字段比较之外的差异（键顺序无关，但未知键必须点名）。
            for (auto iterReported = jsStripped.begin(); iterReported != jsStripped.end();
                 ++iterReported) {
                if (jsWanted.contains(iterReported.key())) continue;
                return fnFail(strWhere + "多出字段 " + iterReported.key());
            }
            for (auto iterWanted = jsWanted.begin(); iterWanted != jsWanted.end();
                 ++iterWanted) {
                if (jsStripped.contains(iterWanted.key())) continue;
                return fnFail(strWhere + "缺少字段 " + iterWanted.key());
            }
        }
    }
    return coverage;
}

MmIssueDigest summarizeMmIssues(const Json &jsIssues) {
    MmIssueDigest digest;
    if (!jsIssues.is_array()) {
        digest.m_strError = "质检报告 issues 不是数组";
        return digest;
    }
    std::map<std::string, uint64_t> mapByRule;
    std::vector<std::string> vSortedIds;
    uint64_t u64MustHandleCount = 0;
    for (const Json &jsIssue : jsIssues) {
        if (!jsIssue.is_object()) continue;
        const std::string strRule = textField(jsIssue, "rule");
        ++mapByRule[strRule];
        const std::string strIssueId = textField(jsIssue, "issue_id");
        vSortedIds.push_back(strIssueId);
        // 缺省视为需处理：只有显式 must_handle=false 的问题可以批量处置。
        if (jsIssue.value("must_handle", true) == false) continue;
        ++u64MustHandleCount;
        digest.m_jsMustHandleIds.push_back(strIssueId);
        if (digest.m_jsMustHandleIssues.size() < 200)
            digest.m_jsMustHandleIssues.push_back(jsIssue);
    }
    digest.m_u64MustHandleCount = u64MustHandleCount;
    if (u64MustHandleCount > 5000) {
        digest.m_bExceedsReviewLimit = true;
        digest.m_strError = "需人工处理的问题超过 5000 条，不能安全审核";
        return digest;
    }
    std::sort(vSortedIds.begin(), vSortedIds.end());
    Json jsSortedIds = Json::array();
    for (const std::string &strId : vSortedIds) jsSortedIds.push_back(strId);
    Json jsByRule = Json::object();
    for (const auto &[strRule, u64Count] : mapByRule) jsByRule[strRule] = u64Count;
    digest.m_jsSummary = {{"count", jsIssues.size()},
                          {"must_handle_count", u64MustHandleCount},
                          {"by_rule", jsByRule},
                          {"id_digest", sha256Hex(dumpJson(jsSortedIds))}};
    digest.m_bTruncated = digest.m_jsMustHandleIssues.size() < u64MustHandleCount;
    return digest;
}

std::string validateEventConfirmations(const Json &jsInput,
                                       const EventConfirmationExpectation &expect) {
    // 缺省视为空确认；只有显式提供非数组才拒绝。
    Json jsConfirmations = Json::array();
    if (jsInput.contains("event_confirmations")) {
        jsConfirmations = jsInput["event_confirmations"];
        if (!jsConfirmations.is_array()) return "event_confirmations 必须是数组";
    }
    std::string strEmptyBasis;
    if (jsInput.contains("empty_event_basis") && !jsInput["empty_event_basis"].is_null()) {
        if (!jsInput["empty_event_basis"].is_string()) return "empty_event_basis 必须是字符串";
        strEmptyBasis = jsInput["empty_event_basis"].get<std::string>();
        if (strEmptyBasis.size() > 4096) return "empty_event_basis 超过 4096 字节";
    }
    const bool bSubmittedEmpty = expect.m_bEventSetKnown && expect.m_setEventIds.empty();
    if (bSubmittedEmpty && expect.m_bRequireCoverage) {
        if (!jsConfirmations.empty()) return "已提交事件集为空，event_confirmations 必须为空";
        if (strEmptyBasis.empty()) return "已提交事件集为空，必须填写 empty_event_basis";
    }
    std::set<std::string> setSeen;
    for (size_t nIndex = 0; nIndex < jsConfirmations.size(); ++nIndex) {
        const Json &jsItem = jsConfirmations[nIndex];
        const std::string strWhere = "event_confirmations 第 " + std::to_string(nIndex) + " 项";
        if (!jsItem.is_object()) return strWhere + "必须是对象";
        const std::string strEventId = textField(jsItem, "event_id");
        if (strEventId.empty()) return strWhere + "缺少 event_id";
        if (expect.m_bEventSetKnown && !expect.m_setEventIds.contains(strEventId))
            return strWhere + "的 event_id 不在已提交事件集内：" + strEventId;
        if (!setSeen.insert(strEventId).second)
            return strWhere + "的 event_id 重复：" + strEventId;
        const auto fnEnumError = [&](const char *szField,
                                     std::initializer_list<const char *> vAllowed) -> std::string {
            const std::string strValue = textField(jsItem, szField);
            for (const char *szAllowed : vAllowed)
                if (strValue == szAllowed) return {};
            return strWhere + "的 " + szField + " 取值非法";
        };
        if (const std::string strError =
                fnEnumError("semantic_status", {"confirmed", "rejected", "unsure"});
            !strError.empty())
            return strError;
        if (const std::string strError =
                fnEnumError("start_status", {"confirmed", "rejected", "unknown"});
            !strError.empty())
            return strError;
        if (const std::string strError =
                fnEnumError("end_status", {"confirmed", "rejected", "unknown"});
            !strError.empty())
            return strError;
        if (const std::string strError = fnEnumError(
                "arm_status", {"confirmed", "rejected", "not_applicable", "unknown"});
            !strError.empty())
            return strError;
        // ACCEPT 只能确认已对齐的语义；否定/存疑必须走对应的人工动作（§8.1）。
        // 旧解释版本（v1）的命令按旧语义重放，不执行本条。
        if (expect.m_bRequireCoverage && expect.m_bStrictAcceptSemantics) {
            const std::string strSemantic = textField(jsItem, "semantic_status");
            if (strSemantic == "rejected")
                return strWhere + "的语义被拒绝，只能走退回修改（RETURN_FOR_EDIT）";
            if (strSemantic == "unsure")
                return strWhere + "的语义存疑，只能走待进一步确认（ESCALATE）";
            if (strSemantic != "confirmed")
                return strWhere + "在 ACCEPT 下必须确认语义（confirmed）";
            for (const char *szField : {"start_status", "end_status"})
                if (textField(jsItem, szField) == "rejected")
                    return strWhere + "的 " + szField + " 被拒绝，只能走退回修改（RETURN_FOR_EDIT）";
            if (textField(jsItem, "arm_status") == "rejected")
                return strWhere + "的 arm_status 被拒绝，只能走退回修改（RETURN_FOR_EDIT）";
        }
        if (textField(jsItem, "reason").empty()) return strWhere + "缺少 reason";
        const Json jsEvidenceIds = jsItem.value("evidence_ids", Json());
        if (!jsEvidenceIds.is_array()) return strWhere + "的 evidence_ids 必须是数组";
        for (const Json &jsId : jsEvidenceIds) {
            std::string strId;
            if (!canonicalText(jsId, strId))
                return strWhere + "的 evidence_ids 元素必须是非空字符串";
            // 证据集不可得（旧报告/旧流转）时只校验结构，不伪造引用闭包。
            if (expect.m_bEvidenceSetKnown && !expect.m_setEvidenceIds.contains(strId))
                return strWhere + "的 evidence_ids 不在当前报告证据索引内：" + strId;
        }
    }
    if (expect.m_bRequireCoverage && expect.m_bEventSetKnown && !expect.m_setEventIds.empty() &&
        setSeen.size() != expect.m_setEventIds.size())
        return "event_confirmations 必须逐条覆盖当前报告的全部事件";
    return {};
}

std::string labelDefinitionsDigest(const Json &jsLabels) {
    Json jsDefinitions = Json::array();
    if (jsLabels.is_array()) {
        for (const Json &jsLabel : jsLabels) {
            if (!jsLabel.is_object()) continue;
            const std::string strLabelId = textField(jsLabel, "label_id");
            if (strLabelId.empty()) continue;
            Json jsItem = {{"label_id", strLabelId}};
            for (const char *szField : {"name", "event_kind", "start_definition",
                                        "end_definition", "arm_requirement"}) {
                const Json &jsValue = jsLabel.value(szField, Json());
                jsItem[szField] = jsValue.is_string() ? jsValue : Json("");
            }
            // allowed_arms 是集合语义：排序后参与摘要，字段顺序与输入顺序不影响结果。
            std::vector<std::string> vAllowed;
            for (const Json &jsArm : jsLabel.value("allowed_arms", Json::array())) {
                std::string strArm;
                if (canonicalText(jsArm, strArm)) vAllowed.push_back(strArm);
            }
            std::sort(vAllowed.begin(), vAllowed.end());
            Json jsAllowed = Json::array();
            for (const std::string &strArm : vAllowed) jsAllowed.push_back(strArm);
            jsItem["allowed_arms"] = jsAllowed;
            jsDefinitions.push_back(jsItem);
        }
    }
    std::sort(jsDefinitions.begin(), jsDefinitions.end(), [](const Json &jsA, const Json &jsB) {
        return jsA.value("label_id", "") < jsB.value("label_id", "");
    });
    return sha256Hex(canonicalJson(jsDefinitions));
}

namespace {
// issues_ref 的清单文件引用检查：与证据/候选同一口径（安全路径、清单条目、摘要、大小、
// 提交状态，必要时按调用方上限读正文复核）。
std::string issuesRefFileError(const MmEvidenceExpectation &expect,
                               const MmEvidenceBlobReader &fnReadBlob, const Json &jsItem,
                               const std::string &strWhere, const std::string &strRequiredPrefix,
                               bool bReadContent, std::string &strBytesOut) {
    std::string strPath;
    if (!canonicalText(jsItem.value("path", Json()), strPath)) return strWhere + "缺少 path";
    const std::string strPathError = qcPathError(strPath);
    if (!strPathError.empty()) return strWhere + "的 path 非法：" + strPathError;
    if (!strRequiredPrefix.empty() && !strPath.starts_with(strRequiredPrefix))
        return strWhere + "的 path 不在 " + strRequiredPrefix + " 下";
    const auto iterEntry = expect.m_mapEntries.find(strPath);
    if (iterEntry == expect.m_mapEntries.end())
        return strWhere + "的 path 不在质检版本清单内：" + strPath;
    const QcManifestEntry &entry = iterEntry->second;
    if (entry.m_strBlobId.empty() || entry.m_strSha256.empty())
        return strWhere + "引用的清单条目缺少 Blob 元数据";
    if (!entry.m_bCommitted) return strWhere + "引用的 Blob 未提交";
    std::string strSha;
    if (!canonicalText(jsItem.value("sha256", Json()), strSha)) return strWhere + "缺少 sha256";
    if (strSha != entry.m_strSha256) return strWhere + "的 sha256 与清单条目不符";
    const std::optional<uint64_t> optSize = canonicalUintValue(jsItem.value("size", Json()));
    if (!optSize.has_value()) return strWhere + "缺少 size";
    if (*optSize != entry.m_u64Size) return strWhere + "的 size 与清单条目不符";
    if (!bReadContent) return {};
    strBytesOut.clear();
    if (!fnReadBlob(entry.m_strBlobId, strBytesOut))
        return strWhere + "的文件不可读或超过 4MiB";
    if (sha256Hex(strBytesOut) != strSha) return strWhere + "的文件摘要与声明不符";
    return {};
}
// 索引所在目录（含结尾 '/'）；无目录时返回空串。
std::string issuesRefDir(const std::string &strPath) {
    const size_t nSlash = strPath.rfind('/');
    return nSlash == std::string::npos ? std::string() : strPath.substr(0, nSlash + 1);
}
}  // namespace

MmIssuesChunks loadChunkedIssues(const Json &jsReport, const MmEvidenceExpectation &expect,
                                 const MmEvidenceBlobReader &fnReadBlob) {
    MmIssuesChunks chunks;
    const auto fnFail = [&](const std::string &strError) {
        chunks.m_strError = strError;
        return chunks;
    };
    if (!jsReport.is_object() || !jsReport.contains("issues_ref"))
        return fnFail("质检报告缺少 issues_ref");
    // 合并报告：内联 issues 是合并后的区间问题，issues_ref 是原始明细，两者可同时存在。
    const Json jsMergedFlag = jsReport.value("issues_merged", Json(false));
    if (!jsMergedFlag.is_boolean()) return fnFail("issues_merged 必须是布尔值");
    const bool bIssuesMerged = jsMergedFlag.get<bool>();
    const Json jsInline = jsReport.value("issues", Json());
    if (!jsInline.is_array()) return fnFail("issues_ref 报告必须保留 issues 数组");
    if (!jsInline.empty() && !bIssuesMerged)
        return fnFail("issues_ref 与内联 issues 互斥");
    const Json jsRef = jsReport.value("issues_ref", Json());
    if (!jsRef.is_object() || jsRef.empty()) return fnFail("issues_ref 必须是对象");
    std::string strIndexBytes;
    if (const std::string strError = issuesRefFileError(expect, fnReadBlob, jsRef, "issues_ref",
                                                        std::string(), true, strIndexBytes);
        !strError.empty())
        return fnFail(strError);
    const std::optional<uint64_t> optRefCount =
        canonicalUintValue(jsRef.value("count", Json()));
    if (!optRefCount.has_value()) return fnFail("issues_ref.count 缺失或非法");
    Json jsIndex;
    try {
        jsIndex = parseJsonStrict(strIndexBytes, "issues index");
    } catch (const std::exception &) {
        return fnFail("issues index 不是合法 JSON");
    }
    if (!jsIndex.is_object()) return fnFail("issues index 必须是对象");
    if (jsIndex.value("schema_version", uint64_t{0}) != 1)
        return fnFail("issues index.schema_version 必须是 1");
    const std::optional<uint64_t> optIndexEpisode =
        canonicalUintValue(jsIndex.value("episode_index", Json()));
    if (!optIndexEpisode.has_value() ||
        (!expect.m_strEpisodeIndex.empty() &&
         std::to_string(*optIndexEpisode) != expect.m_strEpisodeIndex))
        return fnFail("issues index.episode_index 与目标集不符");
    const std::optional<uint64_t> optIndexCount =
        canonicalUintValue(jsIndex.value("count", Json()));
    if (!optIndexCount.has_value() || *optIndexCount != *optRefCount)
        return fnFail("issues_ref.count 与索引 count 不符");
    const Json jsParts = jsIndex.value("parts", Json());
    if (!jsParts.is_array()) return fnFail("issues index.parts 必须是数组");
    // 分片必须与索引同目录：以索引目录为路径前缀。
    const std::string strRequiredPrefix = issuesRefDir(jsRef.value("path", std::string()));
    uint64_t u64PartCount = 0;
    uint64_t u64TotalBytes = canonicalUintValue(jsRef.value("size", Json())).value_or(0);
    if (u64TotalBytes > (16ULL << 20)) return fnFail("问题分块合计超过 16MiB 上限");
    for (size_t nPart = 0; nPart < jsParts.size(); ++nPart) {
        const Json &jsPart = jsParts[nPart];
        const std::string strWhere = "issues index.parts 第 " + std::to_string(nPart) + " 项";
        if (!jsPart.is_object()) return fnFail(strWhere + "不是对象");
        const std::optional<uint64_t> optCount =
            canonicalUintValue(jsPart.value("count", Json()));
        if (!optCount.has_value() || *optCount == 0)
            return fnFail(strWhere + "的 count 必须是正整数");
        std::string strUnused;
        if (const std::string strError = issuesRefFileError(
                expect, fnReadBlob, jsPart, strWhere, strRequiredPrefix, false, strUnused);
            !strError.empty())
            return fnFail(strError);
        u64PartCount += *optCount;
        u64TotalBytes += canonicalUintValue(jsPart.value("size", Json())).value_or(0);
        if (u64TotalBytes > (16ULL << 20)) return fnFail("问题分块合计超过 16MiB 上限");
    }
    if (u64PartCount != *optIndexCount)
        return fnFail("issues parts 的 count 之和与索引 count 不符");
    // 报告的 issues_ref.parts 必须与索引一致（path/sha256/size/count 逐项相等）。
    const Json jsRefParts = jsRef.value("parts", Json());
    if (!jsRefParts.is_array()) return fnFail("issues_ref.parts 必须是数组");
    if (jsRefParts.size() != jsParts.size())
        return fnFail("issues_ref.parts 与索引 parts 数量不一致");
    for (size_t nPart = 0; nPart < jsRefParts.size(); ++nPart) {
        const Json &jsRefPart = jsRefParts[nPart];
        const Json &jsIndexPart = jsParts[nPart];
        if (!jsRefPart.is_object()) return fnFail("issues_ref.parts 的元素必须是对象");
        for (const char *szField : {"path", "sha256", "size", "count"}) {
            if (jsRefPart.value(szField, Json()) != jsIndexPart.value(szField, Json()))
                return fnFail(std::string("issues_ref.parts 与索引不一致：") + szField);
        }
    }
    // 读取全部分片并按顺序拼接；任一片不可读或结构不符即整体失败，不回退内联。
    Json jsIssues = Json::array();
    for (size_t nPart = 0; nPart < jsParts.size(); ++nPart) {
        const Json &jsPart = jsParts[nPart];
        const std::string strWhere = "issues index.parts 第 " + std::to_string(nPart) + " 项";
        std::string strBytes;
        if (const std::string strError = issuesRefFileError(
                expect, fnReadBlob, jsPart, strWhere, strRequiredPrefix, true, strBytes);
            !strError.empty())
            return fnFail(strError);
        Json jsBody;
        try {
            jsBody = parseJsonStrict(strBytes, "issues part");
        } catch (const std::exception &) {
            return fnFail(strWhere + "的正文不是合法 JSON");
        }
        if (!jsBody.is_object()) return fnFail(strWhere + "的正文必须是对象");
        if (jsBody.value("schema_version", uint64_t{0}) != 1)
            return fnFail(strWhere + "的 schema_version 必须是 1");
        const std::optional<uint64_t> optEpisode =
            canonicalUintValue(jsBody.value("episode_index", Json()));
        if (!optEpisode.has_value() ||
            (!expect.m_strEpisodeIndex.empty() &&
             std::to_string(*optEpisode) != expect.m_strEpisodeIndex))
            return fnFail(strWhere + "的 episode_index 与目标集不符");
        const Json jsPartIssues = jsBody.value("issues", Json());
        if (!jsPartIssues.is_array()) return fnFail(strWhere + "的 issues 必须是数组");
        const std::optional<uint64_t> optDeclared =
            canonicalUintValue(jsPart.value("count", Json()));
        if (!optDeclared.has_value() || jsPartIssues.size() != *optDeclared)
            return fnFail(strWhere + "的 issues 条数与声明 count 不符");
        for (const Json &jsIssue : jsPartIssues) jsIssues.push_back(jsIssue);
    }
    if (jsIssues.size() != *optIndexCount)
        return fnFail("问题分块拼接条数与索引 count 不符");
    chunks.m_jsIssues = std::move(jsIssues);
    chunks.m_jsRef = jsRef;
    chunks.m_bOk = true;
    return chunks;
}


std::string validateMmReport(const Json &jsReport, const MmReportExpectation &expect) {
    if (!jsReport.is_object()) return "质检报告必须是对象";
    // 任务没有冻结新版模式时无法判断配置与身份，schema=2 报告一律拒收。
    if (!expect.m_bQualityMode) return "任务未冻结新版质检模式，不能接收 schema=2 报告";
    if (expect.m_strSchemaVersion.empty()) return "任务缺少冻结的报告格式版本";
    if (expect.m_strSchemaVersion != "2") return "任务冻结的报告格式版本不是 2";

    const std::string strMode = jsReport.value("mode", std::string());
    if (strMode != kQualityModeAnnotatedMultimodalV1) return "质检报告模式不是 annotated_multimodal_v1";
    if (strMode != expect.m_strMode) return "质检报告模式与任务冻结值不符";

    // 1) identity：八个身份字段必须齐全，并按任务冻结值逐项相等。
    const Json jsIdentity = jsReport.value("identity", Json());
    if (!jsIdentity.is_object()) return "质检报告 identity 必须是对象";
    const auto fnIdentityError = [&](const char *szField, const std::string &strExpected,
                                     bool bInteger) -> std::string {
        const Json &jsValue = jsIdentity.value(szField, Json());
        std::string strActual;
        const bool bValid = bInteger ? canonicalUint(jsValue, strActual)
                                     : canonicalText(jsValue, strActual);
        if (!bValid) return std::string("质检报告 identity.") + szField + " 缺失或非法";
        if (!strExpected.empty() && strActual != strExpected)
            return std::string("质检报告 identity.") + szField + " 与任务不符";
        return {};
    };
    for (const auto &[szField, strExpected, bInteger] :
         std::initializer_list<std::tuple<const char *, const std::string *, bool>>{
             {"project_id", &expect.m_strProjectId, false},
             {"package_id", &expect.m_strPackageId, false},
             {"episode_index", &expect.m_strEpisodeIndex, true},
             {"submission_id", &expect.m_strSubmissionId, false},
             {"round", &expect.m_strRound, true},
             {"generation", &expect.m_strGeneration, true},
             {"attempt", &expect.m_strAttempt, true},
             {"task_id", &expect.m_strTaskId, false}}) {
        const std::string strError = fnIdentityError(szField, *strExpected, bInteger);
        if (!strError.empty()) return strError;
    }

    // 2) inputs：三组输入各自要有版本与摘要；可得期望值时逐项比较。
    const Json jsInputs = jsReport.value("inputs", Json());
    if (!jsInputs.is_object()) return "质检报告 inputs 必须是对象";
    for (const auto &[szGroup, strVersionExpected, strDigestExpected] :
         std::initializer_list<std::tuple<const char *, const std::string *, const std::string *>>{
             {"raw", &expect.m_strRawVersion, &expect.m_strRawDigest},
             {"derived", &expect.m_strDerivedVersion, &expect.m_strDerivedDigest},
             {"annotation", &expect.m_strAnnotationVersion, &expect.m_strAnnotationDigest}}) {
        const Json jsGroup = jsInputs.value(szGroup, Json());
        if (!jsGroup.is_object()) return std::string("质检报告 inputs.") + szGroup + " 必须是对象";
        std::string strVersion;
        std::string strDigest;
        if (!canonicalVersion(jsGroup.value("version", Json()), strVersion))
            return std::string("质检报告 inputs.") + szGroup + ".version 缺失或非法";
        if (!canonicalText(jsGroup.value("digest", Json()), strDigest))
            return std::string("质检报告 inputs.") + szGroup + ".digest 缺失或非法";
        if (!strVersionExpected->empty() && strVersion != *strVersionExpected)
            return std::string("质检报告 inputs.") + szGroup + ".version 与任务不符";
        if (!strDigestExpected->empty() && strDigest != *strDigestExpected)
            return std::string("质检报告 inputs.") + szGroup + ".digest 与任务不符";
    }

    // 3) configuration：模式与配置身份必须等于任务冻结值，规则与提取器版本在能力集内。
    const Json jsConfig = jsReport.value("configuration", Json());
    if (!jsConfig.is_object()) return "质检报告 configuration 必须是对象";
    const std::string strConfigMode = jsConfig.value("mode", std::string());
    if (strConfigMode != strMode) return "质检报告 configuration.mode 与报告模式不一致";
    for (const char *szField :
         {"config_id", "config_digest", "qc_rule_version", "extractor_version"}) {
        if (textField(jsConfig, szField).empty())
            return std::string("质检报告 configuration.") + szField + " 缺失或非法";
    }
    if (!expect.m_strConfigId.empty() && textField(jsConfig, "config_id") != expect.m_strConfigId)
        return "质检报告 configuration.config_id 与任务冻结值不符";
    if (!expect.m_strConfigDigest.empty() &&
        textField(jsConfig, "config_digest") != expect.m_strConfigDigest)
        return "质检报告 configuration.config_digest 与任务冻结值不符";
    // 任务能力要求是冻结的规则/提取器来源；集合为空表示任务未限制，不额外拒绝。
    if (!expect.m_setRuleVersions.empty() &&
        !expect.m_setRuleVersions.contains(textField(jsConfig, "qc_rule_version")))
        return "质检报告 configuration.qc_rule_version 不在任务能力要求内";
    if (!expect.m_setExtractorVersions.empty() &&
        !expect.m_setExtractorVersions.contains(textField(jsConfig, "extractor_version")))
        return "质检报告 configuration.extractor_version 不在任务能力要求内";
    // 配置契约版本同样由任务能力要求冻结：报告必须声明并落在支持集合内。
    if (!expect.m_setContractVersions.empty()) {
        const std::string strContractVersion =
            textField(jsConfig, "config_contract_version");
        if (strContractVersion.empty())
            return "质检报告 configuration.config_contract_version 缺失";
        if (!expect.m_setContractVersions.contains(strContractVersion))
            return "质检报告 configuration.config_contract_version 不在任务能力要求内";
    }

    // 4) execution：执行失败不能产出正式结论，整份报告拒收。
    const Json jsExecution = jsReport.value("execution", Json());
    if (!jsExecution.is_object()) return "质检报告 execution 必须是对象";
    if (jsExecution.value("status", std::string()) != "completed")
        return "质检报告 execution.status 不是 completed";

    // 5) coverage：逐项取值合法，并覆盖时间轴与冻结配置要求的逐路/逐规则检查。
    const Json jsCoverage = jsReport.value("coverage", Json());
    if (!jsCoverage.is_array() || jsCoverage.empty()) return "质检报告 coverage 必须是非空数组";
    bool bCamera = false;
    bool bArmLeft = false;
    bool bArmRight = false;
    bool bGripperLeft = false;
    bool bGripperRight = false;
    bool bTimeT01 = false;
    bool bTimeT02 = false;
    std::set<std::string> setCoverageKeys;
    std::set<std::string> setCameraRoles;
    for (size_t nIndex = 0; nIndex < jsCoverage.size(); ++nIndex) {
        const Json &jsItem = jsCoverage[nIndex];
        const std::string strWhere = "质检报告 coverage 第 " + std::to_string(nIndex) + " 项";
        if (!jsItem.is_object()) return strWhere + "不是对象";
        const std::string strStream = jsItem.value("stream", std::string());
        const std::string strRule = jsItem.value("rule", std::string());
        const std::string strExecution = jsItem.value("execution", std::string());
        if (strStream.empty() || strRule.empty()) return strWhere + "缺少 stream 或 rule";
        if (!mmExecutionValues().contains(strExecution)) return strWhere + "的 execution 取值非法";
        if (!mmResultValues().contains(jsItem.value("result", std::string())))
            return strWhere + "的 result 取值非法";
        // 必需检查出现 error/not_run 时整次执行失败（§7.1），不能改写成正式结论。
        if (strExecution == "error" || strExecution == "not_run")
            return strWhere + "的检查未完成（execution=" + strExecution + "）";
        setCoverageKeys.insert(strStream + "|" + strRule);
        if (strStream.starts_with("cameras/")) {
            bCamera = true;
            setCameraRoles.insert(strStream.substr(8));
        }
        if (strStream == "arm/left") bArmLeft = true;
        if (strStream == "arm/right") bArmRight = true;
        if (strStream == "gripper/left") bGripperLeft = true;
        if (strStream == "gripper/right") bGripperRight = true;
        if (strStream == "time_axis" && strRule == "MM-T01") bTimeT01 = true;
        if (strStream == "time_axis" && strRule == "MM-T02") bTimeT02 = true;
    }
    if (expect.m_bConfigCoverage) {
        // 契约 1：逐路/逐规则按冻结配置要求，缺失一路即整份报告无效。
        for (const auto &[strStream, strRule] : expect.m_mapRequiredCoverage)
            if (!setCoverageKeys.contains(strStream + "|" + strRule))
                return "质检报告 coverage 缺少必需检查：" + strStream + "（" + strRule + "）";
    } else {
        // 契约 0 / 无冻结正文：沿用旧最小要求（任一路相机 + 左右臂/夹爪项存在）。
        if (!bCamera) return "质检报告 coverage 缺少 cameras/* 相机覆盖项";
        // 机型缺该侧时也必须显式记 insufficient/not_applicable，不能用缺项代替。
        if (!bArmLeft || !bArmRight) return "质检报告 coverage 缺少 arm/left 或 arm/right 覆盖项";
        if (!bGripperLeft || !bGripperRight)
            return "质检报告 coverage 缺少 gripper/left 或 gripper/right 覆盖项";
    }
    if (!bTimeT01) return "质检报告 coverage 缺少 time_axis/MM-T01 覆盖项";
    if (!bTimeT02) return "质检报告 coverage 缺少 time_axis/MM-T02 覆盖项";

    // 6) issues：每项都是对象且三个定位字段非空；issue_id 由核验侧按报告摘要生成。
    const Json jsIssues = jsReport.value("issues", Json());
    if (!jsIssues.is_array()) return "质检报告 issues 必须是数组";
    for (size_t nIndex = 0; nIndex < jsIssues.size(); ++nIndex) {
        const Json &jsIssue = jsIssues[nIndex];
        const std::string strWhere = "质检报告 issues 第 " + std::to_string(nIndex) + " 项";
        if (!jsIssue.is_object()) return strWhere + "不是对象";
        for (const char *szField : {"rule", "severity", "reason"})
            if (textField(jsIssue, szField).empty())
                return strWhere + "缺少非空的 rule/severity/reason";
        // 结构化定位字段（schema=2）：非法即整份报告无效，不静默丢弃。
        if (textField(jsIssue, "stream").empty()) return strWhere + "缺少非空 stream";
        if (jsIssue.contains("camera")) {
            const std::string strCamera = textField(jsIssue, "camera");
            if (strCamera.empty()) return strWhere + "的 camera 必须是非空字符串";
            if (!setCameraRoles.contains(strCamera))
                return strWhere + "的 camera 不对应 cameras/<role>：" + strCamera;
        }
        if (jsIssue.contains("arm")) {
            const std::string strArm = textField(jsIssue, "arm");
            if (strArm != "left" && strArm != "right" && strArm != "both")
                return strWhere + "的 arm 只能是 left/right/both";
        }
        for (const char *szField : {"measure", "threshold"}) {
            if (!jsIssue.contains(szField)) continue;
            const Json &jsMetric = jsIssue[szField];
            if (!jsMetric.is_object()) return strWhere + "的 " + szField + " 必须是对象";
            if (textField(jsMetric, "unit").empty())
                return strWhere + "的 " + szField + ".unit 必须是非空字符串";
            if (jsMetric.contains("value") && !jsMetric["value"].is_null()) {
                if (jsMetric["value"].is_number()) {
                    if (!std::isfinite(jsMetric["value"].get<double>()))
                        return strWhere + "的 " + szField + ".value 必须是有限数";
                } else if (!jsMetric["value"].is_string()) {
                    return strWhere + "的 " + szField + ".value 必须是有限数或字符串";
                }
            }
        }
        if (jsIssue.contains("evidence_ids")) {
            const Json &jsEvidenceIds = jsIssue["evidence_ids"];
            if (!jsEvidenceIds.is_array()) return strWhere + " 的 evidence_ids 必须是数组";
            for (const Json &jsId : jsEvidenceIds)
                if (!jsId.is_string())
                    return strWhere + " 的 evidence_ids 元素必须是字符串";
        }
        if (jsIssue.contains("attribution")) {
            const std::string strAttribution = textField(jsIssue, "attribution");
            if (strAttribution != "raw" && strAttribution != "derived" &&
                strAttribution != "unknown")
                return strWhere + " 的 attribution 只能是 raw/derived/unknown";
        }
        // 合并分组的取值域：文本字段必须是字符串，三个安全标记必须是布尔，
        // training_impact 只能是 none/blocks。越域即整份报告无效——放行会让合并复算
        // 用“不参与合并”绕过类型不一致，投影也拿不到可比较的分组事实。
        for (const char *szField : {"rule", "severity", "category", "stream", "event_id"}) {
            if (!jsIssue.contains(szField) || jsIssue[szField].is_null()) continue;
            if (!jsIssue[szField].is_string())
                return strWhere + " 的 " + szField + " 必须是字符串";
        }
        for (const char *szField :
             {"hard_reject", "must_handle", "acceptable_limitation"}) {
            if (!jsIssue.contains(szField) || jsIssue[szField].is_null()) continue;
            if (!jsIssue[szField].is_boolean())
                return strWhere + " 的 " + szField + " 必须是布尔值";
        }
        if (jsIssue.contains("training_impact") && !jsIssue["training_impact"].is_null()) {
            const std::string strImpact = textField(jsIssue, "training_impact");
            if (strImpact != "none" && strImpact != "blocks")
                return strWhere + " 的 training_impact 只能是 none/blocks";
        }
    }

    // 7) evidence_index：只校验形状；清单闭包由 validateMmReportEvidence 核验。
    //    schema=2 只接受 path 引用：旧 blob_id 形态无法让客户端复核正文，直接无效。
    const Json jsEvidence = jsReport.value("evidence_index", Json());
    if (!jsEvidence.is_array()) return "质检报告 evidence_index 必须是数组";
    for (size_t nIndex = 0; nIndex < jsEvidence.size(); ++nIndex) {
        const Json &jsItem = jsEvidence[nIndex];
        const std::string strWhere = "质检报告 evidence_index 第 " + std::to_string(nIndex) + " 项";
        if (!jsItem.is_object()) return strWhere + "不是对象";
        if (textField(jsItem, "path").empty())
            return strWhere + "必须使用 path 引用（schema=2 不再接受 blob_id）";
    }
    // 训练阻断与限制是补充事实：允许缺省，出现时必须是对应类型的数组。
    if (jsReport.contains("training_blockers")) {
        const Json &jsBlockers = jsReport["training_blockers"];
        if (!jsBlockers.is_array()) return "质检报告 training_blockers 必须是数组";
        for (const Json &jsBlocker : jsBlockers)
            if (!jsBlocker.is_string()) return "质检报告 training_blockers 的元素必须是字符串";
    }
    if (jsReport.contains("limitations")) {
        const Json &jsLimitations = jsReport["limitations"];
        if (!jsLimitations.is_array()) return "质检报告 limitations 必须是数组";
        for (const Json &jsLimitation : jsLimitations)
            if (!jsLimitation.is_object()) return "质检报告 limitations 的元素必须是对象";
    }

    // 8) decision：QC_FAILED 不是正式结论；服务端按 §7.2 从问题与覆盖事实重新推导，
    // 报告声明与推导不一致即拒收，避免 Worker 结论被放大或缩小。
    const std::string strDecision = jsReport.value("decision", std::string());
    if (strDecision != "PASS" && strDecision != "REVIEW" && strDecision != "REJECT")
        return "质检报告结论非法（只接受 PASS/REVIEW/REJECT）";
    bool bHardReject = false;
    bool bMustHandle = false;
    for (const Json &jsIssue : jsIssues) {
        if (jsIssue.value("hard_reject", false)) bHardReject = true;
        if (jsIssue.value("must_handle", false)) bMustHandle = true;
    }
    bool bCoverageReview = false;
    for (const Json &jsItem : jsCoverage) {
        const std::string strExecution = jsItem.value("execution", std::string());
        if (strExecution == "not_applicable") continue;
        if (strExecution == "insufficient") bCoverageReview = true;
        const std::string strResult = jsItem.value("result", std::string());
        if (strResult == "finding" || strResult == "unknown") bCoverageReview = true;
    }
    const std::string strDerivedDecision =
        bHardReject ? "REJECT" : (bMustHandle || bCoverageReview) ? "REVIEW" : "PASS";
    if (strDecision != strDerivedDecision)
        return "报告结论与问题/覆盖事实不一致：按事实应为 " + strDerivedDecision;
    if (strDecision == "REJECT" && !bHardReject)
        return "REJECT 报告缺少证实的硬拒绝问题";
    if (strDecision == "PASS") {
        // PASS 只表示本版检查未发现待处理项：复核项、未知与覆盖不足都不能出现。
        for (const Json &jsItem : jsCoverage) {
            const std::string strExecution = jsItem.value("execution", std::string());
            if (strExecution == "not_applicable") continue;
            if (strExecution == "insufficient")
                return "PASS 报告存在覆盖不足：" + jsItem.value("stream", std::string());
            const std::string strResult = jsItem.value("result", std::string());
            if (strResult == "finding" || strResult == "unknown")
                return "PASS 报告存在 finding/unknown 覆盖项：" +
                       jsItem.value("stream", std::string());
        }
        for (const Json &jsIssue : jsIssues) {
            const std::string strRule = jsIssue.value("rule", std::string());
            if (!isHintRule(strRule)) return "PASS 报告存在非提示级问题：" + strRule;
        }
    }
    return {};
}

MmIssuesPage mmIssuesPage(const Json &jsReport, uint64_t u64Offset, uint64_t u64Limit,
                          const std::function<size_t(size_t)> &fnOriginalIndex) {
    MmIssuesPage page;
    if (!jsReport.is_object()) {
        page.m_strError = "质检报告格式非法";
        return page;
    }
    const Json jsIssues = jsReport.value("issues", Json());
    if (!jsIssues.is_array()) {
        page.m_strError = "质检报告 issues 不是数组";
        return page;
    }
    if (u64Limit == 0) {
        page.m_strError = "每页数量必须为正整数";
        return page;
    }
    page.m_u64Total = jsIssues.size();
    // 偏移大于总数是游标错误而不是"没有更多"：静默返回空页会让客户端以为读完。
    if (u64Offset > page.m_u64Total) {
        page.m_strError = "游标偏移超出问题总数";
        return page;
    }
    // 先算剩余条数再加偏移，避免超大 limit 的加法溢出。
    const uint64_t u64Remaining = page.m_u64Total - u64Offset;
    const uint64_t u64Count = std::min(u64Limit, u64Remaining);
    const std::string strReportSha = jsReport.value("report_sha256", std::string());
    for (uint64_t u64Index = 0; u64Index < u64Count; ++u64Index) {
        const size_t nPosition = static_cast<size_t>(u64Offset + u64Index);
        Json jsItem = jsIssues[nPosition];
        // 报告正文不带 issue_id：按报告内原始位置补上，与核验生成的 ID 同源。
        // 过滤后的页不能用自己的页内序号，否则翻页后同一问题会得到不同 ID；
        // 调用方缺省不给转换函数时，页内位置就是原始位置。
        if (jsItem.is_object()) {
            // 摘要已由可信的 top-level report_sha256 / 游标承载：条目上的同名字段属于
            // 重复声明，条目身份不接受它。**只从这一份输出拷贝里剔除**，源数组与其它
            // 字段原样保留；issueIdFor 的输入也在剔除之后取，不受该字段影响。
            jsItem.erase("report_sha256");
            if (!strReportSha.empty()) {
                const size_t nOriginal =
                    fnOriginalIndex == nullptr ? nPosition : fnOriginalIndex(nPosition);
                jsItem["issue_id"] = issueIdFor(strReportSha, jsItem,
                                                static_cast<uint64_t>(nOriginal));
            }
        }
        // 报告正文可自带 report_sha256（提交方伪造）；真实摘要由核验单独提供，
        // 条目里不得回显正文值，否则调用方会把伪造摘要当成核验结论。
        if (jsItem.is_object()) {
            jsItem.erase("report_sha256");
        }
        page.m_jsItems.push_back(std::move(jsItem));
    }
    page.m_bMore = u64Count < u64Remaining;
    page.m_bOk = true;
    return page;
}

std::string encodeIssuesCursor(const std::string &strReportSha256, uint64_t u64Offset) {
    const Json jsCursor = {{"report_sha256", strReportSha256}, {"offset", u64Offset}};
    return base64UrlEncode(dumpJson(jsCursor));
}

IssuesCursor decodeIssuesCursor(const std::string &strCursor,
                                const std::string &strReportSha256) {
    IssuesCursor cursor;
    std::string strDecoded;
    if (strCursor.empty() || !base64UrlDecode(strCursor, strDecoded)) return cursor;
    Json jsCursor;
    try {
        jsCursor = parseJsonStrict(strDecoded, "issues cursor");
    } catch (const std::exception &) {
        return cursor;
    }
    if (!jsCursor.is_object()) return cursor;
    std::string strCursorSha;
    if (!canonicalText(jsCursor.value("report_sha256", Json()), strCursorSha)) return cursor;
    const std::optional<uint64_t> optOffset =
        canonicalUintValue(jsCursor.value("offset", Json()));
    if (!optOffset.has_value()) return cursor;
    cursor.m_u64Offset = *optOffset;
    // 当前摘要缺失时无法绑定任何游标：按过期处理，避免跨报告续读。
    if (strReportSha256.empty() || strCursorSha != strReportSha256) {
        cursor.m_eStatus = IssuesCursorStatus::kStale;
        return cursor;
    }
    cursor.m_eStatus = IssuesCursorStatus::kOk;
    return cursor;
}

// ---- 配置校验：字段白名单、取值域与跨字段约束 ----
namespace {
// Worker 已实现的质检配置版本集合。
//
// - 不在集合内的版本拒绝写入：Worker 无法执行，写进去只会让任务反复失败。
const std::set<std::string> &supportedConfigVersions() {
    static const std::set<std::string> s_setVersions = {"quality_workflow_defaults_v1"};
    return s_setVersions;
}

// 把 JSON 数值转成 uint64。
//
// - 只接受非负整数；浮点、布尔、字符串一律返回 false。
bool asUint64(const Json &jsValue, uint64_t &u64Out) {
    if (jsValue.is_number_unsigned()) {
        u64Out = jsValue.get<uint64_t>();
        return true;
    }
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value < 0) return false;
        u64Out = static_cast<uint64_t>(i64Value);
        return true;
    }
    return false;
}

// 校验单个配置字段的取值域。
//
// - 版本字段必须是非空字符串；qc_config_version 还必须属于 Worker 已实现的集合。
// - template_versions 必须是非空对象，键与值都非空。
// - 证据字节上限必须是正整数，且不超过 int64 与 size_t 可表达的范围。
// - purge_retention_days 非负，且不超出毫秒换算的乘法上限。
// - bServerFieldAllowed 为 true 时接受 updated_at / updated_by，只要求是字符串。
// - 白名单外的字段返回 nullopt，由调用方决定是拒绝还是忽略。
std::optional<ConfigError> validateConfigField(const std::string &strField, const Json &jsValue,
                                               bool bServerFieldAllowed) {
    static const std::set<std::string> setVersionFields = {"qc_rule_version", "extractor_version",
                                                           "ontology_version", "robot_profile_version"};
    if (setVersionFields.contains(strField)) {
        if (!jsValue.is_string() || jsValue.get<std::string>().empty())
            return ConfigError{strField, "必须是非空字符串"};
        return std::nullopt;
    }
    if (strField == "qc_config_version") {
        if (!jsValue.is_string() || jsValue.get<std::string>().empty())
            return ConfigError{strField, "必须是非空字符串"};
        if (!supportedConfigVersions().contains(jsValue.get<std::string>()))
            return ConfigError{strField, "不支持的质检配置版本（Worker 未实现）"};
        return std::nullopt;
    }
    if (strField == "template_versions") {
        if (!jsValue.is_object() || jsValue.empty())
            return ConfigError{strField, "必须是非空对象"};
        for (auto iterTemplate = jsValue.begin(); iterTemplate != jsValue.end(); ++iterTemplate) {
            if (iterTemplate.key().empty() || !iterTemplate.value().is_string() ||
                iterTemplate.value().get<std::string>().empty())
                return ConfigError{strField, "键与值都必须是非空字符串"};
        }
        return std::nullopt;
    }
    if (strField == "evidence_max_file_bytes" || strField == "evidence_max_total_bytes") {
        uint64_t u64Value = 0;
        if (!asUint64(jsValue, u64Value) || u64Value == 0)
            return ConfigError{strField, "必须是正整数（不接受浮点、布尔、负数）"};
        if (u64Value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
            u64Value > std::numeric_limits<size_t>::max())
            return ConfigError{strField, "超出可表达的字节上限"};
        return std::nullopt;
    }
    if (strField == "purge_retention_days") {
        uint64_t u64Value = 0;
        if (!asUint64(jsValue, u64Value))
            return ConfigError{strField, "必须是非负整数（不接受浮点、布尔、负数）"};
        if (u64Value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max() / 86400000LL))
            return ConfigError{strField, "超过最大保留天数（避免毫秒换算溢出）"};
        return std::nullopt;
    }
    if (bServerFieldAllowed && (strField == "updated_at" || strField == "updated_by")) {
        if (!jsValue.is_string()) return ConfigError{strField, "服务端记录字段必须是字符串"};
        return std::nullopt;
    }
    return std::nullopt;
}

// PATCH 允许的九个字段；白名单外的字段直接拒绝，不做静默忽略。
const std::set<std::string> &allowedPatchFields() {
    static const std::set<std::string> s_setFields = {
        "qc_rule_version", "extractor_version", "ontology_version", "robot_profile_version",
        "qc_config_version", "template_versions", "evidence_max_file_bytes",
        "evidence_max_total_bytes", "purge_retention_days"};
    return s_setFields;
}
}  // namespace

std::optional<ConfigError> validateConfigPatch(const Json &jsPatch) {
    if (!jsPatch.is_object() || jsPatch.empty()) return ConfigError{"config", "配置内容不能为空"};
    for (auto iterField = jsPatch.begin(); iterField != jsPatch.end(); ++iterField) {
        if (!allowedPatchFields().contains(iterField.key()))
            return ConfigError{iterField.key(), "未知配置字段：" + iterField.key()};
        if (auto optError = validateConfigField(iterField.key(), iterField.value(), false))
            return optError;
    }
    return std::nullopt;
}

std::optional<ConfigError> validateConfig(const Json &jsConfig) {
    if (!jsConfig.is_object() || jsConfig.empty()) return ConfigError{"config", "配置内容不能为空"};
    for (auto iterField = jsConfig.begin(); iterField != jsConfig.end(); ++iterField) {
        // 未知扩展键保留但不使用，不因未知键本身阻断读取。
        if (!allowedPatchFields().contains(iterField.key()) &&
            iterField.key() != "updated_at" && iterField.key() != "updated_by")
            continue;
        if (auto optError = validateConfigField(iterField.key(), iterField.value(), true))
            return optError;
    }
    const auto iterFile = jsConfig.find("evidence_max_file_bytes");
    const auto iterTotal = jsConfig.find("evidence_max_total_bytes");
    if (iterFile != jsConfig.end() && iterTotal != jsConfig.end()) {
        uint64_t u64File = 0;
        uint64_t u64Total = 0;
        if (asUint64(*iterFile, u64File) && asUint64(*iterTotal, u64Total) && u64File > u64Total)
            return ConfigError{"evidence_max_file_bytes", "单文件证据上限不能大于总上限"};
    }
    return std::nullopt;
}

// ---- 不可变项目质量配置（§4.1） ----
namespace {
// 版本标识接受非空字符串或非负整数：报告格式首版固定字符串 "2"。
bool isVersionValue(const Json &jsValue) {
    if (jsValue.is_string()) return !jsValue.get<std::string>().empty();
    uint64_t u64Value = 0;
    return asUint64(jsValue, u64Value);
}

// 标签与相机元素的必填字符串判定：缺失或 null 都按缺失处理。
bool isNonEmptyText(const Json &jsValue) {
    return jsValue.is_string() && !jsValue.get<std::string>().empty();
}
}  // namespace

// 存量契约 0：没有 config_contract_version 的配置按原有结构校验。
static std::optional<ConfigError> validateProjectConfigContract0(const Json &jsConfig) {
    if (!jsConfig.is_object()) return ConfigError{"config", "配置内容必须是对象"};
    if (jsConfig.value("mode", std::string()) != "annotated_multimodal_v1")
        return ConfigError{"mode", "必须为 annotated_multimodal_v1"};
    for (const char *szField : {"rules_version", "extractor_version", "report_schema_version"}) {
        if (!jsConfig.contains(szField)) return ConfigError{szField, "缺少必填字段"};
        if (!isNonEmptyText(jsConfig[szField]))
            return ConfigError{szField, "必须是非空字符串"};
    }
    // 首版报告格式固定为字符串 "2"；升级格式必须同时提供新的配置与读取契约。
    if (jsConfig["report_schema_version"] != "2")
        return ConfigError{"report_schema_version", "首版报告格式必须为 \"2\""};
    const auto iterMapping = jsConfig.find("mapping_version");
    if (iterMapping == jsConfig.end()) return ConfigError{"mapping_version", "缺少必填字段"};
    if (!isVersionValue(*iterMapping))
        return ConfigError{"mapping_version", "必须是非空字符串或非负整数"};

    // 标签映射允许为空或不完整；结构必须可判定，语义检查留给 Worker。
    const auto iterLabels = jsConfig.find("labels");
    if (iterLabels == jsConfig.end()) return ConfigError{"labels", "缺少必填字段"};
    if (!iterLabels->is_array()) return ConfigError{"labels", "必须是数组"};
    std::set<std::string> setLabelIds;
    for (const Json &jsLabel : *iterLabels) {
        if (!jsLabel.is_object()) return ConfigError{"labels", "元素必须是对象"};
        if (!isNonEmptyText(jsLabel.value("label_id", Json())))
            return ConfigError{"labels.label_id", "必须是非空字符串"};
        if (!setLabelIds.insert(jsLabel["label_id"].get<std::string>()).second)
            return ConfigError{"labels.label_id", "标签 ID 必须唯一"};
        if (!isNonEmptyText(jsLabel.value("name", Json())))
            return ConfigError{"labels.name", "必须是非空字符串"};
    }

    // 数据布局：相机为 1–3 个角色对象；手臂与夹爪列映射可选。
    const auto iterLayout = jsConfig.find("layout");
    if (iterLayout == jsConfig.end()) return ConfigError{"layout", "缺少必填字段"};
    if (!iterLayout->is_object()) return ConfigError{"layout", "必须是对象"};
    const auto iterCameras = iterLayout->find("cameras");
    if (iterCameras == iterLayout->end())
        return ConfigError{"layout.cameras", "缺少必填字段"};
    if (!iterCameras->is_array()) return ConfigError{"layout.cameras", "必须是数组"};
    if (iterCameras->empty() || iterCameras->size() > 3U)
        return ConfigError{"layout.cameras", "必须包含 1 至 3 个相机"};
    std::set<std::string> setCameraRoles;
    for (const Json &jsCamera : *iterCameras) {
        if (!jsCamera.is_object())
            return ConfigError{"layout.cameras", "元素必须是对象"};
        if (!isNonEmptyText(jsCamera.value("role", Json())))
            return ConfigError{"layout.cameras.role", "必须是非空字符串"};
        if (!setCameraRoles.insert(jsCamera["role"].get<std::string>()).second)
            return ConfigError{"layout.cameras.role", "相机角色必须唯一"};
        if (!isNonEmptyText(jsCamera.value("file", Json())))
            return ConfigError{"layout.cameras.file", "必须是非空字符串"};
    }
    for (const char *szField : {"arms", "grippers"}) {
        const auto iterField = iterLayout->find(szField);
        if (iterField != iterLayout->end() && !iterField->is_object())
            return ConfigError{std::string("layout.") + szField, "必须是列映射对象"};
    }

    // 机器人、时间、阈值、训练要求与证据约束必须是对象；缺失即拒绝，不用缺省顶替。
    for (const char *szField : {"robot", "time", "thresholds", "training", "evidence"}) {
        const auto iterField = jsConfig.find(szField);
        if (iterField == jsConfig.end()) return ConfigError{szField, "缺少必填字段"};
        if (!iterField->is_object()) return ConfigError{szField, "必须是对象"};
    }
    return std::nullopt;
}

// ---- 契约 v1 严格校验（docs/ai-annotation-qc-config-contract.md §2） ----
namespace {

// 以点号拼接字段路径：顶层字段不带前缀，数组元素以 [n] 结尾。
std::string fieldPath(const std::string &strParent, const std::string &strChild) {
    return strParent.empty() ? strChild : strParent + "." + strChild;
}

// 对象白名单与必填判定：未知字段直接拒绝，不静默忽略。
std::optional<ConfigError> checkFields(const Json &jsObject, const std::string &strField,
                                       const std::vector<std::string> &vAllowed,
                                       const std::vector<std::string> &vRequired) {
    if (!jsObject.is_object()) return ConfigError{strField, "必须是对象"};
    for (auto iterField = jsObject.begin(); iterField != jsObject.end(); ++iterField) {
        if (std::find(vAllowed.begin(), vAllowed.end(), iterField.key()) == vAllowed.end())
            return ConfigError{fieldPath(strField, iterField.key()), "未知字段"};
    }
    for (const std::string &strKey : vRequired) {
        if (!jsObject.contains(strKey))
            return ConfigError{fieldPath(strField, strKey), "缺少必填字段"};
    }
    return std::nullopt;
}

std::optional<ConfigError> requireText(const Json &jsValue, const std::string &strField) {
    if (!jsValue.is_string() || jsValue.get<std::string>().empty())
        return ConfigError{strField, "必须是非空字符串"};
    return std::nullopt;
}

std::optional<ConfigError> requireBool(const Json &jsValue, const std::string &strField) {
    if (!jsValue.is_boolean()) return ConfigError{strField, "必须为布尔值"};
    return std::nullopt;
}

std::optional<ConfigError> requireEnum(const Json &jsValue, const std::string &strField,
                                       const std::vector<std::string> &vAllowed) {
    if (!jsValue.is_string()) return ConfigError{strField, "必须是字符串"};
    const std::string strValue = jsValue.get<std::string>();
    if (std::find(vAllowed.begin(), vAllowed.end(), strValue) == vAllowed.end())
        return ConfigError{strField, "取值不在允许范围内（" + strValue + "）"};
    return std::nullopt;
}

// 有限数判定；bNonNegative 为真时拒绝负数。
std::optional<ConfigError> requireFiniteNumber(const Json &jsValue, const std::string &strField,
                                               bool bNonNegative) {
    if (!jsValue.is_number()) return ConfigError{strField, "必须是数值"};
    const double dValue = jsValue.get<double>();
    if (!std::isfinite(dValue)) return ConfigError{strField, "必须是有限数"};
    if (bNonNegative && dValue < 0) return ConfigError{strField, "必须是非负数"};
    return std::nullopt;
}

std::optional<ConfigError> requireUint(const Json &jsValue, const std::string &strField) {
    uint64_t u64Value = 0;
    if (!asUint64(jsValue, u64Value)) return ConfigError{strField, "必须是非负整数"};
    return std::nullopt;
}

// confirmed 必填；bRequireSourceRefKey 为真时 source_ref 必须是字符串字段。
// 确认（confirmed=true）一律要求 source_ref 非空：未确认的参数保持未知，不得代填。
std::optional<ConfigError> checkConfirmation(const Json &jsObject, const std::string &strField,
                                             bool bRequireSourceRefKey) {
    const auto iterConfirmed = jsObject.find("confirmed");
    if (iterConfirmed == jsObject.end() || !iterConfirmed->is_boolean())
        return ConfigError{fieldPath(strField, "confirmed"), "必须为布尔值"};
    const auto iterSource = jsObject.find("source_ref");
    if (iterSource != jsObject.end() && !iterSource->is_string())
        return ConfigError{fieldPath(strField, "source_ref"), "必须是字符串"};
    if (bRequireSourceRefKey && iterSource == jsObject.end())
        return ConfigError{fieldPath(strField, "source_ref"), "缺少必填字段"};
    if (iterConfirmed->get<bool>() &&
        (iterSource == jsObject.end() || iterSource->get<std::string>().empty()))
        return ConfigError{fieldPath(strField, "source_ref"), "确认时必须非空"};
    return std::nullopt;
}

// 列映射：column 非空、indices 非负严格递增、joint_names 与 indices 等长且元素非空。
std::optional<ConfigError> checkColumnMapping(const Json &jsMapping, const std::string &strField) {
    if (auto optError = checkFields(jsMapping, strField, {"column", "indices", "joint_names"},
                                    {"column", "indices", "joint_names"}))
        return optError;
    if (auto optError = requireText(jsMapping["column"], fieldPath(strField, "column")))
        return optError;
    const Json &jsIndices = jsMapping["indices"];
    if (!jsIndices.is_array() || jsIndices.empty())
        return ConfigError{fieldPath(strField, "indices"), "必须是非空数组"};
    uint64_t u64Previous = 0;
    bool bHasPrevious = false;
    for (size_t nIndex = 0; nIndex < jsIndices.size(); ++nIndex) {
        const std::string strItem =
            fieldPath(strField, "indices[" + std::to_string(nIndex) + "]");
        uint64_t u64Value = 0;
        if (!asUint64(jsIndices[nIndex], u64Value))
            return ConfigError{strItem, "必须是非负整数"};
        if (bHasPrevious && u64Value <= u64Previous)
            return ConfigError{strItem, "必须严格递增"};
        u64Previous = u64Value;
        bHasPrevious = true;
    }
    const Json &jsNames = jsMapping["joint_names"];
    if (!jsNames.is_array() || jsNames.empty())
        return ConfigError{fieldPath(strField, "joint_names"), "必须是非空数组"};
    if (jsNames.size() != jsIndices.size())
        return ConfigError{fieldPath(strField, "joint_names"), "必须与 indices 等长"};
    for (size_t nIndex = 0; nIndex < jsNames.size(); ++nIndex) {
        if (auto optError = requireText(
                jsNames[nIndex],
                fieldPath(strField, "joint_names[" + std::to_string(nIndex) + "]")))
            return optError;
    }
    return std::nullopt;
}

// 字符串数组：元素非空且唯一；允许空数组。
std::optional<ConfigError> checkUniqueTextArray(const Json &jsValue, const std::string &strField) {
    if (!jsValue.is_array()) return ConfigError{strField, "必须是数组"};
    std::set<std::string> setValues;
    for (size_t nIndex = 0; nIndex < jsValue.size(); ++nIndex) {
        const std::string strItem = strField + "[" + std::to_string(nIndex) + "]";
        if (auto optError = requireText(jsValue[nIndex], strItem)) return optError;
        if (!setValues.insert(jsValue[nIndex].get<std::string>()).second)
            return ConfigError{strItem, "取值必须唯一"};
    }
    return std::nullopt;
}

// 递归拒绝配置字符串里的 C0 控制字符（U+0000–U+001F）。
//
// 控制字符在不同语言的 JSON 转义策略不同，会让跨语言摘要与正文比对产生歧义。
std::optional<ConfigError> rejectControlCharacters(const Json &jsValue,
                                                   const std::string &strField) {
    if (jsValue.is_string()) {
        for (const char cChar : jsValue.get_ref<const std::string &>()) {
            if (static_cast<unsigned char>(cChar) < 0x20U)
                return ConfigError{strField, "不得包含控制字符（U+0000–U+001F）"};
        }
        return std::nullopt;
    }
    if (jsValue.is_object()) {
        for (auto iterField = jsValue.begin(); iterField != jsValue.end(); ++iterField) {
            if (auto optError = rejectControlCharacters(iterField.value(),
                                                        fieldPath(strField, iterField.key())))
                return optError;
        }
        return std::nullopt;
    }
    if (jsValue.is_array()) {
        for (size_t nIndex = 0; nIndex < jsValue.size(); ++nIndex) {
            if (auto optError = rejectControlCharacters(
                    jsValue[nIndex], strField + "[" + std::to_string(nIndex) + "]"))
                return optError;
        }
    }
    return std::nullopt;
}
}  // namespace

// 契约 v1：顶层与各组件的白名单、枚举、唯一性及跨字段引用。
static std::optional<ConfigError> validateProjectConfigV1(const Json &jsConfig) {
    const std::vector<std::string> vTopFields = {
        "config_contract_version", "mode", "rules_version", "extractor_version",
        "report_schema_version", "mapping_version", "labels", "layout", "robot", "time",
        "thresholds", "training", "evidence"};
    if (auto optError = checkFields(jsConfig, "", vTopFields, vTopFields)) return optError;
    if (auto optError = requireText(jsConfig["mode"], "mode")) return optError;
    if (jsConfig["mode"].get<std::string>() != "annotated_multimodal_v1")
        return ConfigError{"mode", "必须为 annotated_multimodal_v1"};
    for (const char *szField : {"rules_version", "extractor_version"}) {
        if (auto optError = requireText(jsConfig[szField], szField)) return optError;
    }
    if (auto optError = requireText(jsConfig["report_schema_version"], "report_schema_version"))
        return optError;
    if (jsConfig["report_schema_version"].get<std::string>() != "2")
        return ConfigError{"report_schema_version", "首版报告格式必须为 \"2\""};
    if (!isVersionValue(jsConfig["mapping_version"]))
        return ConfigError{"mapping_version", "必须是字符串或非负整数"};

    // 标签：事件含义、起止定义与手臂要求固定取值；映射允许为空或不完整。
    const Json &jsLabels = jsConfig["labels"];
    if (!jsLabels.is_array()) return ConfigError{"labels", "必须是数组"};
    std::set<std::string> setLabelIds;
    for (size_t nIndex = 0; nIndex < jsLabels.size(); ++nIndex) {
        const Json &jsLabel = jsLabels[nIndex];
        const std::string strItem = "labels[" + std::to_string(nIndex) + "]";
        if (auto optError = checkFields(
                jsLabel, strItem,
                {"label_id", "name", "event_kind", "start_definition", "end_definition",
                 "arm_requirement", "allowed_arms"},
                {"label_id", "name", "event_kind", "start_definition", "end_definition",
                 "arm_requirement"}))
            return optError;
        if (auto optError = requireText(jsLabel["label_id"], strItem + ".label_id")) return optError;
        if (!setLabelIds.insert(jsLabel["label_id"].get<std::string>()).second)
            return ConfigError{strItem + ".label_id", "标签 ID 必须全局唯一"};
        if (auto optError = requireText(jsLabel["name"], strItem + ".name")) return optError;
        if (auto optError = requireEnum(jsLabel["event_kind"], strItem + ".event_kind",
                                        {"instant", "interval"}))
            return optError;
        if (auto optError = requireText(jsLabel["start_definition"], strItem + ".start_definition"))
            return optError;
        if (auto optError = requireText(jsLabel["end_definition"], strItem + ".end_definition"))
            return optError;
        if (auto optError = requireEnum(jsLabel["arm_requirement"], strItem + ".arm_requirement",
                                        {"none", "required", "optional"}))
            return optError;
        const auto iterAllowedArms = jsLabel.find("allowed_arms");
        if (iterAllowedArms != jsLabel.end()) {
            if (!iterAllowedArms->is_array() || iterAllowedArms->empty())
                return ConfigError{strItem + ".allowed_arms", "必须是非空数组"};
            std::set<std::string> setArms;
            for (size_t nArm = 0; nArm < iterAllowedArms->size(); ++nArm) {
                const std::string strArm = strItem + ".allowed_arms[" + std::to_string(nArm) + "]";
                if (auto optError =
                        requireEnum((*iterAllowedArms)[nArm], strArm, {"left", "right", "both"}))
                    return optError;
                if (!setArms.insert((*iterAllowedArms)[nArm].get<std::string>()).second)
                    return ConfigError{strArm, "取值必须唯一"};
            }
        }
    }

    // 布局：相机角色与特征唯一；手臂至少一侧；夹爪列映射与归一化区间可判定。
    const Json &jsLayout = jsConfig["layout"];
    if (auto optError = checkFields(jsLayout, "layout", {"cameras", "arms", "grippers"},
                                    {"cameras", "arms"}))
        return optError;
    const Json &jsCameras = jsLayout["cameras"];
    if (!jsCameras.is_array()) return ConfigError{"layout.cameras", "必须是数组"};
    if (jsCameras.empty() || jsCameras.size() > 3U)
        return ConfigError{"layout.cameras", "必须包含 1 至 3 个相机"};
    std::set<std::string> setCameraRoles;
    std::set<std::string> setCameraFeatures;
    for (size_t nIndex = 0; nIndex < jsCameras.size(); ++nIndex) {
        const Json &jsCamera = jsCameras[nIndex];
        const std::string strItem = "layout.cameras[" + std::to_string(nIndex) + "]";
        if (auto optError = checkFields(jsCamera, strItem, {"role", "feature", "required"},
                                        {"role", "feature", "required"}))
            return optError;
        if (auto optError = requireText(jsCamera["role"], strItem + ".role")) return optError;
        if (!setCameraRoles.insert(jsCamera["role"].get<std::string>()).second)
            return ConfigError{strItem + ".role", "相机角色必须唯一"};
        if (auto optError = requireText(jsCamera["feature"], strItem + ".feature")) return optError;
        if (!setCameraFeatures.insert(jsCamera["feature"].get<std::string>()).second)
            return ConfigError{strItem + ".feature", "相机特征必须唯一"};
        if (auto optError = requireBool(jsCamera["required"], strItem + ".required")) return optError;
    }
    const Json &jsArms = jsLayout["arms"];
    if (!jsArms.is_object()) return ConfigError{"layout.arms", "必须是对象"};
    if (jsArms.empty()) return ConfigError{"layout.arms", "至少声明一侧手臂"};
    std::set<std::string> setArmSides;
    for (auto iterSide = jsArms.begin(); iterSide != jsArms.end(); ++iterSide) {
        const std::string strSide = "layout.arms." + iterSide.key();
        if (iterSide.key() != "left" && iterSide.key() != "right")
            return ConfigError{strSide, "只允许 left/right"};
        setArmSides.insert(iterSide.key());
        if (auto optError = checkFields(iterSide.value(), strSide, {"recorded", "command"},
                                        {"recorded", "command"}))
            return optError;
        if (auto optError = checkColumnMapping(iterSide.value()["recorded"], strSide + ".recorded"))
            return optError;
        if (auto optError = checkColumnMapping(iterSide.value()["command"], strSide + ".command"))
            return optError;
    }
    std::set<std::string> setGripperSides;
    const auto iterGrippers = jsLayout.find("grippers");
    if (iterGrippers != jsLayout.end()) {
        if (!iterGrippers->is_object()) return ConfigError{"layout.grippers", "必须是对象"};
        for (auto iterSide = iterGrippers->begin(); iterSide != iterGrippers->end(); ++iterSide) {
            const std::string strSide = "layout.grippers." + iterSide.key();
            if (iterSide.key() != "left" && iterSide.key() != "right")
                return ConfigError{strSide, "只允许 left/right"};
            setGripperSides.insert(iterSide.key());
            if (auto optError = checkFields(iterSide.value(), strSide,
                                            {"recorded", "command", "normalization"},
                                            {"recorded", "command", "normalization"}))
                return optError;
            if (auto optError =
                    checkColumnMapping(iterSide.value()["recorded"], strSide + ".recorded"))
                return optError;
            if (auto optError =
                    checkColumnMapping(iterSide.value()["command"], strSide + ".command"))
                return optError;
            const Json &jsNorm = iterSide.value()["normalization"];
            const std::string strNorm = strSide + ".normalization";
            if (auto optError = checkFields(jsNorm, strNorm, {"closed_value", "open_value"},
                                            {"closed_value", "open_value"}))
                return optError;
            if (auto optError =
                    requireFiniteNumber(jsNorm["closed_value"], strNorm + ".closed_value", false))
                return optError;
            if (auto optError =
                    requireFiniteNumber(jsNorm["open_value"], strNorm + ".open_value", false))
                return optError;
            if (jsNorm["closed_value"].get<double>() == jsNorm["open_value"].get<double>())
                return ConfigError{strNorm, "闭合值与张开值不能相等"};
        }
    }

    // 机器人：关节类型与单位固定；wrap/limits 未确认时保持未知。
    const Json &jsRobot = jsConfig["robot"];
    if (auto optError = checkFields(jsRobot, "robot", {"arms"}, {"arms"})) return optError;
    const Json &jsRobotArms = jsRobot["arms"];
    if (!jsRobotArms.is_object()) return ConfigError{"robot.arms", "必须是对象"};
    if (jsRobotArms.empty()) return ConfigError{"robot.arms", "至少声明一侧手臂"};
    std::map<std::string, std::set<std::string>> mapRobotJoints;
    for (auto iterSide = jsRobotArms.begin(); iterSide != jsRobotArms.end(); ++iterSide) {
        const std::string strSide = "robot.arms." + iterSide.key();
        if (iterSide.key() != "left" && iterSide.key() != "right")
            return ConfigError{strSide, "只允许 left/right"};
        if (auto optError = checkFields(iterSide.value(), strSide, {"control_mode", "joints"},
                                        {"control_mode", "joints"}))
            return optError;
        if (auto optError = requireText(iterSide.value()["control_mode"], strSide + ".control_mode"))
            return optError;
        const Json &jsJoints = iterSide.value()["joints"];
        if (!jsJoints.is_array() || jsJoints.empty())
            return ConfigError{strSide + ".joints", "必须是非空数组"};
        std::set<std::string> &setJoints = mapRobotJoints[iterSide.key()];
        for (size_t nIndex = 0; nIndex < jsJoints.size(); ++nIndex) {
            const Json &jsJoint = jsJoints[nIndex];
            const std::string strItem = strSide + ".joints[" + std::to_string(nIndex) + "]";
            if (auto optError = checkFields(jsJoint, strItem,
                                            {"name", "type", "input_unit", "wrap", "limits"},
                                            {"name", "type", "input_unit"}))
                return optError;
            if (auto optError = requireText(jsJoint["name"], strItem + ".name")) return optError;
            setJoints.insert(jsJoint["name"].get<std::string>());
            if (auto optError =
                    requireEnum(jsJoint["type"], strItem + ".type", {"revolute", "prismatic"}))
                return optError;
            if (auto optError =
                    requireEnum(jsJoint["input_unit"], strItem + ".input_unit", {"rad", "m"}))
                return optError;
            const auto iterWrap = jsJoint.find("wrap");
            if (iterWrap != jsJoint.end()) {
                const std::string strWrap = strItem + ".wrap";
                if (auto optError = checkFields(*iterWrap, strWrap,
                                                {"value", "confirmed", "source_ref"},
                                                {"value", "confirmed", "source_ref"}))
                    return optError;
                if (auto optError = requireBool((*iterWrap)["value"], strWrap + ".value"))
                    return optError;
                if (auto optError = checkConfirmation(*iterWrap, strWrap, true)) return optError;
            }
            const auto iterLimits = jsJoint.find("limits");
            if (iterLimits != jsJoint.end()) {
                const std::string strLimits = strItem + ".limits";
                if (auto optError = checkFields(*iterLimits, strLimits,
                                                {"min", "max", "confirmed", "source_ref"},
                                                {"min", "max", "confirmed", "source_ref"}))
                    return optError;
                if (auto optError =
                        requireFiniteNumber((*iterLimits)["min"], strLimits + ".min", false))
                    return optError;
                if (auto optError =
                        requireFiniteNumber((*iterLimits)["max"], strLimits + ".max", false))
                    return optError;
                if ((*iterLimits)["min"].get<double>() >= (*iterLimits)["max"].get<double>())
                    return ConfigError{strLimits, "min 必须小于 max"};
                if (auto optError = checkConfirmation(*iterLimits, strLimits, true)) return optError;
            }
        }
    }

    // 时间：流名唯一且非空；对齐引用必须来自已声明流。
    const Json &jsTime = jsConfig["time"];
    if (auto optError = checkFields(jsTime, "time", {"streams", "alignment"},
                                    {"streams", "alignment"}))
        return optError;
    const Json &jsStreams = jsTime["streams"];
    if (!jsStreams.is_object()) return ConfigError{"time.streams", "必须是对象"};
    if (jsStreams.empty()) return ConfigError{"time.streams", "至少声明一条流"};
    for (auto iterStream = jsStreams.begin(); iterStream != jsStreams.end(); ++iterStream) {
        const std::string strStream = "time.streams." + iterStream.key();
        if (iterStream.key().empty()) return ConfigError{"time.streams", "流名不能为空"};
        if (auto optError = checkFields(
                iterStream.value(), strStream,
                {"timestamp_column", "unit", "clock_domain", "timestamp_kind",
                 "expected_rate_hz"},
                {"timestamp_column", "unit", "clock_domain", "timestamp_kind"}))
            return optError;
        if (auto optError =
                requireText(iterStream.value()["timestamp_column"], strStream + ".timestamp_column"))
            return optError;
        if (auto optError = requireEnum(iterStream.value()["unit"], strStream + ".unit",
                                        {"s", "ms", "us"}))
            return optError;
        if (auto optError =
                requireText(iterStream.value()["clock_domain"], strStream + ".clock_domain"))
            return optError;
        if (auto optError =
                requireText(iterStream.value()["timestamp_kind"], strStream + ".timestamp_kind"))
            return optError;
        // 预期频率可选；出现即视为已声明（Worker 不再要求 confirmed），必须是有限正数。
        if (iterStream.value().contains("expected_rate_hz")) {
            if (auto optError = requireFiniteNumber(iterStream.value()["expected_rate_hz"],
                                                    strStream + ".expected_rate_hz", true))
                return optError;
            if (iterStream.value()["expected_rate_hz"].get<double>() <= 0.0)
                return ConfigError{strStream + ".expected_rate_hz", "必须大于 0"};
        }
    }
    const Json &jsAlignment = jsTime["alignment"];
    const std::string strAlignment = "time.alignment";
    if (auto optError = checkFields(
            jsAlignment, strAlignment,
            {"reference_stream", "transform", "max_error_us", "confirmed", "source_ref"},
            {"reference_stream", "transform", "max_error_us", "confirmed"}))
        return optError;
    if (auto optError =
            requireText(jsAlignment["reference_stream"], strAlignment + ".reference_stream"))
        return optError;
    if (!jsStreams.contains(jsAlignment["reference_stream"].get<std::string>()))
        return ConfigError{strAlignment + ".reference_stream", "必须引用已声明的流"};
    if (auto optError =
            checkFields(jsAlignment["transform"], strAlignment + ".transform",
                        {"scale", "offset_us"}, {}))
        return optError;
    if (jsAlignment["transform"].contains("scale")) {
        if (auto optError = requireFiniteNumber(jsAlignment["transform"]["scale"],
                                                strAlignment + ".transform.scale", false))
            return optError;
    }
    if (jsAlignment["transform"].contains("offset_us")) {
        const auto &jsOffset = jsAlignment["transform"]["offset_us"];
        if (!jsOffset.is_number_integer())
            return ConfigError{strAlignment + ".transform.offset_us", "必须是整数"};
    }
    if (auto optError = requireUint(jsAlignment["max_error_us"], strAlignment + ".max_error_us"))
        return optError;
    if (auto optError = checkConfirmation(jsAlignment, strAlignment, false)) return optError;

    // 阈值：侧必须在 layout 声明、关节必须出现在 robot 定义；未确认不得携带确认依据。
    const Json &jsThresholds = jsConfig["thresholds"];
    if (auto optError = checkFields(jsThresholds, "thresholds", {"arms", "grippers"}, {}))
        return optError;
    const auto fnCheckThresholdObject =
        [](const Json &jsObject, const std::string &strField,
           const std::vector<std::string> &vAllowed, const std::vector<const char *> &vNumbers,
           const std::vector<const char *> &vIntegers) -> std::optional<ConfigError> {
        if (!jsObject.is_object()) return ConfigError{strField, "必须是对象"};
        if (auto optError = checkFields(jsObject, strField, vAllowed, {"confirmed"}))
            return optError;
        for (const char *szField : vNumbers) {
            if (!jsObject.contains(szField)) continue;
            if (auto optError =
                    requireFiniteNumber(jsObject[szField], fieldPath(strField, szField), true))
                return optError;
        }
        for (const char *szField : vIntegers) {
            if (!jsObject.contains(szField)) continue;
            if (auto optError = requireUint(jsObject[szField], fieldPath(strField, szField)))
                return optError;
        }
        return checkConfirmation(jsObject, strField, false);
    };
    if (jsThresholds.contains("arms")) {
        const Json &jsArmThresholds = jsThresholds["arms"];
        if (!jsArmThresholds.is_object()) return ConfigError{"thresholds.arms", "必须是对象"};
        for (auto iterSide = jsArmThresholds.begin(); iterSide != jsArmThresholds.end();
             ++iterSide) {
            const std::string strSide = "thresholds.arms." + iterSide.key();
            if (!setArmSides.contains(iterSide.key()))
                return ConfigError{strSide, "该侧未在 layout.arms 中声明"};
            const auto iterRobotSide = mapRobotJoints.find(iterSide.key());
            if (iterRobotSide == mapRobotJoints.end())
                return ConfigError{strSide, "该侧未在 robot.arms 中声明"};
            if (!iterSide.value().is_object()) return ConfigError{strSide, "必须是对象"};
            // 关节阈值支持两种形状：规范 `{ "joints": { <joint>: {...} } }` 与历史上
            // 已可用的平铺 `{ <joint>: {...} }`。两者按同一份字段/类型/关节/确认规则
            // 校验，唯一差别是错误路径；不允许把两种形状混在同一侧。
            //
            // `joints` 也可能就是关节名（契约不限制关节名）：值为对象且全部子值都是
            // 对象时按规范包装；全部是标量时按“名为 joints 的平铺关节”解释；混合
            // 子值无法判定，直接拒绝。空的 `"joints": {}` 只有在 robot 未声明同名
            // 关节时才是空包装，否则按平铺阈值解释并由必填 confirmed 校验拒绝。
            bool bCanonicalShape = false;
            if (iterSide.value().contains("joints")) {
                const Json &jsJointsValue = iterSide.value()["joints"];
                if (!jsJointsValue.is_object())
                    return ConfigError{strSide + ".joints", "必须是对象"};
                bool bObjectValue = false;
                bool bScalarValue = false;
                for (auto iterValue = jsJointsValue.begin();
                     iterValue != jsJointsValue.end(); ++iterValue) {
                    if (iterValue.value().is_object()) {
                        bObjectValue = true;
                    } else {
                        bScalarValue = true;
                    }
                }
                if (bObjectValue && bScalarValue)
                    return ConfigError{strSide + ".joints",
                                       "形状不明确：不能混合关节映射与阈值字段"};
                if (bObjectValue) {
                    bCanonicalShape = true;
                } else if (!bScalarValue) {
                    bCanonicalShape = !iterRobotSide->second.contains("joints");
                }
                if (bCanonicalShape && iterSide.value().size() != 1)
                    return ConfigError{strSide,
                                       "规范形状不能与平铺关节阈值混用"};
            }
            const auto fnCheckArmJointThreshold =
                [&](const std::string &strJointName, const Json &jsThreshold,
                    const std::string &strField) -> std::optional<ConfigError> {
                    if (!iterRobotSide->second.contains(strJointName))
                        return ConfigError{strField, "关节未在 robot 定义中声明"};
                    return fnCheckThresholdObject(
                        jsThreshold, strField,
                        {"velocity_max", "acceleration_max", "follow_error_max",
                         "follow_delay_ms", "duration_ms", "confirmed", "source_ref"},
                        {"velocity_max", "acceleration_max", "follow_error_max"},
                        {"follow_delay_ms", "duration_ms"});
                };
            if (bCanonicalShape) {
                const Json &jsJoints = iterSide.value()["joints"];
                for (auto iterJoint = jsJoints.begin(); iterJoint != jsJoints.end();
                     ++iterJoint) {
                    const std::string strJoint = strSide + ".joints." + iterJoint.key();
                    if (auto optError = fnCheckArmJointThreshold(
                            iterJoint.key(), iterJoint.value(), strJoint))
                        return optError;
                }
            } else {
                for (auto iterJoint = iterSide.value().begin();
                     iterJoint != iterSide.value().end(); ++iterJoint) {
                    const std::string strJoint = strSide + "." + iterJoint.key();
                    if (auto optError = fnCheckArmJointThreshold(
                            iterJoint.key(), iterJoint.value(), strJoint))
                        return optError;
                }
            }
        }
    }
    if (jsThresholds.contains("grippers")) {
        const Json &jsGripperThresholds = jsThresholds["grippers"];
        if (!jsGripperThresholds.is_object())
            return ConfigError{"thresholds.grippers", "必须是对象"};
        for (auto iterSide = jsGripperThresholds.begin(); iterSide != jsGripperThresholds.end();
             ++iterSide) {
            const std::string strSide = "thresholds.grippers." + iterSide.key();
            if (!setGripperSides.contains(iterSide.key()))
                return ConfigError{strSide, "该侧未在 layout.grippers 中声明"};
            if (auto optError = fnCheckThresholdObject(
                    iterSide.value(), strSide,
                    {"hysteresis", "change_delta", "follow_error", "min_hold_ms",
                     "oscillation_count", "confirmed", "source_ref"},
                    {"hysteresis", "change_delta", "follow_error"},
                    {"min_hold_ms", "oscillation_count"}))
                return optError;
        }
    }

    // 训练要求：字符串数组，元素非空且唯一；允许空数组或缺失。
    const Json &jsTraining = jsConfig["training"];
    if (auto optError = checkFields(jsTraining, "training", {"required_streams", "required_rules"},
                                    {}))
        return optError;
    for (const char *szField : {"required_streams", "required_rules"}) {
        if (!jsTraining.contains(szField)) continue;
        if (auto optError = checkUniqueTextArray(jsTraining[szField], "training." + std::string(szField)))
            return optError;
    }

    // 证据约束：搜索补齐范围 0..5000000；分块大小为正整数。
    const Json &jsEvidence = jsConfig["evidence"];
    if (auto optError = checkFields(jsEvidence, "evidence",
                                    {"search_padding_us", "chunk_size_bytes"}, {}))
        return optError;
    if (jsEvidence.contains("search_padding_us")) {
        if (auto optError =
                requireUint(jsEvidence["search_padding_us"], "evidence.search_padding_us"))
            return optError;
        if (jsEvidence["search_padding_us"].get<uint64_t>() > 5000000U)
            return ConfigError{"evidence.search_padding_us", "必须在 0 至 5000000 之间"};
    }
    if (jsEvidence.contains("chunk_size_bytes")) {
        if (auto optError = requireUint(jsEvidence["chunk_size_bytes"],
                                        "evidence.chunk_size_bytes"))
            return optError;
        if (jsEvidence["chunk_size_bytes"].get<uint64_t>() == 0U)
            return ConfigError{"evidence.chunk_size_bytes", "必须是正整数"};
    }
    return std::nullopt;
}

std::optional<ConfigError> validateProjectConfig(const Json &jsConfig) {
    if (!jsConfig.is_object()) return ConfigError{"config", "配置内容必须是对象"};
    if (auto optError = rejectControlCharacters(jsConfig, "")) return optError;
    const auto iterContract = jsConfig.find("config_contract_version");
    if (iterContract == jsConfig.end()) return validateProjectConfigContract0(jsConfig);
    if (!iterContract->is_string() || iterContract->get<std::string>() != "1")
        return ConfigError{"config_contract_version", "必须是字符串 \"1\""};
    return validateProjectConfigV1(jsConfig);
}

std::optional<ConfigError> validateProjectConfigSize(const Json &jsConfig) {
    if (canonicalJson(jsConfig).size() > kProjectConfigMaxCanonicalBytes)
        return ConfigError{"config", "规范化正文超过 128 KiB（131072 字节）上限"};
    return std::nullopt;
}

std::optional<ConfigError> mergeConfig(const Json &jsBase, const Json &jsPatch, Json &jsMerged) {
    if (!jsPatch.is_object()) return ConfigError{"config", "配置内容必须是对象"};
    if (auto optError = validateConfigPatch(jsPatch)) return optError;
    Json jsCurrent = jsBase.is_object() ? jsBase : Json::object();
    if (jsCurrent.empty()) jsCurrent = defaultConfig();
    for (auto iterPatch = jsPatch.begin(); iterPatch != jsPatch.end(); ++iterPatch)
        jsCurrent[iterPatch.key()] = iterPatch.value();
    if (auto optError = validateConfig(jsCurrent)) return optError;
    // 旧全局配置同样受 128 KiB 规范化上限约束：读取侧按记录原样展示，写入时才拒绝。
    if (auto optError = validateProjectConfigSize(jsCurrent)) return optError;
    jsMerged = std::move(jsCurrent);
    return std::nullopt;
}

bool loadConfig(MetaState &meta, Json &jsConfig, std::string &strError) {
    jsConfig = config(meta);
    if (jsConfig.empty()) {
        strError = "质检配置缺失，请管理员更新配置或重新执行启用";
        return false;
    }
    if (const auto optError = validateConfig(jsConfig)) {
        strError = "质检配置不可用（" + (optError->m_strField.empty() ? std::string("config") : optError->m_strField) +
                   "）：" + optError->m_strMessage;
        return false;
    }
    return true;
}

bool hasLegacyInvalidConfigField(const Json &jsInput, std::string &strField) {
    if (!jsInput.is_object()) return false;
    const auto iterConfig = jsInput.find("config");
    if (iterConfig == jsInput.end() || !iterConfig->is_object()) return false;
    for (const char *szField : {"qc_config_version", "qc_rule_version", "extractor_version",
                                "ontology_version", "robot_profile_version"}) {
        const auto iterField = iterConfig->find(szField);
        if (iterField != iterConfig->end() && !iterField->is_string()) {
            strField = szField;
            return true;
        }
    }
    return false;
}

WithdrawTime resolveWithdrawTime(const Json &jsSnapshot, int64_t i64NowMs) {
    WithdrawTime result;
    if (!jsSnapshot.is_object() || jsSnapshot.empty()) {
        result.m_strError = "交付清单不存在";
        return result;
    }
    if (i64NowMs <= 0) {
        result.m_strError = "命令时间非法";
        return result;
    }
    if (jsSnapshot.value("state", "") != "FROZEN") {
        result.m_strError = "只有已冻结清单可停用";
        return result;
    }
    const std::string strDelivery = jsSnapshot.value("delivery_status", "");
    if (strDelivery == "WITHDRAWN") {
        uint64_t u64Existing = 0;
        const auto iterAt = jsSnapshot.find("withdrawn_at_ms");
        if (iterAt != jsSnapshot.end() && asUint64(*iterAt, u64Existing) && u64Existing > 0 &&
            u64Existing <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            result.m_bOk = true;
            result.m_i64WithdrawnAtMs = static_cast<int64_t>(u64Existing);
            return result;
        }
        // 原停用时间缺失或非法：按当前时间补录并重新起算保留期，避免清单永久不可清除。
        result.m_bOk = true;
        result.m_i64WithdrawnAtMs = i64NowMs;
        result.m_bRestartedRetention = true;
        return result;
    }
    if (strDelivery.empty() || strDelivery == "ACTIVE") {
        result.m_bOk = true;
        result.m_i64WithdrawnAtMs = i64NowMs;
        return result;
    }
    result.m_strError = "清单交付状态不可停用";
    return result;
}

RetentionDecision checkPurgeRetention(const Json &jsSnapshot, int64_t i64NowMs,
                                      int64_t i64RetentionDays) {
    RetentionDecision result;
    if (jsSnapshot.value("state", "") != "FROZEN" ||
        jsSnapshot.value("delivery_status", "") != "WITHDRAWN") {
        result.m_strError = "只有已停用的冻结清单才能彻底清除";
        return result;
    }
    uint64_t u64Withdrawn = 0;
    const auto iterAt = jsSnapshot.find("withdrawn_at_ms");
    if (iterAt == jsSnapshot.end() || !asUint64(*iterAt, u64Withdrawn) || u64Withdrawn == 0) {
        result.m_strError = "停用时间缺失，按未到期处理";
        return result;
    }
    if (i64NowMs <= 0 || static_cast<uint64_t>(i64NowMs) < u64Withdrawn) {
        result.m_strError = "当前时间早于停用时间，拒绝清除";
        return result;
    }
    constexpr int64_t kMsPerDay = 86400000;
    if (i64RetentionDays < 0 ||
        i64RetentionDays > std::numeric_limits<int64_t>::max() / kMsPerDay) {
        result.m_strError = "保留期配置非法";
        return result;
    }
    const int64_t i64Elapsed =
        static_cast<int64_t>(static_cast<uint64_t>(i64NowMs) - u64Withdrawn);
    if (i64Elapsed < i64RetentionDays * kMsPerDay) {
        result.m_strError = "停用未满保留期";
        return result;
    }
    result.m_bAllowed = true;
    return result;
}

std::string snapshotIdentityKey(const std::string &strProjectId, const std::string &strSnapshotId) {
    return "training/snapshot-id/" + encodeSegment(strProjectId) + encodeSegment(strSnapshotId);
}
}  // namespace sp::engine::workflow
