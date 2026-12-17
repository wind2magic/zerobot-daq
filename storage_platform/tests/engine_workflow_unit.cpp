// 确定性 apply 回归：真实 WriteBatch、幂等记录和冻结证据，不依赖后台线程时序。
#include "support/engine_unit_fixtures.h"
#include "engine/engine_internal.h"
#include "engine/workflow.h"
#include "common/log.h"
#include <map>
#include <tuple>
#include <chrono>
#include <cstdlib>
#include <atomic>
#include <thread>
#include <execinfo.h>

namespace {
constexpr int64_t kNow = 1780000000000;
const std::string kProject = "workflow-project";

// 一份合法契约 v1 配置：覆盖标签、布局、机器人、时间、阈值、训练与证据各组。
//
// 结构与 docs/ai-annotation-qc-config-contract.md §2 一致；测试按组复制后逐项破坏。
sp::Json contractV1Config() {
    return sp::parseJsonStrict(R"JSON({
        "config_contract_version": "1",
        "mode": "annotated_multimodal_v1",
        "rules_version": "rules_v1",
        "extractor_version": "extractor_v1",
        "report_schema_version": "2",
        "mapping_version": "mapping_v1",
        "labels": [
            {"label_id": "pick", "name": "抓取", "event_kind": "instant",
             "start_definition": "抓取开始", "end_definition": "抓取结束",
             "arm_requirement": "required", "allowed_arms": ["left", "right"]},
            {"label_id": "place", "name": "放置", "event_kind": "interval",
             "start_definition": "放置开始", "end_definition": "放置结束",
             "arm_requirement": "none"}
        ],
        "layout": {
            "cameras": [
                {"role": "head", "feature": "observation.images.head_0_rgb", "required": true},
                {"role": "left", "feature": "observation.images.left_0_rgb", "required": false}
            ],
            "arms": {
                "left": {
                    "recorded": {"column": "observation.state",
                                 "indices": [0, 1, 2, 3, 4, 5, 6],
                                 "joint_names": ["l1", "l2", "l3", "l4", "l5", "l6", "l7"]},
                    "command": {"column": "action",
                                "indices": [0, 1, 2, 3, 4, 5, 6],
                                "joint_names": ["l1", "l2", "l3", "l4", "l5", "l6", "l7"]}
                },
                "right": {
                    "recorded": {"column": "observation.state", "indices": [0],
                                 "joint_names": ["r1"]},
                    "command": {"column": "action", "indices": [0],
                                "joint_names": ["r1"]}
                }
            },
            "grippers": {
                "left": {
                    "recorded": {"column": "observation.state", "indices": [7],
                                 "joint_names": ["left_gripper"]},
                    "command": {"column": "action", "indices": [7],
                                "joint_names": ["left_gripper"]},
                    "normalization": {"closed_value": 0.0, "open_value": 1.0}
                }
            }
        },
        "robot": {
            "arms": {
                "left": {
                    "control_mode": "position",
                    "joints": [
                        {"name": "l1", "type": "revolute", "input_unit": "rad",
                         "wrap": {"value": false, "confirmed": true,
                                  "source_ref": "robot02_v3"},
                         "limits": {"min": -3.1, "max": 3.1, "confirmed": true,
                                    "source_ref": "robot02_v3"}},
                        {"name": "l2", "type": "revolute", "input_unit": "rad"}
                    ]
                },
                "right": {
                    "control_mode": "position",
                    "joints": [{"name": "r1", "type": "revolute", "input_unit": "rad"}]
                }
            }
        },
        "time": {
            "streams": {
                "state": {"timestamp_column": "timestamp", "unit": "s",
                          "clock_domain": "host_monotonic", "timestamp_kind": "recorded"},
                "annotation": {"timestamp_column": "start_us", "unit": "us",
                               "clock_domain": "host_monotonic",
                               "timestamp_kind": "recorded"}
            },
            "alignment": {"reference_stream": "state",
                          "transform": {"scale": 1.0, "offset_us": 0},
                          "max_error_us": 20000, "confirmed": false}
        },
        "thresholds": {
            "arms": {
                "left": {
                    "l1": {"velocity_max": 1.5, "follow_delay_ms": 10,
                           "confirmed": true, "source_ref": "robot02_v3"},
                    "l2": {"acceleration_max": 2.0, "confirmed": false}
                },
                "right": {"r1": {"duration_ms": 100, "confirmed": false}}
            },
            "grippers": {"left": {"hysteresis": 0.05, "min_hold_ms": 40,
                                  "confirmed": false}}
        },
        "training": {"required_streams": ["state", "annotation"], "required_rules": []},
        "evidence": {"search_padding_us": 200000, "chunk_size_bytes": 1048576}
    })JSON", "contract v1 config");
}

// 契约 0 的存量配置：无 config_contract_version，保持旧结构校验路径。
sp::Json legacyProjectConfig() {
    return sp::parseJsonStrict(R"JSON({
        "mode": "annotated_multimodal_v1",
        "rules_version": "rules_v1",
        "extractor_version": "extractor_v1",
        "report_schema_version": "2",
        "mapping_version": "mapping_v1",
        "labels": [],
        "layout": {"cameras": [{"role": "top", "file": "observation.images.top"}],
                   "arms": {}, "grippers": {}},
        "robot": {},
        "time": {},
        "thresholds": {},
        "training": {},
        "evidence": {}
    })JSON", "legacy project config");
}

std::string snapshotKeyForTest(const std::string &strId) {
    return "training/snapshot/" + encodeSegment(kProject) + encodeSegment(strId);
}

void testWorkflowHttpErrorStatus() {
    for (const auto &[strCode, nStatus] : std::vector<std::pair<std::string, int>>{
             {"cluster_version_too_old", 503}, {"forbidden", 403}, {"not_found", 404},
             {"invalid_request", 422}, {"invalid_state", 409}, {"unknown_business_error", 409},
             {"snapshot_purged", 410}, {"snapshot_exists", 409},
             {"snapshot_identity_inconsistent", 409}}) {
        check(workflow::httpErrorStatus(strCode) == nStatus, "流转 HTTP 错误映射：" + strCode);
    }
}

sp::Config workflowConfig(const fs::path &pathRoot) {
    sp::Config config = makeEngineConfig(pathRoot);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    return config;
}

struct WorkflowFixture {
    DistributedEngine m_engine;
    MetaState *m_pMeta;
    std::string m_strUser;
    std::string m_strSession;

    explicit WorkflowFixture(const fs::path &pathRoot)
        : m_engine(workflowConfig(pathRoot), manualMetricsComponentsForTest()), m_pMeta(nullptr) {
        check(m_engine.start(), "流转夹具：引擎启动");
        waitEngineLeader(m_engine, "流转夹具");
        // 后续只验证 apply；停止线程后重开同一个状态库，故障不会被维护任务抢先消费。
        m_engine.stop();
        m_pMeta = metaStateForTest(m_engine);
        m_pMeta->open();
        check(m_pMeta->putProject(kProject, sp::dumpJson({{"project_id", kProject}, {"project_name", "workflow"}})), "流转夹具：项目");
        std::tie(m_strUser, m_strSession) = seedAdminAndSession(m_engine, "workflow-admin", "workflow-admin", kNow, kNow + 3600000);
        check(m_pMeta->putGeneric(MetaState::cfMeta(), workflow::kConfig, sp::dumpJson(workflow::defaultConfig())), "流转夹具：配置");
    }

    sp::Json command(const std::string &strOperation, const std::string &strKey, const sp::Json &jsInput) const {
        return commandAs(m_strUser, m_strSession, strOperation, strKey, jsInput);
    }

    sp::Json commandAs(const std::string &strActor, const std::string &strSession,
                       const std::string &strOperation, const std::string &strKey,
                       const sp::Json &jsInput) const {
        return commandVersion(7, strActor, strSession, strOperation, strKey, jsInput);
    }

    // 整改后的生产写请求显式使用 cv=9；旧兼容用例继续用 command()（cv=7）。
    sp::Json commandNew(const std::string &strOperation, const std::string &strKey,
                        const sp::Json &jsInput) const {
        sp::Json js = commandVersion(cmd::kQualityWorkflowSafetyCommandVersion, m_strUser,
                                     m_strSession, strOperation, strKey, jsInput);
        // 本轮修改了 apply 语义：新命令显式解释版本 2；旧兼容用例自己构造无该字段的命令。
        js["quality_interpretation_version"] = uint64_t{2};
        return js;
    }

    sp::Json commandVersion(uint64_t u64Version, const std::string &strActor, const std::string &strSession,
                            const std::string &strOperation, const std::string &strKey,
                            const sp::Json &jsInput) const {
        return {{"op", "quality_workflow"}, {"cv", u64Version}, {"operation", strOperation},
            {"project_id", kProject}, {"actor_id", strActor}, {"session_digest", strSession},
            {"input", jsInput}, {"now_ms", kNow}, {"created_at", "2026-05-28T00:00:00Z"},
            {"idempotency_tenant", kProject}, {"idempotency_key", strKey},
            {"idempotency_fingerprint", sp::sha256Hex(sp::dumpJson(jsInput))}, {"idempotency_status", 200},
            {"idempotency_created_at_ms", kNow}};
    }

    sp::Json apply(const sp::Json &jsCommand) {
        return sp::parseJsonStrict(applyCommandForTest(m_engine, sp::dumpJson(jsCommand)), "workflow result");
    }

    void put(const std::string &strKey, const sp::Json &jsValue) {
        check(m_pMeta->putGeneric(MetaState::cfMeta(), strKey, sp::dumpJson(jsValue)), "流转夹具：写入 " + strKey);
    }

    std::vector<std::string> durableState() {
        return m_pMeta->scanGeneric(MetaState::cfMeta(), "");
    }
};

void testWorkflowRetryBatchFailureAndReplay(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "retry-atomic");
    const std::string strPackage = "retry-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    const sp::Json jsFlow = {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
        {"state", "QC_FAILED"}, {"revision", 5}, {"round", 1}, {"attempt", 1},
        {"submission_id", "submission"}, {"task_id", "old-task"}};
    fixture.put(strFlowKey, jsFlow);
    fixture.put(keyConversion("old-task"), {{"task_id", "old-task"}, {"project_id", kProject},
        {"source_package_id", strPackage}, {"state", "FAILED"},
        {"parameters", {{"workflow_round", 1}, {"episodes", sp::Json::array({0})}}}});
    const sp::Json jsCommand = fixture.command("retry", "retry-atomic-key",
        {{"package_id", strPackage}, {"episode_index", 0}, {"expected_revision", 5}, {"round", 1}});
    const auto vBefore = fixture.durableState();
    fixture.m_pMeta->failNextBatchForTest();
    const sp::Json jsFailed = fixture.apply(jsCommand);
    check(jsFailed.value("storage_failure", false), "重试：落盘失败不冒充业务结果");
    check(fixture.durableState() == vBefore, "重试：任务、流转、历史、审计和幂等记录全部不变");
    const sp::Json jsSucceeded = fixture.apply(jsCommand);
    check(jsSucceeded.value("ok", false), "重试：同一请求可重新落盘");
    const auto vSucceeded = fixture.durableState();
    const sp::Json jsAfter = workflow::read(*fixture.m_pMeta, strFlowKey);
    check(jsAfter.value("revision", 0) == 6 && jsAfter.value("attempt", 0) == 2, "重试：只推进一次");
    check(fixture.m_pMeta->getConversion(jsAfter.value("task_id", "")).has_value(), "重试：任务与状态同时写入");
    fixture.m_pMeta->close();
    fixture.m_pMeta->open();
    const sp::Json jsReplay = fixture.apply(jsCommand);
    const auto vReplay = fixture.durableState();
    // 契约：first_execution 只是外层执行标记（engine_internal.h:84-93），首次执行为 true、
    // 幂等重放为缺省；它既不进 response 也不进幂等记录。因此重放要逐字段比对业务结果
    // 与持久状态，而不能整体比对 envelope。
    check(jsReplay.value("ok", false) && !jsReplay.contains("first_execution"),
          "重试：幂等重放不带首次执行标记");
    check(jsSucceeded.value("first_execution", false) == true,
          "重试：首次执行带 first_execution 标记");
    check(jsReplay.value("code", std::string()) == jsSucceeded.value("code", std::string()) &&
              jsReplay.value("response", sp::Json::object()) ==
                  jsSucceeded.value("response", sp::Json::object()),
          "重试：响应丢失后重开数据库并重放，业务结果与首次一致");
    check(vReplay == vSucceeded, "重试：重放不重复任务或审计");
    sp::Json jsConflict = jsCommand;
    jsConflict["input"]["reason"] = "不同请求正文";
    jsConflict["idempotency_fingerprint"] = sp::sha256Hex(sp::dumpJson(jsConflict["input"]));
    check(fixture.apply(jsConflict).value("code", "") == "idempotency_conflict" && fixture.durableState() == vSucceeded,
          "重试：同键不同正文不覆盖首结果");
}

void testWorkflowLateTaskDoesNotOverwriteCurrentRound(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "stale-result");
    const std::string strKey = workflow::key(kProject, "episode-package", 0);
    const sp::Json jsFlow = {{"project_id", kProject}, {"package_id", "episode-package"}, {"episode_index", 0},
        {"task_id", "current-task"}, {"round", 2}, {"revision", 12}, {"state", "APPROVED"},
        {"review", {{"decision", "ACCEPT"}}}, {"qc_ref", {{"report_sha256", "current"}}}};
    fixture.put(strKey, jsFlow);
    const int64_t i64LateBefore = metricCounter("sp_quality_late_result_total");
    int nExpectedLate = 0;
    for (const std::string strState : {"RUNNING", "QUEUED", "FAILED", "CANCELED", "SUCCEEDED"}) {
        for (const bool bOldRound : {false, true}) {
            const sp::Json jsTask = {{"task_id", bOldRound ? "current-task" : "old-task"},
                {"project_id", kProject}, {"source_package_id", "episode-package"}, {"state", strState},
                {"parameters", {{"episodes", sp::Json::array({0})}, {"workflow_round", bOldRound ? 1 : 2}}},
                {"quality_result", {{"decision", "REJECT"}, {"qc_ref", {{"report_sha256", "stale"}}}}}};
            std::vector<MetaState::RawWrite> vWrites;
            const bool bLate = workflow::appendTaskState(*fixture.m_pMeta, jsTask, vWrites);
            check(vWrites.empty() && workflow::read(*fixture.m_pMeta, strKey) == jsFlow, "旧任务/旧轮次回调：不得写入任何状态或审计");
            // 只有终态结果返回迟到标记；运行/排队心跳不标记、不计数。
            const bool bTerminal =
                strState == "FAILED" || strState == "CANCELED" || strState == "SUCCEEDED";
            check(bLate == bTerminal, "迟到结果：只有终态旧任务返回迟到标记");
            if (bTerminal) ++nExpectedLate;
        }
    }
    // apply 不计数：指标由 Leader 完成回报路径按标记累计，这里一个都不应增加。
    check(metricCounter("sp_quality_late_result_total") == i64LateBefore,
          "迟到结果指标：apply 不计数（由 Leader 计一次）");
}

void testRequestAuthorizationChangesBeforeApply(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "authorization-order");
    int nCase = 0;
    for (const std::string strPermission : {"data.manage", "data.convert", "annotation.edit", "quality.review", "training.deliver", "annotation.lease"}) {
        for (const std::string strChange : {"permission", "disabled", "revoked"}) {
            const std::string strSuffix = std::to_string(++nCase);
            const std::string strUser = "scoped-user-" + strSuffix;
            const std::string strSession = sp::sha256Hex("scoped-session-" + strSuffix);
            check(sp::parseJsonStrict(applyCommandForTest(fixture.m_engine, cmd::encodeCreateWebUser(
                strUser, strUser, strUser, "unused-hash", strUser, kNow)), "seed scoped user").value("ok", false), "权限顺序：创建用户");
            WebUserProjectRecord grant; grant.m_strUserId = strUser; grant.m_strProjectId = kProject;
            grant.m_jsPermissions = sp::Json::array({"data.read", strPermission == "annotation.lease" ? "quality.review" : strPermission});
            grant.m_bCanWrite = true;
            check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), keyUserProject(strUser, kProject), encodeUserProject(grant)), "权限顺序：项目授权");
            check(sp::parseJsonStrict(applyCommandForTest(fixture.m_engine, cmd::encodeCreateWebSession(
                strSession, strUser, kProject, "program", "metadata", kNow, kNow + 3600000, "")), "seed scoped session").value("ok", false), "权限顺序：会话");
            auto fnProtected = [&](const std::string &strTask) {
                sp::Json jsCmd = sp::parseJsonStrict(cmd::encodePutConversion(strTask, sp::dumpJson(
                    {{"task_id", strTask}, {"project_id", kProject}, {"state", "QUEUED"}})), "protected command");
                jsCmd["cv"] = 7;
                jsCmd["request_authorization"] = {{"project_id", kProject}, {"user_id", strUser},
                    {"session_digest", strSession}, {"permission", strPermission}, {"now_ms", kNow + 2}};
                return jsCmd;
            };
            check(fixture.apply(fnProtected("allowed-" + strSuffix)).value("ok", false), "权限顺序：变更前允许操作");
            const sp::Json jsPending = fnProtected("denied-" + strSuffix);
            if (strChange == "permission") {
                grant.m_jsPermissions = sp::Json::array({"data.read"}); grant.m_bCanWrite = false;
                check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), keyUserProject(strUser, kProject), encodeUserProject(grant)), "权限顺序：缩减授权");
            } else if (strChange == "disabled") {
                check(sp::parseJsonStrict(applyCommandForTest(fixture.m_engine, cmd::encodeSetWebUserDisabled(
                    strUser, true, onlineEnv("disable-" + strSuffix, fixture.m_strUser, fixture.m_strSession, kNow + 1))), "disable user").value("ok", false), "权限顺序：停用用户");
            } else {
                check(sp::parseJsonStrict(applyCommandForTest(fixture.m_engine, cmd::encodeRevokeWebSession(strSession)), "revoke session").value("ok", false), "权限顺序：撤销会话");
            }
            const auto vBefore = fixture.durableState();
            check(fixture.apply(jsPending).value("code", "") == "forbidden", "权限顺序：预检后的权限变更在 apply 阻断");
            check(fixture.durableState() == vBefore && !fixture.m_pMeta->getConversion("denied-" + strSuffix).has_value(),
                  "权限顺序：被拒操作不产生业务、审计或幂等副作用");
        }
    }
}

// 使用生产记录编解码；元数据层测试不伪装成真实视频/HDF5 质量验收。
sp::Json seedTrainingSources(WorkflowFixture &fixture, bool bWithCurves = false) {
    sp::Json jsMembers = sp::Json::array();
    sp::Json jsBlobs = sp::Json::object();
    std::string strCurvePath;
    std::string strCurveBlob;
    std::string strCurveBody;
    std::string strMainReportBody;
    for (int n = 0; n < 3; ++n) {
        const std::string strSuffix = std::to_string(n);
        const std::string strPackage = "converted-" + strSuffix;
        const std::string strRaw = "raw-" + strSuffix;
        const std::string strQc = "qc-" + strSuffix;
        const std::string strAnnotation = "annotation-" + strSuffix;
        const std::string strReport = "report-" + strSuffix;
        const std::string strConversion = "conversion-" + strSuffix;
        const std::string strAnnBytes = "{\"episode_index\":0}\n";
        std::string strReportBytes = "{\"decision\":\"PASS\"}";
        if (bWithCurves && n == 0) {
            strCurvePath = "qc/episodes/000000.curves.json";
            strCurveBlob = "curves-" + strSuffix;
            const sp::Json jsCurve = sp::parseJsonStrict(R"JSON({
                "schema_version": 1, "episode_index": 0,
                "timebase": {"unit": "us", "clock_domain": "B3_CURVES_SIDECAR_ONLY",
                             "timestamp_kind": "recorded", "reference_stream": "state"},
                "t_us": [0, 33333], "gaps_us": [],
                "series": [{"stream": "arm/left", "kind": "recorded",
                            "dims": ["joint_1"], "values": [[0.5], [1.0]]}]
            })JSON", "curve seed");
            strCurveBody = sp::dumpJson(jsCurve) + "\n";
            sp::Json jsMainReport = {{"decision", "PASS"}};
            jsMainReport["curves_ref"] = {{"path", strCurvePath},
                                          {"sha256", sp::sha256Hex(strCurveBody)},
                                          {"size", strCurveBody.size()}, {"schema_version", 1}};
            strReportBytes = sp::dumpJson(jsMainReport);
            strMainReportBody = strReportBytes;
        }
        auto fnEntry = [&](const std::string &strPath, const std::string &strBlob, const std::string &strBody, const std::string &strRole) {
            ObjectRecord object;
            object.m_strObjectId = strBlob; object.m_strTenant = kProject;
            object.m_eState = ObjectState::kCommitted; object.m_u64Size = strBody.size();
            object.m_strSha256 = sp::sha256Hex(strBody);
            check(fixture.m_pMeta->putObject(object), "冻结夹具：对象");
            jsBlobs[strBlob] = strBody;
            return sp::Json{{"path", strPath}, {"blob_id", strBlob}, {"role", strRole}};
        };
        auto fnVersion = [&](const std::string &strId, uint64_t u64Version, const sp::Json &jsEntries, const sp::Json &jsSource) {
            PackageStore package; package.m_strPackageId = strId; package.m_strProjectId = kProject;
            package.m_u64LatestVersion = u64Version; package.m_u64NextVersion = u64Version + 1;
            fixture.m_pMeta->putPackageMeta(strId, packageToJson(package));
            VersionStore version; version.m_strPackageId = strId; version.m_u64Version = u64Version;
            version.m_strState = "PUBLISHED"; version.m_optManifest = sp::Json{{"entries", jsEntries}};
            version.m_strManifestDigest = sp::sha256Hex(sp::dumpJson(*version.m_optManifest));
            if (!jsSource.is_null()) version.m_optSource = jsSource;
            check(fixture.m_pMeta->putPackageVersion(strId, u64Version, sp::dumpJson(versionToJson(version, u64Version))), "冻结夹具：版本");
        };
        fnVersion(strRaw, 1, sp::Json::array({fnEntry("episode.hdf5", "raw-blob-" + strSuffix, "raw-content-" + strSuffix, "raw")}), nullptr);
        const sp::Json jsConversion = {{"provenance", {{"lerobot_digest", std::string(64, '1')}}}, {"episode_map", {{"episode.hdf5", 0}}}};
        sp::Json jsEntries = sp::Json::array({
            fnEntry("annotation.jsonl", strAnnotation, strAnnBytes, "annotation"),
            fnEntry("conversion/report.json", strConversion, sp::dumpJson(jsConversion), "auxiliary"),
            fnEntry("control.json", "control-" + strSuffix, "{}", "auxiliary")});
        fnVersion(strPackage, 1, jsEntries, {{"package_id", strRaw}, {"version", 1}});
        fnVersion(strPackage, 2, jsEntries, {{"package_id", strRaw}, {"version", 1}});
        sp::Json jsQcEntries = sp::Json::array({fnEntry("qc/report.json", strReport, strReportBytes, "auxiliary")});
        if (bWithCurves && n == 0) {
            sp::Json jsCurveEntry = fnEntry(strCurvePath, strCurveBlob, strCurveBody, "auxiliary");
            jsCurveEntry["sha256"] = sp::sha256Hex(strCurveBody);
            jsCurveEntry["size"] = strCurveBody.size();
            jsQcEntries.push_back(jsCurveEntry);
        }
        fnVersion(strQc, 1, jsQcEntries, nullptr);
        AnnotationWorkspaceRecord workspace; workspace.m_strProjectId = kProject; workspace.m_strPackageId = strPackage; workspace.m_u64SourceVersion = 1;
        check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), keyAnnotationWorkspace(kProject, strPackage), encodeAnnotationWorkspace(workspace)), "冻结夹具：工作区");
        AnnotationEpisodeRecord episode; episode.m_strProjectId = kProject; episode.m_strPackageId = strPackage; episode.m_u64PublishedVersion = 2;
        check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), keyAnnotationEpisode(kProject, strPackage, 0), encodeAnnotationEpisode(episode)), "冻结夹具：集");
        const sp::Json jsQcRef = {{"package_id", strQc}, {"version", 1}, {"report_blob_id", strReport}, {"report_sha256", sp::sha256Hex(strReportBytes)}};
        const sp::Json jsEvidence = {{"outcome", "success"}, {"english_verified", true}, {"control_mode", "teleop_only"},
            {"control_evidence", sp::Json::array({{{"package_id", strPackage}, {"version", 2}, {"path", "control.json"}, {"coverage", "whole_episode"}}})},
            {"instruction", "抓杯子"}, {"instruction_english", "Grasp cup"}, {"instruction_source", "operator"},
            {"collection_batch_id", "batch-" + strSuffix}, {"robot_id", "robot"}, {"task_id", "task"},
            {"scene_id", "scene"}, {"verified_by", fixture.m_strUser}, {"verified_at", "2026-05-28"},
            {"annotation_digest", sp::sha256Hex(strAnnBytes)}, {"qc_ref", jsQcRef}};
        fixture.put(workflow::key(kProject, strPackage, 0), {{"state", "APPROVED"}, {"round", 1},
            {"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
            {"annotation_version", 2}, {"annotation_digest", sp::sha256Hex(strAnnBytes)},
            {"submitted_episode", {{"outcome", "success"}}}, {"qc_ref", jsQcRef},
            {"review", {{"decision", "ACCEPT"}}}, {"training_evidence", jsEvidence}});
        jsMembers.push_back({{"package_id", strPackage}, {"episode_index", 0}});
    }
    sp::Json jsOut = {{"members", jsMembers}, {"evidence_blobs", jsBlobs}};
    if (bWithCurves) {
        jsOut["curve_path"] = strCurvePath;
        jsOut["curve_blob"] = strCurveBlob;
        jsOut["curve_body"] = strCurveBody;
        jsOut["report_body"] = strMainReportBody;
    }
    return jsOut;
}

void testTrainingFreezeAndPurgeBatchAtomicity(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "freeze-atomic");
    const sp::Json jsSeed = seedTrainingSources(fixture);
    const sp::Json jsCreate = fixture.command("snapshot-create", "create-first", {{"members", jsSeed["members"]}});
    const sp::Json jsCreated = fixture.apply(jsCreate);
    check(jsCreated.value("ok", false), "冻结：创建草稿");
    const std::string strId = jsCreated.at("response").at("snapshot_id").get<std::string>();
    sp::Json jsFreeze = fixture.command("snapshot-freeze", "freeze-first", {{"snapshot_id", strId}, {"expected_revision", 1}});
    jsFreeze["evidence_blobs"] = jsSeed["evidence_blobs"];
    const auto vBefore = fixture.durableState();
    fixture.m_pMeta->failNextBatchForTest();
    const sp::Json jsFailedFreeze = fixture.apply(jsFreeze);
    check(jsFailedFreeze.value("storage_failure", false), "冻结：完整校验通过后批写失败：" + sp::dumpJson(jsFailedFreeze));
    check(fixture.durableState() == vBefore, "冻结：主记录、证据、pin、split 和幂等记录均无部分写入");
    const sp::Json jsFrozen = fixture.apply(jsFreeze);
    check(jsFrozen.value("ok", false), "冻结：同一请求重试成功：" + sp::dumpJson(jsFrozen));
    if (!jsFrozen.value("ok", false)) return;
    const auto vFrozen = fixture.durableState();
    fixture.m_pMeta->close(); fixture.m_pMeta->open();
    check(fixture.apply(jsFreeze) == jsFrozen && fixture.durableState() == vFrozen, "冻结：重开数据库后的丢响应重试不重复引用");
    const std::string strPin = "training/pin/" + encodeSegment("converted-0") + encodeSegment("2");
    check(workflow::read(*fixture.m_pMeta, strPin).at("referenced_by") == sp::Json::array({strId}), "冻结：版本保留一个引用者");

    const auto jsCreated2 = fixture.apply(fixture.command("snapshot-create", "create-second", {{"members", jsSeed["members"]}}));
    const std::string strId2 = jsCreated2.at("response").at("snapshot_id").get<std::string>();
    sp::Json jsFreeze2 = fixture.command("snapshot-freeze", "freeze-second", {{"snapshot_id", strId2}, {"expected_revision", 1}});
    jsFreeze2["evidence_blobs"] = jsSeed["evidence_blobs"];
    check(fixture.apply(jsFreeze2).value("ok", false), "冻结：第二份清单共享来源");
    check(workflow::read(*fixture.m_pMeta, strPin).at("referenced_by").size() == 2, "冻结：共享版本的引用者不覆盖");
    for (const auto &strSnapshot : {strId, strId2})
        check(fixture.apply(fixture.command("snapshot-withdraw", "withdraw-" + strSnapshot, {{"snapshot_id", strSnapshot}, {"expected_revision", 2}, {"reason", "测试释放"}})).value("ok", false), "清除：停用清单");
    sp::Json jsConfig = workflow::defaultConfig(); jsConfig["purge_retention_days"] = 0;
    fixture.put(workflow::kConfig, jsConfig);
    const sp::Json jsPurge = fixture.command("snapshot-purge", "purge-first", {{"snapshot_id", strId}});
    const auto vBeforePurge = fixture.durableState();
    fixture.m_pMeta->failNextBatchForTest();
    check(fixture.apply(jsPurge).value("storage_failure", false) && fixture.durableState() == vBeforePurge,
          "清除：失败时主记录、证据和共享引用全部保留");
    check(fixture.apply(jsPurge).value("ok", false), "清除：重试成功");
    check(workflow::read(*fixture.m_pMeta, strPin).at("referenced_by") == sp::Json::array({strId2}), "清除：另一清单仍持有 pin");
    fixture.m_pMeta->close(); fixture.m_pMeta->open();
    const auto vPurged = fixture.durableState();
    check(fixture.apply(jsPurge).value("ok", false) && fixture.durableState() == vPurged, "清除：重开后幂等，不重复扣减共享引用");
    check(fixture.apply(fixture.command("snapshot-purge", "purge-second", {{"snapshot_id", strId2}})).value("ok", false), "清除：最后一个清单");
    check(!workflow::versionPinned(*fixture.m_pMeta, "converted-0", 2), "清除：最后一个引用消失才释放 pin");
    check(fixture.m_pMeta->scanGeneric(MetaState::cfMeta(), "training/snapshot-evidence/").empty(), "清除：证据正文随清单删除");
    check(fixture.m_pMeta->scanGeneric(MetaState::cfMeta(), "training/split/").size() == 3 &&
          fixture.m_pMeta->scanGeneric(MetaState::cfMeta(), "training/source-split/").size() == 3, "清除：历史防泄漏归属始终保留");
}

// 曲线附件只作 QC 报告引用：冻结证据必须复制报告指针，但不得导出 sidecar 正文。
//
// 反自证种子把同一个 QC 版本清单里的 sidecar 路径、摘要、大小和独立 blob 一起交给
// 冻结命令；断言冻结后的 QC 清单仍能发现该路径，而 jsFiles/files_index/checksums
// 都没有该文件或正文。此处只证明冻结证据结构，不声称 CLI ZIP 已实际执行。
void testTrainingFreezeCurvesEvidenceIsolation(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "freeze-curves");
    const sp::Json jsSeed = seedTrainingSources(fixture, true);
    const sp::Json &jsBlobs = jsSeed["evidence_blobs"];
    const std::string strCurvePath = jsSeed["curve_path"].get<std::string>();
    const std::string strCurveBlob = jsSeed["curve_blob"].get<std::string>();
    const std::string strCurveBody = jsSeed["curve_body"].get<std::string>();
    const std::string strReportBody = jsSeed["report_body"].get<std::string>();
    const auto optCurveObject = fixture.m_pMeta->getObject(strCurveBlob);
    check(jsBlobs.contains(strCurveBlob) &&
              jsBlobs[strCurveBlob].get<std::string>() == strCurveBody &&
              jsSeed["curve_body"].get<std::string>().find("B3_CURVES_SIDECAR_ONLY") !=
                  std::string::npos &&
              optCurveObject.has_value() &&
              optCurveObject->m_eState == ObjectState::kCommitted &&
              optCurveObject->m_strSha256 == sp::sha256Hex(strCurveBody) &&
              optCurveObject->m_u64Size == strCurveBody.size(),
          "曲线冻结：输入映射与 blob 元数据均含独立 sidecar 正文");
    const auto optQcVersion = fixture.m_pMeta->getPackageVersion("qc-0", 1);
    check(optQcVersion.has_value(), "曲线冻结：QC 结果版本可读");
    sp::Json jsQcVersion = sp::Json::object();
    if (optQcVersion.has_value())
        jsQcVersion = sp::parseJsonStrict(*optQcVersion, "qc version");
    sp::Json jsLiveCurveEntry;
    for (const sp::Json &jsEntry :
         jsQcVersion.value("manifest", sp::Json::object()).value("entries", sp::Json::array()))
        if (jsEntry.value("path", "") == strCurvePath) jsLiveCurveEntry = jsEntry;
    check(!jsLiveCurveEntry.is_null() &&
              jsLiveCurveEntry.value("blob_id", "") == strCurveBlob &&
              jsLiveCurveEntry.value("sha256", "") == sp::sha256Hex(strCurveBody) &&
              jsLiveCurveEntry.value("size", uint64_t{0}) == strCurveBody.size(),
          "曲线冻结：QC 版本清单登记 sidecar 路径、摘要与大小");
    const sp::Json jsCreated = fixture.apply(fixture.command(
        "snapshot-create", "curves-create", {{"members", jsSeed["members"]}}));
    check(jsCreated.value("ok", false), "曲线冻结：创建草稿");
    const std::string strId = jsCreated.at("response").at("snapshot_id").get<std::string>();
    sp::Json jsFreeze = fixture.command("snapshot-freeze", "curves-freeze",
                                        {{"snapshot_id", strId}, {"expected_revision", 1}});
    jsFreeze["evidence_blobs"] = jsBlobs;
    const sp::Json jsFrozen = fixture.apply(jsFreeze);
    check(jsFrozen.value("ok", false), "曲线冻结：合格 3 成员冻结成功");
    if (!jsFrozen.value("ok", false)) return;

    const sp::Json jsFiles = workflow::read(
        *fixture.m_pMeta,
        "training/snapshot-evidence/" + encodeSegment(kProject) + encodeSegment(strId));
    check(jsFiles.is_object() && !jsFiles.empty(), "曲线冻结：证据正文可读");
    check(jsFiles.contains("manifests/qc-0-v1.json"), "曲线冻结：包含冻结的 QC 版本清单");
    const sp::Json jsQcFrozen = sp::parseJsonStrict(
        jsFiles["manifests/qc-0-v1.json"].get<std::string>(), "frozen qc manifest");
    const sp::Json jsQcManifest = jsQcFrozen.value("manifest", sp::Json::object());
    sp::Json jsCurveEntry;
    for (const sp::Json &jsEntry : jsQcManifest.value("entries", sp::Json::array()))
        if (jsEntry.value("path", "") == strCurvePath) jsCurveEntry = jsEntry;
    check(!jsCurveEntry.is_null() &&
              jsCurveEntry.value("blob_id", "") == strCurveBlob &&
              jsCurveEntry.value("sha256", "") == sp::sha256Hex(strCurveBody) &&
              jsCurveEntry.value("size", uint64_t{0}) == strCurveBody.size(),
          "曲线冻结：冻结 QC 清单仍登记 sidecar 路径、摘要与大小");

    check(!jsFiles.contains(strCurvePath), "曲线冻结：证据文件不含 sidecar 路径");
    bool bBodyInFiles = false;
    for (auto iter = jsFiles.begin(); iter != jsFiles.end(); ++iter)
        if (iter.value().is_string() &&
            iter.value().get<std::string>().find("B3_CURVES_SIDECAR_ONLY") != std::string::npos)
            bBodyInFiles = true;
    check(!bBodyInFiles, "曲线冻结：证据正文不含 sidecar 字节");
    const std::string strQcFile = "evidence/converted-0-0-qc.json";
    const sp::Json &jsFilesIndex = jsFrozen.at("response").at("files_index");
    check(jsFilesIndex.is_object() && jsFilesIndex.contains(strQcFile) &&
              !jsFilesIndex.contains(strCurvePath),
          "曲线冻结：files_index 包含 QC 报告但不含 sidecar 路径");
    const std::string strChecksums = jsFiles.contains("checksums.sha256") &&
                                             jsFiles["checksums.sha256"].is_string()
                                         ? jsFiles["checksums.sha256"].get<std::string>()
                                         : std::string();
    check(strChecksums.find("  " + strQcFile + "\n") != std::string::npos &&
              strChecksums.find(strCurvePath) == std::string::npos,
          "曲线冻结：checksums 包含 QC 报告但不含 sidecar 路径");

    check(jsFiles.contains(strQcFile) && jsFiles[strQcFile].is_string() &&
              jsFiles[strQcFile].get<std::string>() == strReportBody,
          "曲线冻结：QC 报告逐字节复制");
    const sp::Json jsCopiedReport = sp::parseJsonStrict(strReportBody, "copied qc report");
    const sp::Json jsCopiedRef = jsCopiedReport.value("curves_ref", sp::Json::object());
    check(jsCopiedRef.value("path", "") == strCurvePath &&
              strReportBody.find("B3_CURVES_SIDECAR_ONLY") == std::string::npos,
          "曲线冻结：报告只含 ref 指针、不含 sidecar 正文");
}
// 审核决定主链与前置守卫：乐观并发、逐项问题确认、退回要求、租约与轮次绑定、
// 非审批动作的状态机边界，以及 apply 期的操作权限门。
void testWorkflowReviewDecisionsAndGuards(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "review-guards");
    const std::string strPackage = "review-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    const sp::Json jsQcRef = {{"report_sha256", "qc-report"}};
    const std::string strLeaseToken = "review-lease";

    struct Seed {
        std::string m_strState = "AWAITING_REVIEW";
        uint64_t m_u64Revision = 3;
        uint64_t m_u64Round = 2;
        std::string m_strMachineDecision;
        int m_nReturnCount = 0;
        std::string m_strAssignee;
        std::string m_strAnnotator;
        bool m_bLease = true;
        sp::Json m_jsIssues = sp::Json::array({{{"issue_id", "issue-1"}, {"severity", "high"}}});
    };
    auto fnSeed = [&](const Seed &seed) {
        sp::Json jsFlow = {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
            {"state", seed.m_strState}, {"revision", seed.m_u64Revision}, {"round", seed.m_u64Round},
            {"annotation_digest", "ann-digest"}, {"qc_ref", jsQcRef}, {"issues", seed.m_jsIssues},
            {"annotator_id", seed.m_strAnnotator}, {"submission_id", "submission-r"}};
        if (!seed.m_strMachineDecision.empty()) jsFlow["machine_decision"] = seed.m_strMachineDecision;
        if (seed.m_nReturnCount > 0) jsFlow["return_count"] = seed.m_nReturnCount;
        if (!seed.m_strAssignee.empty()) jsFlow["assignee_id"] = seed.m_strAssignee;
        fixture.put(strFlowKey, jsFlow);
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = kProject; episode.m_strPackageId = strPackage;
        episode.m_u64EpisodeIndex = 0; episode.m_u64PublishedVersion = 2;
        if (seed.m_bLease) {
            episode.m_strLeaseUserId = fixture.m_strUser;
            episode.m_strLeasePurpose = "review";
            episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
            episode.i64LeaseExpiresMs = kNow + 60000;
        }
        check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
              keyAnnotationEpisode(kProject, strPackage, 0), encodeAnnotationEpisode(episode)),
              "审核夹具：集与租约");
    };
    // Json::array({pair, pair}) 会被当成"数组的数组"；确认项一律显式构造对象。
    auto fnResolution = [](const std::string &strIssue, const std::string &strStatus,
                           const std::string &strReason) {
        sp::Json jsResolution = {{"issue_id", strIssue}, {"status", strStatus}, {"reason", strReason}};
        return jsResolution;
    };
    auto fnInput = [&](const sp::Json &jsOverrides) {
        sp::Json jsInput = {{"package_id", strPackage}, {"episode_index", 0},
            {"expected_revision", 3}, {"round", 2}, {"qc_ref", jsQcRef},
            {"lease_token", strLeaseToken}, {"decision", "ACCEPT"}, {"reason", "复核通过"},
            {"issue_resolutions", sp::Json::array({fnResolution("issue-1", "verified", "已对照画面核实")})}};
        for (auto iter = jsOverrides.begin(); iter != jsOverrides.end(); ++iter) jsInput[iter.key()] = iter.value();
        return jsInput;
    };
    auto fnExpectFail = [&](const sp::Json &jsInput, const std::string &strCode, const std::string &strWhat) {
        const sp::Json jsResult = fixture.apply(fixture.command("review", "review-guard-" + strCode, jsInput));
        check(!jsResult.value("ok", true) && jsResult.value("code", "") == strCode,
              strWhat + "（got " + jsResult.dump() + "）");
    };

    fnSeed({});
    // 失败路径不落盘：同一份种子上依次验证各守卫。
    {
        sp::Json jsNoRevision = fnInput({}); jsNoRevision.erase("expected_revision");
        fnExpectFail(jsNoRevision, "invalid_request", "审核：缺 expected_revision 按非法请求拒绝");
        fnExpectFail(fnInput({{"expected_revision", 4}}), "workflow_conflict", "审核：修订号不匹配是冲突");
        fnExpectFail(fnInput({{"issue_resolutions", sp::Json::array()}}), "invalid_request",
                     "审核：ACCEPT 必须逐项确认问题");
        fnExpectFail(fnInput({{"issue_resolutions", sp::Json::array(
            {fnResolution("issue-1", "verified", "")})}}), "invalid_request",
                     "审核：每项确认必须带依据");
        fnExpectFail(fnInput({{"issue_resolutions", sp::Json::array(
            {fnResolution("issue-other", "verified", "x")})}}), "invalid_request",
                     "审核：确认必须与问题一一对应");
        fnExpectFail(fnInput({{"round", 3}}), "qc_stale", "审核：轮次或检查依据变化须重看结果");
        fnExpectFail(fnInput({{"decision", "RETURN_FOR_EDIT"}}), "invalid_request",
                     "审核：退回必须写修改要求");
    }
    { Seed seed; seed.m_strMachineDecision = "REJECT"; fnSeed(seed); }
    fnExpectFail(fnInput({}), "invalid_state", "审核：机器拒绝的数据不能直接批准");
    { Seed seed; seed.m_bLease = false; fnSeed(seed); }
    fnExpectFail(fnInput({}), "lease_conflict", "审核：未领取审核租约不能判定");

    // 成功链：ACCEPT → APPROVED，审核记录与租约清理一并落盘。
    fnSeed({});
    const sp::Json jsAccepted = fixture.apply(fixture.command("review", "review-accept", fnInput({})));
    check(jsAccepted.value("ok", false), "审核：ACCEPT 成功：" + jsAccepted.dump());
    const sp::Json jsFlowAfter = workflow::read(*fixture.m_pMeta, strFlowKey);
    check(jsFlowAfter.value("state", "") == "APPROVED" && jsFlowAfter.value("revision", 0) == 4,
          "审核：判定后状态与修订号推进");
    check(jsFlowAfter.value("review", sp::Json::object()).value("decision", "") == "ACCEPT"
              && jsFlowAfter.value("review", sp::Json::object()).value("self_review", true) == false,
          "审核：审核记录带判定且自审标记如实");
    const auto optEpisodeRaw = fixture.m_pMeta->getGeneric(MetaState::cfMeta(),
        keyAnnotationEpisode(kProject, strPackage, 0));
    const auto optEpisode = decodeAnnotationEpisode(optEpisodeRaw.value_or("{}"));
    check(optEpisode.has_value() && optEpisode->m_strLeaseUserId.empty() && optEpisode->i64LeaseExpiresMs == 0,
          "审核：判定后租约清空");
    fnExpectFail(fnInput({}), "workflow_conflict", "审核：旧修订号重放按冲突拒绝");

    // 退回链：RETURN_FOR_EDIT → RETURNED；第三次退回升级为待进一步确认。
    fnSeed({});
    const sp::Json jsReturnInput = fnInput({{"decision", "RETURN_FOR_EDIT"},
        {"return_issues", sp::Json::array({{{"reason", "第 12 帧抓取漏标"}}, {{"reason", "结束事件越界"}}})}});
    const sp::Json jsReturned = fixture.apply(fixture.command("review", "review-return", jsReturnInput));
    check(jsReturned.value("ok", false), "退回：成功：" + jsReturned.dump());
    const sp::Json jsFlowReturned = workflow::read(*fixture.m_pMeta, strFlowKey);
    check(jsFlowReturned.value("state", "") == "RETURNED" && jsFlowReturned.value("return_count", 0) == 1
              && jsFlowReturned.value("return_issues", sp::Json::array()).size() == 2
              && !jsFlowReturned.value("return_issues", sp::Json::array())[0].value("issue_id", "").empty(),
          "退回：状态、次数与带编号的修改要求落盘");

    // 第三次判定：审核只接受 AWAITING_REVIEW/NEEDS_CONFIRMATION/APPROVED 三类状态，
    // 退回后的再提交会回到待审核；这里构造"已退回两次、本轮待审核"的现场。
    { Seed seed; seed.m_strState = "AWAITING_REVIEW"; seed.m_u64Revision = 9;
      seed.m_nReturnCount = 2; seed.m_strAnnotator = fixture.m_strUser; fnSeed(seed); }
    const sp::Json jsThirdInput = fnInput({{"expected_revision", 9}, {"decision", "RETURN_FOR_EDIT"},
        {"return_issues", sp::Json::array({{{"reason", "再次退回"}}})}});
    const sp::Json jsThird = fixture.apply(fixture.command("review", "review-third", jsThirdInput));
    check(jsThird.value("ok", false)
              && workflow::read(*fixture.m_pMeta, strFlowKey).value("state", "") == "NEEDS_CONFIRMATION",
          "退回：第三次退回升级为待进一步确认");

    // assign / retry / restore 的状态机边界与原因必填。
    { Seed seed; seed.m_strState = "UNSUBMITTED"; seed.m_u64Revision = 3; fnSeed(seed); }
    check(fixture.apply(fixture.command("assign", "assign-bad-state",
        {{"package_id", strPackage}, {"episode_index", 0}, {"expected_revision", 3},
         {"assignee_id", ""}, {"reason", "转交"}})).value("code", "") == "invalid_state",
        "转交：未退回状态不能转交");
    { Seed seed; seed.m_strState = "RETURNED"; seed.m_u64Revision = 3; fnSeed(seed); }
    check(fixture.apply(fixture.command("assign", "assign-no-reason",
        {{"package_id", strPackage}, {"episode_index", 0}, {"expected_revision", 3},
         {"assignee_id", ""}})).value("code", "") == "invalid_request",
        "转交：必须填写原因");
    check(fixture.apply(fixture.command("assign", "assign-ok",
        {{"package_id", strPackage}, {"episode_index", 0}, {"expected_revision", 3},
         {"assignee_id", ""}, {"reason", "释放给公共待领取"}})).value("ok", false),
        "转交：退回任务可释放认领");
    { Seed seed; seed.m_strState = "APPROVED"; seed.m_u64Revision = 3; fnSeed(seed); }
    check(fixture.apply(fixture.command("retry", "retry-bad-state",
        {{"package_id", strPackage}, {"episode_index", 0}, {"expected_revision", 3}})).value("code", "")
              == "invalid_state", "重试：已通过状态不能重试");
    check(fixture.apply(fixture.command("restore", "restore-bad-state",
        {{"package_id", strPackage}, {"episode_index", 0}, {"expected_revision", 3},
         {"reason", "解除隔离"}})).value("code", "") == "invalid_state",
        "恢复：未隔离数据不能恢复");

    // apply 期权限门：data.read 用户执行 review → forbidden；授 quality.review 后越过权限门。
    const std::string strReader = "review-reader";
    const std::string strReaderSession = sp::sha256Hex("review-reader-session");
    check(sp::parseJsonStrict(applyCommandForTest(fixture.m_engine, cmd::encodeCreateWebUser(
        strReader, strReader, strReader, "unused-hash", strReader, kNow)), "seed reader").value("ok", false),
        "权限门：创建只读用户");
    WebUserProjectRecord grant; grant.m_strUserId = strReader; grant.m_strProjectId = kProject;
    grant.m_jsPermissions = sp::Json::array({"data.read"}); grant.m_bCanWrite = false;
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), keyUserProject(strReader, kProject),
          encodeUserProject(grant)), "权限门：只读授权");
    check(sp::parseJsonStrict(applyCommandForTest(fixture.m_engine, cmd::encodeCreateWebSession(
        strReaderSession, strReader, kProject, "program", "metadata", kNow, kNow + 3600000, "")),
        "seed reader session").value("ok", false), "权限门：只读会话");
    fnSeed({});
    const sp::Json jsDenied = fixture.apply(fixture.commandAs(strReader, strReaderSession,
        "review", "review-denied", fnInput({})));
    check(jsDenied.value("code", "") == "forbidden", "权限门：无审核权限执行 review 被拒");
    grant.m_jsPermissions = sp::Json::array({"data.read", "quality.review"}); grant.m_bCanWrite = true;
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), keyUserProject(strReader, kProject),
          encodeUserProject(grant)), "权限门：补授审核权限");
    const sp::Json jsAllowed = fixture.apply(fixture.commandAs(strReader, strReaderSession,
        "review", "review-allowed", fnInput({})));
    check(jsAllowed.value("code", "") == "lease_conflict",
          "权限门：授予权限后越过权限门（止步于租约校验，不再 forbidden）");

    // R05 自动撤回（cv=9）：退回影响冻结清单时写命令时间；首次撤回不标记重算。
    {
        fnSeed({});
        const std::string strAutoId = "auto-withdraw";
        sp::Json jsSnapshot = {{"schema_version", 1}, {"snapshot_id", strAutoId}, {"project_id", kProject},
            {"state", "FROZEN"}, {"delivery_status", "ACTIVE"}, {"revision", 1},
            {"frozen_members", sp::Json::array({{{"package_id", strPackage}, {"episode_index", 0},
                                                 {"annotation_digest", "ann-digest"}}})},
            {"references", sp::Json::array()}};
        fixture.put(snapshotKeyForTest(strAutoId), jsSnapshot);
        sp::Json jsReturn = fnInput({{"decision", "RETURN_FOR_EDIT"},
            {"return_issues", sp::Json::array({{{"reason", "画面遮挡"}}})}});
        const sp::Json jsAuto = fixture.apply(fixture.commandNew("review", "review-auto-withdraw", jsReturn));
        check(jsAuto.value("ok", false), "自动撤回：cv=9 退回成功（got " + jsAuto.dump() + "）");
        const sp::Json jsAutoSnapshot = workflow::read(*fixture.m_pMeta, snapshotKeyForTest(strAutoId));
        check(jsAutoSnapshot.value("delivery_status", "") == "WITHDRAWN" &&
              jsAutoSnapshot.value("withdrawn_at_ms", int64_t{0}) == kNow,
              "自动撤回：写入命令时间作为保留期起点");
        check(jsAutoSnapshot.value("withdrawals", sp::Json::array()).size() == 1 &&
              !jsAutoSnapshot["withdrawals"][0].value("retention_restarted", true),
              "自动撤回：首次撤回不标记保留期重算");
    }
}

// SR1110-R01：旧错误日志的确定性恢复 + cv=9 配置校验（请求/apply 共用 helper）。
void testQualityConfigValidationAndRecovery(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "config-recovery");
    MetaState *pMeta = metaStateForTest(fixture.m_engine);
    const sp::Json jsBaseline = workflow::read(*fixture.m_pMeta, workflow::kConfig);
    auto fnLegacyConfigCommand = [&](const std::string &strKey, const std::string &strField,
                                     const sp::Json &jsValue) {
        sp::Json jsConfig = sp::Json::object();
        jsConfig[strField] = jsValue;
        sp::Json jsInput = sp::Json::object();
        jsInput["config"] = jsConfig;
        return fixture.command("config-update", strKey, jsInput);
    };

    // 1) 恢复水位落盘失败：不得确认该日志已施加；重试后确定性拒绝并把解释版本落到 9。
    const sp::Json jsLegacyBad = fnLegacyConfigCommand("cfg-legacy-unconfirmed", "qc_config_version", 123);
    pMeta->failNextCommandVersionWriteForTest();
    const sp::Json jsUnconfirmed = fixture.apply(jsLegacyBad);
    check(jsUnconfirmed.value("storage_failure", false), "配置恢复：水位落盘失败不确认已施加");
    check(pMeta->maxCommandVersion() < cmd::kQualityWorkflowSafetyCommandVersion,
          "配置恢复：失败时不虚抬已应用版本");
    const sp::Json jsRecovered = fixture.apply(jsLegacyBad);
    check(jsRecovered.value("code", "") == "invalid_request" && !jsRecovered.value("apply_halted", false),
          "配置恢复：旧类型错误确定性拒绝且不 halt");
    check(pMeta->maxCommandVersion() == cmd::kQualityWorkflowSafetyCommandVersion,
          "配置恢复：旧错误命令的最低解释版本落盘为 9");
    check(workflow::read(*fixture.m_pMeta, workflow::kConfig) == jsBaseline,
          "配置恢复：拒绝分支不写配置");
    check(fixture.apply(jsLegacyBad) == jsRecovered, "配置恢复：重放幂等且不回退水位");

    // 2) 五个字符串字段 × 五类错误值：旧日志中会抛异常的窄形状逐项覆盖。
    int nSeq = 0;
    for (const char *szField : {"qc_config_version", "qc_rule_version", "extractor_version",
                                "ontology_version", "robot_profile_version"}) {
        for (const sp::Json &jsValue : std::vector<sp::Json>{123, true, nullptr, sp::Json::array(), sp::Json::object()}) {
            const sp::Json jsResult = fixture.apply(
                fnLegacyConfigCommand("cfg-legacy-" + std::to_string(++nSeq), szField, jsValue));
            check(jsResult.value("code", "") == "invalid_request" && !jsResult.value("apply_halted", false),
                  std::string("配置恢复：旧错误形状逐字段拒绝（") + szField + "）");
        }
    }

    // 3) 旧日志中原本合法的输入仍走旧语义。
    sp::Json jsOldValid = sp::Json::object(); jsOldValid["qc_rule_version"] = "qc_v2.9";
    sp::Json jsOldInput = sp::Json::object(); jsOldInput["config"] = jsOldValid;
    check(fixture.apply(fixture.command("config-update", "cfg-legacy-valid", jsOldInput)).value("ok", false),
          "配置恢复：旧合法补丁仍按旧语义成功");

    // 4) cv=9 新语义：白名单、类型/范围与跨字段约束。
    auto fnNewConfig = [&](const std::string &strKey, const sp::Json &jsPatch) {
        sp::Json jsInput = sp::Json::object(); jsInput["config"] = jsPatch;
        return fixture.apply(fixture.commandNew("config-update", strKey, jsInput));
    };
    auto fnExpectInvalid = [&](const sp::Json &jsPatch, const std::string &strWhat) {
        const sp::Json jsResult = fnNewConfig("cfg-new-" + std::to_string(++nSeq), jsPatch);
        check(jsResult.value("code", "") == "invalid_request" && !jsResult.value("apply_halted", false),
              strWhat + "（got " + jsResult.dump() + "）");
    };
    { sp::Json jsPatch = sp::Json::object(); jsPatch["unknown_field"] = "x"; fnExpectInvalid(jsPatch, "cv=9：未知字段拒绝"); }
    { sp::Json jsTpl = sp::Json::object(); jsTpl["tpl"] = 1;
      sp::Json jsPatch = sp::Json::object(); jsPatch["template_versions"] = jsTpl;
      fnExpectInvalid(jsPatch, "cv=9：模板值必须是非空字符串"); }
    { sp::Json jsPatch = sp::Json::object(); jsPatch["template_versions"] = sp::Json::object();
      fnExpectInvalid(jsPatch, "cv=9：模板对象不能为空"); }
    { sp::Json jsPatch = sp::Json::object(); jsPatch["qc_rule_version"] = "";
      fnExpectInvalid(jsPatch, "cv=9：版本字段不能为空"); }
    { sp::Json jsPatch = sp::Json::object(); jsPatch["qc_config_version"] = "unsupported_v9";
      fnExpectInvalid(jsPatch, "cv=9：不支持的配置版本拒绝"); }
    for (const sp::Json &jsValue : std::vector<sp::Json>{0, -1, 1.5, true}) {
        sp::Json jsPatch = sp::Json::object(); jsPatch["evidence_max_file_bytes"] = jsValue;
        fnExpectInvalid(jsPatch, "cv=9：证据上限必须为正整数");
    }
    { sp::Json jsPatch = sp::Json::object(); jsPatch["purge_retention_days"] = -1;
      fnExpectInvalid(jsPatch, "cv=9：保留期不能为负"); }
    { sp::Json jsPatch = sp::Json::object(); jsPatch["purge_retention_days"] = 1.5;
      fnExpectInvalid(jsPatch, "cv=9：保留期不接受浮点"); }
    { sp::Json jsPatch = sp::Json::object(); jsPatch["evidence_max_file_bytes"] = 10;
      jsPatch["evidence_max_total_bytes"] = 5;
      fnExpectInvalid(jsPatch, "cv=9：单文件上限不能大于总上限"); }
    { sp::Json jsPatch = sp::Json::object(); jsPatch["purge_retention_days"] = 1e300;
      fnExpectInvalid(jsPatch, "cv=9：保留期溢出上限拒绝"); }

    sp::Json jsValid = sp::Json::object();
    jsValid["evidence_max_file_bytes"] = 1024;
    jsValid["evidence_max_total_bytes"] = 2048;
    jsValid["purge_retention_days"] = 0;
    sp::Json jsTpl = sp::Json::object(); jsTpl["pick_place_single_arm"] = "tpl_v2";
    jsValid["template_versions"] = jsTpl;
    const sp::Json jsApplied = fnNewConfig("cfg-new-valid", jsValid);
    check(jsApplied.value("ok", false), "cv=9：合法补丁落库（got " + jsApplied.dump() + "）");
    const sp::Json jsStored = workflow::read(*fixture.m_pMeta, workflow::kConfig);
    check(jsStored.value("evidence_max_file_bytes", 0ULL) == 1024 &&
          jsStored.value("evidence_max_total_bytes", 0ULL) == 2048 &&
          jsStored.value("purge_retention_days", -1) == 0 &&
          jsStored.value("updated_by", "") == fixture.m_strUser,
          "cv=9：配置与 updated_by 同批写入");
    check(pMeta->maxCommandVersion() == cmd::kQualityWorkflowSafetyCommandVersion,
          "cv=9：合法写请求维持解释版本 9");
}

// SR1110-R02：清单身份保护独立于幂等 TTL（创建/重放/purge/矛盾）。
void testTrainingSnapshotIdentityProtection(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "snapshot-identity");
    auto fnCreateInput = [](const sp::Json &jsMembers) {
        sp::Json jsInput = sp::Json::object();
        jsInput["members"] = jsMembers;
        return jsInput;
    };
    const sp::Json jsCreateInput = fnCreateInput(sp::Json::array());
    const sp::Json jsCreated = fixture.apply(fixture.commandNew("snapshot-create", "identity-create", jsCreateInput));
    check(jsCreated.value("ok", false), "身份保护：cv=9 创建成功");
    const std::string strId = jsCreated.at("response").at("snapshot_id").get<std::string>();
    const std::string strMainKey = snapshotKeyForTest(strId);
    const std::string strIdentityKey = workflow::snapshotIdentityKey(kProject, strId);
    const sp::Json jsIdentity = workflow::read(*fixture.m_pMeta, strIdentityKey);
    check(jsIdentity.value("lifecycle", "") == "RESERVED" && jsIdentity.value("snapshot_id", "") == strId &&
          jsIdentity.value("project_id", "") == kProject,
          "身份保护：创建同批写入 RESERVED 身份");
    check(jsIdentity.value("create_fingerprint", "") == sp::sha256Hex(sp::dumpJson(jsCreateInput)),
          "身份保护：身份记录保存创建指纹");

    const auto vCreated = fixture.durableState();
    check(fixture.apply(fixture.commandNew("snapshot-create", "identity-create", jsCreateInput)) == jsCreated &&
          fixture.durableState() == vCreated, "身份保护：缓存尚在时回放首次响应");

    // 用正常 delete_idempotency 命令回收创建缓存（模拟 TTL/GC）。
    const sp::Json jsDeleted = sp::parseJsonStrict(
        applyCommandForTest(fixture.m_engine,
            cmd::encodeDeleteIdempotency(kProject, "identity-create", kNow)), "delete idempotency");
    check(jsDeleted.value("ok", false), "身份保护：幂等缓存回收成功");
    const auto vExpired = fixture.durableState();

    const sp::Json jsExists = fixture.apply(fixture.commandNew("snapshot-create", "identity-create", jsCreateInput));
    check(jsExists.value("code", "") == "snapshot_exists" &&
          jsExists.value("response", sp::Json::object()).value("snapshot_id", "") == strId,
          "身份保护：缓存回收后同键重发返回 409 snapshot_exists");
    check(fixture.durableState() == vExpired, "身份保护：拒绝分支完全不变（主记录/证据/pin/身份）");

    const sp::Json jsDifferentBody = fixture.apply(fixture.commandNew("snapshot-create", "identity-create",
        fnCreateInput(sp::Json::array({{{"package_id", "pkg"}, {"episode_index", 0}}}))));
    check(jsDifferentBody.value("code", "") == "idempotency_conflict",
          "身份保护：可确认的创建指纹不符返回 409 idempotency_conflict");
    check(fixture.durableState() == vExpired, "身份保护：指纹冲突不写任何键");

    // 模拟随后冻结，再走 cv=9 撤回与 purge；身份记录同批转 PURGED 并保留。
    sp::Json jsFrozen = workflow::read(*fixture.m_pMeta, strMainKey);
    jsFrozen["state"] = "FROZEN"; jsFrozen["delivery_status"] = "ACTIVE"; jsFrozen["revision"] = 2;
    fixture.put(strMainKey, jsFrozen);
    sp::Json jsWithdrawInput = sp::Json::object();
    jsWithdrawInput["snapshot_id"] = strId; jsWithdrawInput["expected_revision"] = 2; jsWithdrawInput["reason"] = "身份测试";
    const sp::Json jsWithdrawn = fixture.apply(fixture.commandNew("snapshot-withdraw", "identity-withdraw", jsWithdrawInput));
    check(jsWithdrawn.value("ok", false) &&
          workflow::read(*fixture.m_pMeta, strMainKey).value("withdrawn_at_ms", int64_t{0}) == kNow,
          "身份保护/撤回：cv=9 撤回写入确定性时间");
    sp::Json jsRetention = workflow::defaultConfig(); jsRetention["purge_retention_days"] = 0;
    fixture.put(workflow::kConfig, jsRetention);
    sp::Json jsPurgeInput = sp::Json::object(); jsPurgeInput["snapshot_id"] = strId;
    check(fixture.apply(fixture.commandNew("snapshot-purge", "identity-purge", jsPurgeInput)).value("ok", false),
          "身份保护：cv=9 purge 成功");
    check(workflow::read(*fixture.m_pMeta, strMainKey).empty(), "身份保护：purge 删除主记录");
    const sp::Json jsPurgedIdentity = workflow::read(*fixture.m_pMeta, strIdentityKey);
    check(jsPurgedIdentity.value("lifecycle", "") == "PURGED", "身份保护：purge 同批保留 PURGED 身份");
    const sp::Json jsAfterPurge = fixture.apply(fixture.commandNew("snapshot-create", "identity-create", jsCreateInput));
    check(jsAfterPurge.value("code", "") == "snapshot_purged",
          "身份保护：已清除 ID 同键重发返回 410 snapshot_purged");

    // 身份与主记录矛盾：保留现场、禁止用创建覆盖修复。
    auto fnIdForKey = [](const std::string &strKey) { return sp::sha256Hex(strKey).substr(0, 32); };
    {
        const std::string strKey = "identity-reserved-only";
        const std::string strReservedId = fnIdForKey(strKey);
        fixture.put(workflow::snapshotIdentityKey(kProject, strReservedId),
            {{"schema_version", 1}, {"project_id", kProject}, {"snapshot_id", strReservedId},
             {"create_fingerprint", nullptr}, {"lifecycle", "RESERVED"}});
        check(fixture.apply(fixture.commandNew("snapshot-create", strKey, fnCreateInput(sp::Json::array()))).value("code", "") ==
                  "snapshot_identity_inconsistent",
              "身份保护：RESERVED 身份但主记录缺失判定不一致");
    }
    {
        const std::string strKey = "identity-purged-with-main";
        const std::string strPurgedId = fnIdForKey(strKey);
        fixture.put(workflow::snapshotIdentityKey(kProject, strPurgedId),
            {{"schema_version", 1}, {"project_id", kProject}, {"snapshot_id", strPurgedId},
             {"create_fingerprint", nullptr}, {"lifecycle", "PURGED"}});
        fixture.put(snapshotKeyForTest(strPurgedId),
            {{"schema_version", 1}, {"snapshot_id", strPurgedId}, {"project_id", kProject},
             {"state", "DRAFT"}, {"revision", 1}, {"members", sp::Json::array()}});
        check(fixture.apply(fixture.commandNew("snapshot-create", strKey, fnCreateInput(sp::Json::array()))).value("code", "") ==
                  "snapshot_identity_inconsistent",
              "身份保护：PURGED 身份与主记录同时存在判定不一致");
    }

    // 旧清单首次 cv=9 purge：生成 PURGED 身份，未知创建指纹显式 null。
    {
        const std::string strLegacyId = "legacy-no-identity";
        fixture.put(snapshotKeyForTest(strLegacyId),
            {{"schema_version", 1}, {"snapshot_id", strLegacyId}, {"project_id", kProject},
             {"state", "FROZEN"}, {"delivery_status", "WITHDRAWN"}, {"revision", 2},
             {"members", sp::Json::array()}, {"withdrawn_at_ms", kNow - 1000},
             {"created_by", "legacy"}, {"created_at", "2026-01-01T00:00:00Z"},
             {"references", sp::Json::array()}});
        sp::Json jsLegacyPurge = sp::Json::object(); jsLegacyPurge["snapshot_id"] = strLegacyId;
        check(fixture.apply(fixture.commandNew("snapshot-purge", "legacy-purge", jsLegacyPurge)).value("ok", false),
              "身份保护：旧清单 cv=9 purge 成功");
        const sp::Json jsLegacyIdentity = workflow::read(*fixture.m_pMeta,
                                                         workflow::snapshotIdentityKey(kProject, strLegacyId));
        check(jsLegacyIdentity.value("lifecycle", "") == "PURGED" &&
              jsLegacyIdentity["create_fingerprint"].is_null() &&
              jsLegacyIdentity["create_key_sha256"].is_null(),
              "身份保护：旧清单 purge 生成未知指纹的 PURGED 身份");
    }
}

// SR1110-R05：统一撤回时间与保留期（重复撤回、历史补录、purge 边界、落盘失败）。
void testWithdrawTimeAndRetentionSemantics(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "withdraw-time");
    // 保留期边界需要跨越数天：为管理员建立长有效期会话（默认夹具会话只有 1 小时）。
    const std::string strLongSession = sp::sha256Hex("ws-withdraw-time-long");
    check(sp::parseJsonStrict(applyCommandForTest(fixture.m_engine, cmd::encodeCreateWebSession(
        strLongSession, fixture.m_strUser, "", "browser", "metadata,transfer", kNow,
        kNow + 30LL * 86400000, sp::sha256Hex("csrf-withdraw-time"))), "long session").value("ok", false),
        "撤回夹具：长有效期管理员会话");
    fixture.m_strSession = strLongSession;
    auto fnSeedFrozen = [&](const std::string &strId, const sp::Json &jsOverrides) {
        sp::Json jsSnapshot = {{"schema_version", 1}, {"snapshot_id", strId}, {"project_id", kProject},
            {"state", "FROZEN"}, {"delivery_status", "ACTIVE"}, {"revision", 1},
            {"members", sp::Json::array()}, {"created_by", fixture.m_strUser},
            {"created_at", "2026-05-01T00:00:00Z"}, {"references", sp::Json::array()}};
        for (auto iter = jsOverrides.begin(); iter != jsOverrides.end(); ++iter)
            jsSnapshot[iter.key()] = iter.value();
        fixture.put(snapshotKeyForTest(strId), jsSnapshot);
    };
    auto fnWithdraw = [&](const std::string &strId, const std::string &strKey, uint64_t u64Revision,
                          int64_t i64Now) {
        sp::Json jsInput = sp::Json::object();
        jsInput["snapshot_id"] = strId; jsInput["expected_revision"] = u64Revision; jsInput["reason"] = "停用";
        sp::Json jsCmd = fixture.commandNew("snapshot-withdraw", strKey, jsInput);
        jsCmd["now_ms"] = i64Now;
        return fixture.apply(jsCmd);
    };
    auto fnPurge = [&](const std::string &strId, const std::string &strKey, int64_t i64Now) {
        sp::Json jsInput = sp::Json::object(); jsInput["snapshot_id"] = strId;
        sp::Json jsCmd = fixture.commandNew("snapshot-purge", strKey, jsInput);
        jsCmd["now_ms"] = i64Now;
        return fixture.apply(jsCmd);
    };

    // 首次撤回写命令时间；重复撤回保留原时间且不重置保留期。
    fnSeedFrozen("withdraw-repeat", sp::Json::object());
    const sp::Json jsFirstWithdraw = fnWithdraw("withdraw-repeat", "w-first", 1, kNow);
    check(jsFirstWithdraw.value("ok", false), "撤回：首次成功（got " + jsFirstWithdraw.dump() + "）");
    check(workflow::read(*fixture.m_pMeta, snapshotKeyForTest("withdraw-repeat")).value("withdrawn_at_ms", int64_t{0}) == kNow,
          "撤回：首次写命令时间");
    const sp::Json jsSecondWithdraw = fnWithdraw("withdraw-repeat", "w-second", 2, kNow + 86400000);
    check(jsSecondWithdraw.value("ok", false), "撤回：重复撤回成功（got " + jsSecondWithdraw.dump() + "）");
    const sp::Json jsSecond = workflow::read(*fixture.m_pMeta, snapshotKeyForTest("withdraw-repeat"));
    check(jsSecond.value("withdrawn_at_ms", int64_t{0}) == kNow, "撤回：重复撤回不重置保留期");
    check(jsSecond.value("withdrawals", sp::Json::array()).size() == 2 &&
          !jsSecond["withdrawals"][1].value("retention_restarted", true),
          "撤回：历史记录标记不重算保留期");

    // 已 WITHDRAWN 但时间缺失：按本次命令时间保守补录并标记重新起算。
    fnSeedFrozen("withdraw-missing", {{"delivery_status", "WITHDRAWN"}, {"revision", 2}});
    check(fnWithdraw("withdraw-missing", "w-missing", 2, kNow + 5000).value("ok", false),
          "撤回：缺失时间补录成功");
    const sp::Json jsBackfill = workflow::read(*fixture.m_pMeta, snapshotKeyForTest("withdraw-missing"));
    check(jsBackfill.value("withdrawn_at_ms", int64_t{0}) == kNow + 5000 &&
          jsBackfill["withdrawals"][0].value("retention_restarted", false),
          "撤回：缺失时间按命令时间起算");

    // 保留期与时钟边界。
    sp::Json jsOneDay = workflow::defaultConfig(); jsOneDay["purge_retention_days"] = 1;
    fixture.put(workflow::kConfig, jsOneDay);
    fnSeedFrozen("purge-before", {{"delivery_status", "WITHDRAWN"}, {"revision", 2}, {"withdrawn_at_ms", kNow}});
    const sp::Json jsPurgeBefore = fnPurge("purge-before", "p-before", kNow + 86399999);
    check(jsPurgeBefore.value("code", "") == "invalid_state",
          "purge：到期前拒绝（got " + jsPurgeBefore.dump() + "）");
    fnSeedFrozen("purge-equal", {{"delivery_status", "WITHDRAWN"}, {"revision", 2}, {"withdrawn_at_ms", kNow}});
    const sp::Json jsPurgeEqual = fnPurge("purge-equal", "p-equal", kNow + 86400000);
    check(jsPurgeEqual.value("ok", false), "purge：等于到期允许（got " + jsPurgeEqual.dump() + "）");
    fnSeedFrozen("purge-clock", {{"delivery_status", "WITHDRAWN"}, {"revision", 2},
                                 {"withdrawn_at_ms", kNow + 10000}});
    check(fnPurge("purge-clock", "p-clock", kNow).value("code", "") == "invalid_state",
          "purge：时钟倒退拒绝");
    fnSeedFrozen("purge-missing", {{"delivery_status", "WITHDRAWN"}, {"revision", 2}});
    check(fnPurge("purge-missing", "p-missing", kNow).value("code", "") == "invalid_state",
          "purge：时间缺失按未到期处理");
    sp::Json jsZero = workflow::defaultConfig(); jsZero["purge_retention_days"] = 0;
    fixture.put(workflow::kConfig, jsZero);
    fnSeedFrozen("purge-zero", {{"delivery_status", "WITHDRAWN"}, {"revision", 2}, {"withdrawn_at_ms", kNow}});
    check(fnPurge("purge-zero", "p-zero", kNow).value("ok", false), "purge：保留期 0 立即可清除");

    // WriteBatch 失败：不产生半状态，重试成功。
    fnSeedFrozen("purge-fail", {{"delivery_status", "WITHDRAWN"}, {"revision", 2}, {"withdrawn_at_ms", kNow}});
    const auto vBefore = fixture.durableState();
    fixture.m_pMeta->failNextBatchForTest();
    check(fnPurge("purge-fail", "p-fail", kNow).value("storage_failure", false) &&
          fixture.durableState() == vBefore, "purge：落盘失败整体不落盘");
    check(fnPurge("purge-fail", "p-fail", kNow).value("ok", false), "purge：重试成功");
}

// 不可变项目质量配置与项目激活（cv=10，§4.1）。
//
// - 配置：结构校验、规范化摘要与 ID、同内容幂等、不同内容新 ID、已存在 ID 不覆盖。
// - 激活：expected_revision CAS、启用要求配置存在且摘要一致、暂停只翻转开关。
void testQualityProjectConfigAndActivation(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "project-quality");
    auto fnConfig = [] {
        return sp::Json{{"mode", "annotated_multimodal_v1"},
                        {"rules_version", "rules_v1"},
                        {"extractor_version", "extractor_v1"},
                        {"report_schema_version", "2"},
                        {"mapping_version", "mapping_v1"},
                        {"labels", sp::Json::array({{{"label_id", "pick"}, {"name", "抓取"}},
                                                    {{"label_id", "place"}, {"name", "放置"}}})},
                        {"layout", {{"cameras", sp::Json::array(
                                         {{{"role", "top"}, {"file", "observation.images.top"}},
                                          {{"role", "left"}, {"file", "observation.images.left"}}})},
                                    {"arms", {{"left", "left_arm"}, {"right", "right_arm"}}},
                                    {"grippers", sp::Json::object()}}},
                        {"robot", {{"version", "robot02_v3"}, {"joint_unit", "radian"}}},
                        {"time", {{"clock_source", "host"}}},
                        {"thresholds", {{"candidate", 0.5}}},
                        {"training", {{"camera_usage", "all"}}},
                        {"evidence", {{"chunk_bytes", 1048576}}}};
    };
    const auto fnCreate = [&](const sp::Json &jsConfig, const std::string &strKey,
                              const std::string &strCreatedAt,
                              const std::string &strFingerprintSeed) {
        return fixture.apply(sp::parseJsonStrict(
            cmd::encodeCreateQualityProjectConfig(kProject, jsConfig, fixture.m_strUser,
                                                  fixture.m_strSession, strCreatedAt, kNow,
                                                  kProject, strKey, strFingerprintSeed),
            "create config command"));
    };
    const auto fnActivate = [&](uint64_t u64Revision, bool bEnabled, const std::string &strConfigId,
                                const std::string &strDigest, const std::string &strKey) {
        return fixture.apply(sp::parseJsonStrict(
            cmd::encodeSetQualityProjectActivation(
                kProject, u64Revision, bEnabled, strConfigId, strDigest, fixture.m_strUser,
                fixture.m_strSession, "2026-05-28T00:00:00Z", kNow, kProject, strKey,
                "fp-" + strKey),
            "activation command"));
    };
    const auto fnCountConfigs = [&] {
        return fixture.m_pMeta->scanGeneric(MetaState::cfMeta(),
                                            workflow::projectConfigPrefix(kProject)).size();
    };

    // 结构校验：缺必需字段、固定取值不符、布局非法一律 422（invalid_request），且不落记录。
    {
        const sp::Json jsValid = fnConfig();
        std::vector<std::pair<const char *, sp::Json>> vInvalid;
        for (const char *szField : {"mode", "rules_version", "extractor_version",
                                    "report_schema_version", "mapping_version", "labels",
                                    "layout", "robot", "time", "thresholds", "training",
                                    "evidence"}) {
            sp::Json jsMissing = jsValid;
            jsMissing.erase(szField);
            vInvalid.emplace_back(szField, jsMissing);
        }
        sp::Json jsBadMode = jsValid; jsBadMode["mode"] = "legacy_v0";
        vInvalid.emplace_back("mode", jsBadMode);
        sp::Json jsBadReport = jsValid; jsBadReport["report_schema_version"] = "3";
        vInvalid.emplace_back("report_schema_version", jsBadReport);
        sp::Json jsEmptyLabels = jsValid; jsEmptyLabels["labels"] = "pick";
        vInvalid.emplace_back("labels", jsEmptyLabels);
        sp::Json jsDupLabel = jsValid;
        jsDupLabel["labels"] = sp::Json::array({{{"label_id", "pick"}, {"name", "抓取"}},
                                                {{"label_id", "pick"}, {"name", "放置"}}});
        vInvalid.emplace_back("labels.label_id", jsDupLabel);
        sp::Json jsNoName = jsValid;
        jsNoName["labels"] = sp::Json::array({{{"label_id", "pick"}}});
        vInvalid.emplace_back("labels.name", jsNoName);
        sp::Json jsNoCameras = jsValid; jsNoCameras["layout"]["cameras"] = sp::Json::array();
        vInvalid.emplace_back("layout.cameras", jsNoCameras);
        sp::Json jsFourCameras = jsValid;
        jsFourCameras["layout"]["cameras"] = sp::Json::array(
            {{{"role", "a"}, {"file", "f"}}, {{"role", "b"}, {"file", "f"}},
             {{"role", "c"}, {"file", "f"}}, {{"role", "d"}, {"file", "f"}}});
        vInvalid.emplace_back("layout.cameras", jsFourCameras);
        sp::Json jsDupRole = jsValid;
        jsDupRole["layout"]["cameras"] = sp::Json::array(
            {{{"role", "top"}, {"file", "f"}}, {{"role", "top"}, {"file", "g"}}});
        vInvalid.emplace_back("layout.cameras.role", jsDupRole);
        sp::Json jsNoFile = jsValid;
        jsNoFile["layout"]["cameras"] = sp::Json::array({{{"role", "top"}}});
        vInvalid.emplace_back("layout.cameras.file", jsNoFile);
        sp::Json jsBadArms = jsValid; jsBadArms["layout"]["arms"] = "left";
        vInvalid.emplace_back("layout.arms", jsBadArms);
        sp::Json jsBadRobot = jsValid; jsBadRobot["robot"] = "robot02_v3";
        vInvalid.emplace_back("robot", jsBadRobot);

        const size_t nBefore = fnCountConfigs();
        for (const auto &[strName, jsBad] : vInvalid) {
            const sp::Json jsResult = fnCreate(jsBad, "bad-" + std::string(strName), "2026-05-28T00:00:00Z", "bad");
            check(!jsResult.value("ok", true) && jsResult.value("code", "") == "invalid_request",
                  std::string("项目配置校验：") + strName + " 非法返回 invalid_request（got " +
                      jsResult.dump() + "）");
        }
        check(fnCountConfigs() == nBefore, "项目配置校验：非法配置不写任何记录");
    }

    // 规范化摘要与 ID：config_id = canonical JSON 的 SHA-256 前 32 位。
    const sp::Json jsConfig = fnConfig();
    const sp::Json jsCreated = fnCreate(jsConfig, "create-1", "2026-05-28T00:00:00Z", "fp-create-1");
    check(jsCreated.value("ok", false), "项目配置：合法配置创建成功（got " + jsCreated.dump() + "）");
    const sp::Json jsRecord = jsCreated.value("response", sp::Json::object());
    const std::string strDigest = sp::sha256Hex(sp::canonicalJson(jsConfig));
    const std::string strConfigId = strDigest.substr(0, 32);
    check(jsRecord.value("config_id", "") == strConfigId &&
              jsRecord.value("config_digest", "") == strDigest,
          "项目配置：config_id 取规范化摘要前 32 位，config_digest 为完整摘要");
    check(workflow::projectConfigId(jsConfig) == strConfigId &&
              workflow::projectConfigDigest(jsConfig) == strDigest,
          "项目配置：helper 与 apply 使用同一规范化摘要");
    check(fixture.m_pMeta
              ->getGeneric(MetaState::cfMeta(),
                           workflow::projectConfigKey(kProject, strConfigId))
              .has_value(),
          "项目配置：记录写在 quality/project-config/<project>/<config_id>");
    check(jsRecord.value("created_at", "") == "2026-05-28T00:00:00Z" &&
              jsRecord.value("created_by", "") == fixture.m_strUser,
          "项目配置：创建时间与操作者来自命令");

    // 同内容重复创建幂等：返回首次记录，创建时间不被后续命令覆盖。
    const sp::Json jsReplay = fnCreate(jsConfig, "create-2", "2026-06-01T00:00:00Z", "fp-create-2");
    check(jsReplay.value("ok", false) && jsReplay.value("response", sp::Json::object()) == jsRecord,
          "项目配置：同内容重复创建返回同一记录（ID 与创建时间不变）");
    check(fnCountConfigs() == 1, "项目配置：同内容重复创建不新增记录");

    // 不同内容得到新 ID。
    sp::Json jsOther = jsConfig;
    jsOther["rules_version"] = "rules_v2";
    const sp::Json jsCreatedOther = fnCreate(jsOther, "create-3", "2026-05-28T00:00:00Z", "fp-create-3");
    check(jsCreatedOther.value("ok", false), "项目配置：不同配置创建成功");
    const std::string strOtherId =
        jsCreatedOther.value("response", sp::Json::object()).value("config_id", "");
    check(!strOtherId.empty() && strOtherId != strConfigId,
          "项目配置：不同内容得到新 config_id");
    check(fnCountConfigs() == 2, "项目配置：不同内容新增记录");

    // 允许空标签数组：结构合法即可创建（语义不足由 Worker 输出证据并进入 REVIEW）。
    sp::Json jsEmptyLabelSet = jsConfig;
    jsEmptyLabelSet["labels"] = sp::Json::array();
    const sp::Json jsCreatedEmpty =
        fnCreate(jsEmptyLabelSet, "create-4", "2026-05-28T00:00:00Z", "fp-create-4");
    check(jsCreatedEmpty.value("ok", false), "项目配置：空标签数组允许创建");

    // 激活 CAS：首次启用、同编号重放、修订号不匹配、暂停与恢复。
    const sp::Json jsActivate = fnActivate(0, true, strConfigId, strDigest, "active-1");
    check(jsActivate.value("ok", false), "项目激活：首次启用成功（got " + jsActivate.dump() + "）");
    const sp::Json jsActive = jsActivate.value("response", sp::Json::object());
    check(jsActive.value("enabled", false) && jsActive.value("revision", 0) == 1 &&
              jsActive.value("config_id", "") == strConfigId &&
              jsActive.value("config_digest", "") == strDigest,
          "项目激活：启用记录带配置引用且 revision=1");
    check(fixture.m_pMeta
              ->getGeneric(MetaState::cfMeta(), workflow::activationKey(kProject))
              .has_value(),
          "项目激活：记录写在 quality/activation/<project>");
    // 同一幂等编号重放：返回首次结果，不因 CAS 已前进而报冲突。
    const sp::Json jsActivateReplay = fnActivate(0, true, strConfigId, strDigest, "active-1");
    check(jsActivateReplay.value("ok", false) && jsActivateReplay == jsActivate,
          "项目激活：同一幂等编号重放返回首次结果");
    // 修订号不匹配 -> workflow_conflict（HTTP 409）。
    const sp::Json jsConflict = fnActivate(0, false, "", "", "active-2");
    check(!jsConflict.value("ok", true) && jsConflict.value("code", "") == "workflow_conflict",
          "项目激活：expected_revision 不匹配返回 workflow_conflict");
    // 启用不存在的配置 -> not_found（HTTP 404）。
    const sp::Json jsMissingConfig = fnActivate(1, true, std::string(32, 'a'), strDigest, "active-3");
    check(!jsMissingConfig.value("ok", true) && jsMissingConfig.value("code", "") == "not_found",
          "项目激活：启用不存在的配置返回 not_found");
    const sp::Json jsMissingConfig2 = fnActivate(1, true, strConfigId, std::string(64, 'b'), "active-4");
    check(!jsMissingConfig2.value("ok", true) &&
              jsMissingConfig2.value("code", "") == "invalid_request",
          "项目激活：摘要与所选配置不符返回 invalid_request");
    // 暂停只翻转开关：保留配置引用，修订号递增。
    const sp::Json jsPaused = fnActivate(1, false, "", "", "active-5");
    check(jsPaused.value("ok", false), "项目激活：暂停成功");
    const sp::Json jsPausedRecord = jsPaused.value("response", sp::Json::object());
    check(!jsPausedRecord.value("enabled", true) && jsPausedRecord.value("revision", 0) == 2 &&
              jsPausedRecord.value("config_id", "") == strConfigId &&
              jsPausedRecord.value("config_digest", "") == strDigest,
          "项目激活：暂停只改 enabled，保留配置引用并递增 revision");
    // 恢复启用：仍需配置摘要一致。
    const sp::Json jsResumed = fnActivate(2, true, strConfigId, strDigest, "active-6");
    check(jsResumed.value("ok", false) &&
              jsResumed.value("response", sp::Json::object()).value("revision", 0) == 3,
          "项目激活：按新修订号恢复启用");
    // 缺 expected_revision：手写命令（绕过编码器）必须被 apply 拒绝。
    {
        sp::Json jsRaw = sp::parseJsonStrict(
            cmd::encodeSetQualityProjectActivation(
                kProject, 0, false, "", "", fixture.m_strUser, fixture.m_strSession,
                "2026-05-28T00:00:00Z", kNow, kProject, "active-7", "fp-active-7"),
            "raw activation");
        jsRaw.erase("expected_revision");
        const sp::Json jsResult = fixture.apply(jsRaw);
        check(!jsResult.value("ok", true) && jsResult.value("code", "") == "invalid_request",
              "项目激活：缺少 expected_revision 返回 invalid_request");
    }
    // 缺 enabled：同样拒绝，不能默认为暂停。
    {
        sp::Json jsRaw = sp::parseJsonStrict(
            cmd::encodeSetQualityProjectActivation(
                kProject, 3, false, "", "", fixture.m_strUser, fixture.m_strSession,
                "2026-05-28T00:00:00Z", kNow, kProject, "active-8", "fp-active-8"),
            "raw activation");
        jsRaw.erase("enabled");
        const sp::Json jsResult = fixture.apply(jsRaw);
        check(!jsResult.value("ok", true) && jsResult.value("code", "") == "invalid_request",
              "项目激活：缺少 enabled 返回 invalid_request");
    }
    // 非管理员：apply 内复核权限并拒绝（网关初判不能替代它）。
    {
        const sp::Json jsForbidden = fixture.apply(sp::parseJsonStrict(
            cmd::encodeCreateQualityProjectConfig(
                kProject, jsOther, "not-an-admin", fixture.m_strSession,
                "2026-05-28T00:00:00Z", kNow, kProject, "create-forbidden", "fp-forbidden"),
            "forbidden create"));
        check(!jsForbidden.value("ok", true) && jsForbidden.value("code", "") == "forbidden",
              "项目配置：非管理员命令被 apply 拒绝");
    }
}

// 配置契约 v1：白名单、枚举、唯一性、索引递增与跨字段引用。
//
// - 合法 v1 配置通过并可经创建命令落盘；存量契约 0 配置保持可创建。
// - 每项非法输入在结构校验阶段被拒绝，创建路径返回 invalid_request 且不落记录。
// - 128 KiB 规范化正文上限在创建边界裁决：恰好通过、+1 字节拒绝。
void testProjectConfigContractV1(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "project-quality-v1");
    const auto fnCreate = [&](const sp::Json &jsConfig, const std::string &strKey) {
        return fixture.apply(sp::parseJsonStrict(
            cmd::encodeCreateQualityProjectConfig(kProject, jsConfig, fixture.m_strUser,
                                                  fixture.m_strSession, "2026-05-28T00:00:00Z",
                                                  kNow, kProject, strKey, "fp-" + strKey),
            "create v1"));
    };
    const auto fnCountConfigs = [&] {
        return fixture.m_pMeta->scanGeneric(MetaState::cfMeta(),
                                            workflow::projectConfigPrefix(kProject)).size();
    };
    const sp::Json jsValid = contractV1Config();
    check(!workflow::validateProjectConfig(jsValid).has_value(),
          "契约 v1：合法配置通过结构校验");
    const sp::Json jsCreated = fnCreate(jsValid, "v1-valid");
    check(jsCreated.value("ok", false),
          "契约 v1：合法配置创建成功（got " + jsCreated.dump() + "）");
    check(jsCreated.value("response", sp::Json::object()).value("config_digest", "") ==
              sp::sha256Hex(sp::canonicalJson(jsValid)),
          "契约 v1：config_digest 覆盖规范化正文");

    const auto fnExpectInvalid = [](const sp::Json &jsConfig, const std::string &strWhat) {
        const auto optError = workflow::validateProjectConfig(jsConfig);
        check(optError.has_value(), "契约 v1 拒绝：" + strWhat);
        if (optError.has_value())
            check(!optError->m_strMessage.empty(), "契约 v1 给出原因：" + strWhat);
    };
    {
        sp::Json jsBad = jsValid;
        jsBad["unknown_top"] = 1;
        fnExpectInvalid(jsBad, "顶层未知字段");
    }
    // 时间声明：expected_rate_hz 可选，出现必须是有限正数；未知字段仍拒绝。
    {
        sp::Json jsOk = jsValid;
        jsOk["time"]["streams"]["state"]["expected_rate_hz"] = 30.0;
        check(!workflow::validateProjectConfig(jsOk).has_value(),
              "契约 v1：expected_rate_hz 合法正数通过");
        jsOk = jsValid;
        jsOk["time"]["streams"]["state"] = sp::Json::object();
        jsOk["time"]["streams"]["state"]["timestamp_column"] = "timestamp";
        jsOk["time"]["streams"]["state"]["unit"] = "s";
        jsOk["time"]["streams"]["state"]["clock_domain"] = "host_monotonic";
        jsOk["time"]["streams"]["state"]["timestamp_kind"] = "recorded";
        check(!workflow::validateProjectConfig(jsOk).has_value(),
              "契约 v1：expected_rate_hz 缺省通过（可选字段）");
        for (const sp::Json &jsBadRate :
             std::vector<sp::Json>{sp::Json(0), sp::Json(-1.0), sp::Json("30"),
                                   sp::Json(true), sp::Json(nullptr)}) {
            sp::Json jsBad = jsValid;
            jsBad["time"]["streams"]["state"]["expected_rate_hz"] = jsBadRate;
            fnExpectInvalid(jsBad, "expected_rate_hz 非正数/非数值：" + jsBadRate.dump());
        }
        sp::Json jsUnknown = jsValid;
        jsUnknown["time"]["streams"]["state"]["rate_hint"] = 30.0;
        fnExpectInvalid(jsUnknown, "时间流未知字段");
        // confirmed=false 时 max_error_us 仍须是非负整数，但不作为同步偏移提示使用。
        sp::Json jsUnconfirmed = jsValid;
        jsUnconfirmed["time"]["alignment"]["confirmed"] = false;
        jsUnconfirmed["time"]["alignment"]["max_error_us"] = 0;
        check(!workflow::validateProjectConfig(jsUnconfirmed).has_value(),
              "契约 v1：未确认对齐允许 max_error_us=0");
        sp::Json jsBadError = jsValid;
        jsBadError["time"]["alignment"]["max_error_us"] = -1;
        fnExpectInvalid(jsBadError, "max_error_us 为负");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["labels"][0]["event_kind"] = "unknown";
        fnExpectInvalid(jsBad, "标签事件类型枚举");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["labels"][0]["arm_requirement"] = "sometimes";
        fnExpectInvalid(jsBad, "标签手臂要求枚举");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["labels"][0]["allowed_arms"] = sp::Json::array({"left", "left"});
        fnExpectInvalid(jsBad, "allowed_arms 取值唯一");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["layout"]["cameras"][0]["required"] = "yes";
        fnExpectInvalid(jsBad, "相机 required 必须为布尔值");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["layout"]["cameras"][0]["unexpected"] = 1;
        fnExpectInvalid(jsBad, "相机对象未知字段");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["layout"]["arms"]["left"]["recorded"]["indices"] = sp::Json::array({0, 2, 1});
        fnExpectInvalid(jsBad, "indices 必须严格递增");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["layout"]["arms"]["left"]["recorded"]["indices"] = sp::Json::array({0, -1});
        fnExpectInvalid(jsBad, "indices 必须非负");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["layout"]["arms"]["left"]["recorded"]["joint_names"] =
            sp::Json::array({"l1", "l2"});
        fnExpectInvalid(jsBad, "joint_names 必须与 indices 等长");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["robot"]["arms"]["left"]["joints"][0]["type"] = "rotary";
        fnExpectInvalid(jsBad, "关节类型枚举");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["robot"]["arms"]["left"]["joints"][0]["wrap"]["source_ref"] = "";
        fnExpectInvalid(jsBad, "确认过的 wrap 必须有 source_ref");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["robot"]["arms"]["left"]["joints"][0]["limits"]["min"] = 3.1;
        fnExpectInvalid(jsBad, "limits 必须满足 min < max");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["time"]["alignment"]["reference_stream"] = "ghost";
        fnExpectInvalid(jsBad, "alignment 必须引用已声明流");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["thresholds"]["grippers"]["right"] = {{"hysteresis", 0.1}, {"confirmed", false}};
        fnExpectInvalid(jsBad, "阈值侧必须在 layout 中声明");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["thresholds"]["arms"]["left"]["l3"] = {{"velocity_max", 1.0},
                                                    {"confirmed", false}};
        fnExpectInvalid(jsBad, "阈值关节必须在 robot 定义中声明");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["thresholds"]["arms"]["left"]["l1"]["source_ref"] = "";
        fnExpectInvalid(jsBad, "确认过的阈值必须有 source_ref");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["evidence"]["search_padding_us"] = 5000001;
        fnExpectInvalid(jsBad, "search_padding_us 不得超过 5000000");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["evidence"]["chunk_size_bytes"] = 0;
        fnExpectInvalid(jsBad, "chunk_size_bytes 必须为正整数");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["training"]["required_rules"] = sp::Json::array({"r1", "r1"});
        fnExpectInvalid(jsBad, "训练要求数组元素唯一");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["config_contract_version"] = "2";
        fnExpectInvalid(jsBad, "契约版本必须是字符串 \"1\"");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["config_contract_version"] = 1;
        fnExpectInvalid(jsBad, "契约版本不接受数字");
    }
    {
        sp::Json jsBad = jsValid;
        jsBad["labels"][0]["name"] = "bad\u0001name";
        fnExpectInvalid(jsBad, "配置字符串不得包含 C0 控制字符");
    }

    // 创建路径：非法配置返回 invalid_request，且不新增任何记录。
    const size_t nBefore = fnCountConfigs();
    sp::Json jsBadCreate = jsValid;
    jsBadCreate["robot"]["arms"]["left"]["joints"][0]["limits"]["min"] = 3.1;
    const sp::Json jsRejected = fnCreate(jsBadCreate, "v1-invalid");
    check(!jsRejected.value("ok", true) && jsRejected.value("code", "") == "invalid_request",
          "契约 v1：非法配置创建返回 invalid_request（got " + jsRejected.dump() + "）");
    check(fnCountConfigs() == nBefore, "契约 v1：非法配置不落记录");

    // 契约 0：没有版本字段的存量配置不按 v1 报错，仍可创建。
    const sp::Json jsLegacy = legacyProjectConfig();
    check(!workflow::validateProjectConfig(jsLegacy).has_value(),
          "契约 0：存量配置通过结构校验");
    check(fnCreate(jsLegacy, "v0-valid").value("ok", false),
          "契约 0：存量配置仍可创建");

    // 旧全局配置（quality/config/v1）的合并结果同样受 128 KiB 规范化上限约束。
    {
        sp::Json jsPatch = sp::Json::object();
        sp::Json jsTemplates = sp::Json::object();
        for (int nIndex = 0; nIndex < 2000; ++nIndex)
            jsTemplates["template_" + std::to_string(nIndex)] = std::string(64, 't');
        jsPatch["template_versions"] = jsTemplates;
        sp::Json jsMerged;
        const auto optError =
            workflow::mergeConfig(workflow::defaultConfig(), jsPatch, jsMerged);
        check(optError.has_value() &&
                  optError->m_strMessage.find("128 KiB") != std::string::npos,
              "旧全局配置：合并结果超过 128 KiB 被拒绝");
    }

    // 128 KiB 上限：用标签名把规范化正文精确推到边界。
    sp::Json jsBoundary = jsValid;
    std::string strPadding = "x";
    jsBoundary["labels"][0]["name"] = strPadding;
    for (int nIter = 0; nIter < 4; ++nIter) {
        const int64_t i64Size = static_cast<int64_t>(sp::canonicalJson(jsBoundary).size());
        if (i64Size == static_cast<int64_t>(workflow::kProjectConfigMaxCanonicalBytes)) break;
        const int64_t i64Next =
            static_cast<int64_t>(strPadding.size()) +
            (static_cast<int64_t>(workflow::kProjectConfigMaxCanonicalBytes) - i64Size);
        check(i64Next > 0 && i64Next < 262144, "契约 v1 上限：填充长度可收敛");
        if (i64Next <= 0 || i64Next >= 262144) break;
        // expand 以 'x' 填充：resize 单参会把新增字节补成 NUL，规范化转义后不再等长。
        strPadding.resize(static_cast<size_t>(i64Next), 'x');
        jsBoundary["labels"][0]["name"] = strPadding;
    }
    check(sp::canonicalJson(jsBoundary).size() == workflow::kProjectConfigMaxCanonicalBytes,
          "契约 v1 上限：规范化正文恰好 131072 字节");
    check(!workflow::validateProjectConfig(jsBoundary).has_value() &&
              !workflow::validateProjectConfigSize(jsBoundary).has_value(),
          "契约 v1 上限：恰好上限通过校验");
    check(fnCreate(jsBoundary, "v1-boundary").value("ok", false),
          "契约 v1 上限：恰好上限可创建");
    sp::Json jsOver = jsBoundary;
    jsOver["labels"][0]["name"] = strPadding + "x";
    check(workflow::validateProjectConfigSize(jsOver).has_value(),
          "契约 v1 上限：+1 字节被拒绝");
    const sp::Json jsOverResult = fnCreate(jsOver, "v1-over");
    check(!jsOverResult.value("ok", true) &&
              jsOverResult.value("code", "") == "invalid_request",
          "契约 v1 上限：超限创建返回 invalid_request");
}

// 跨语言规范化摘要：与 Python 共用同一夹具，逐字节比较规范文本与 SHA-256。
void testProjectConfigDigestFixture() {
#ifdef SP_REPO_ROOT
    const fs::path pathFixture =
        fs::path(SP_REPO_ROOT) / "worker/tests/fixtures/config_contract_cases.json";
#else
    check(false, "跨语言摘要夹具：缺少 SP_REPO_ROOT 编译定义");
    return;
#endif
    std::ifstream inFixture(pathFixture);
    check(inFixture.good(), "跨语言摘要夹具：可读取 " + pathFixture.string());
    if (!inFixture.good()) return;
    const std::string strFixture((std::istreambuf_iterator<char>(inFixture)),
                                 std::istreambuf_iterator<char>());
    const sp::Json jsFixture = sp::parseJsonStrict(strFixture, "config fixture");
    const sp::Json jsCases = jsFixture.value("cases", sp::Json::object());
    const sp::Json jsDigests = jsFixture.value("digests", sp::Json::object());
    const sp::Json jsCanonical = jsFixture.value("canonical", sp::Json::object());
    check(!jsCases.empty() && jsCases.size() == jsDigests.size(),
          "跨语言摘要夹具：用例与摘要一一对应");
    for (auto iterCase = jsCases.begin(); iterCase != jsCases.end(); ++iterCase) {
        const std::string strName = iterCase.key();
        check(workflow::projectConfigDigest(iterCase.value()) ==
                  jsDigests.value(strName, std::string()),
              "跨语言摘要夹具：SHA-256 一致 " + strName);
        if (jsCanonical.contains(strName))
            check(sp::canonicalJson(iterCase.value()) ==
                      jsCanonical[strName].get<std::string>(),
                  "跨语言摘要夹具：规范文本逐字节一致 " + strName);
    }
}

// 新版提交冻结契约：配置正文随任务下发，能力声明契约版本；超限配置整次拒绝。
void testQualityConfigFreezeContract(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "quality-freeze-contract");
    const auto fnSeed = [&](const sp::Json &jsConfig) {
        const std::string strDigest = workflow::projectConfigDigest(jsConfig);
        const std::string strConfigId = strDigest.substr(0, 32);
        fixture.put(workflow::projectConfigKey(kProject, strConfigId),
                    {{"schema_version", 1}, {"project_id", kProject},
                     {"config_id", strConfigId}, {"config_digest", strDigest},
                     {"config", jsConfig}, {"created_at", "2026-05-28T00:00:00Z"},
                     {"created_by", fixture.m_strUser}});
        fixture.put(workflow::activationKey(kProject),
                    {{"schema_version", 1}, {"project_id", kProject}, {"enabled", true},
                     {"revision", 1}, {"config_id", strConfigId}, {"config_digest", strDigest},
                     {"updated_at", "2026-05-28T00:00:00Z"}, {"updated_by", fixture.m_strUser}});
        return std::make_pair(strConfigId, strDigest);
    };
    const auto fnCommand = [](const std::string &strPackage, const std::string &strConfigId,
                              const std::string &strDigest, const sp::Json &jsConfig) {
        return sp::Json{
            {"op", cmd::kSubmitAnnotationEpisodeV3},
            {"cv", cmd::kQualitySubmissionCommandVersion},
            {"project_id", kProject},
            {"package_id", strPackage},
            {"episode_index", 0},
            {"submission_id", "submission-" + strPackage},
            {"blob_sha256", "digest-" + strPackage},
            {"created_at", "2026-05-28T00:00:00Z"},
            {"annotation_path", "annotations/lerobot_events_v2/000000.jsonl"},
            {"source_manifest_digest", "manifest-digest"},
            {"annotator_id", "annotator"},
            {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
            {"quality_config_id", strConfigId},
            {"quality_config_digest", strDigest},
            {"quality_report_schema_version",
             jsConfig.value("report_schema_version", std::string())},
            {"quality_rules_version", jsConfig.value("rules_version", std::string())},
            {"quality_extractor_version", jsConfig.value("extractor_version", std::string())},
            {"quality_generation", uint64_t{1}},
            {"quality_attempt", uint64_t{1}}};
    };
    const auto fnTask = [&](const std::string &strPackage) {
        return fixture.m_pMeta->getConversion(
            sp::sha256Hex("submission-" + strPackage + "/qc/1").substr(0, 32));
    };

    // 契约 v1：任务参数带配置正文，能力声明 "1"。
    {
        const sp::Json jsConfig = contractV1Config();
        const auto [strConfigId, strDigest] = fnSeed(jsConfig);
        std::vector<MetaState::RawWrite> vWrites;
        sp::Json jsResponse;
        check(workflow::appendSubmission(
                  *fixture.m_pMeta,
                  fnCommand("pkg-v1-freeze", strConfigId, strDigest, jsConfig), 8, vWrites,
                  jsResponse)
                  .empty(),
              "冻结契约：v1 配置提交生成写集合");
        check(fixture.m_pMeta->applyBatch(vWrites), "冻结契约：v1 写集合落盘");
        const auto optTask = fnTask("pkg-v1-freeze");
        check(optTask.has_value(), "冻结契约：v1 任务已入队");
        if (optTask.has_value()) {
            const sp::Json jsTask = sp::parseJsonStrict(*optTask, "task");
            const sp::Json jsParams = jsTask.value("parameters", sp::Json::object());
            check(jsParams.contains("quality_config") &&
                      jsParams["quality_config"] == jsConfig,
                  "冻结契约：parameters.quality_config 与存储正文一致");
            check(workflow::projectConfigDigest(jsParams["quality_config"]) ==
                      jsTask.value("quality_config_digest", std::string()),
                  "冻结契约：冻结正文摘要与任务摘要一致");
            check(jsTask.value("quality_config_id", std::string()) == strConfigId &&
                      jsTask.value("quality_report_schema_version", std::string()) == "2",
                  "冻结契约：任务保留配置 ID 与报告格式版本");
            check(jsTask.value("required_capabilities", sp::Json::object())
                          .value("config_contract_versions", sp::Json::array()) ==
                      sp::Json::array({"1"}),
                  "冻结契约：能力声明契约 1");
        }
    }

    // 契约 0：存量配置仍可冻结，能力声明 "0"。
    {
        const sp::Json jsConfig = legacyProjectConfig();
        const auto [strConfigId, strDigest] = fnSeed(jsConfig);
        std::vector<MetaState::RawWrite> vWrites;
        sp::Json jsResponse;
        check(workflow::appendSubmission(
                  *fixture.m_pMeta,
                  fnCommand("pkg-v0-freeze", strConfigId, strDigest, jsConfig), 8, vWrites,
                  jsResponse)
                  .empty(),
              "冻结契约：契约 0 配置可冻结");
        check(fixture.m_pMeta->applyBatch(vWrites), "冻结契约：契约 0 写集合落盘");
        const auto optTask = fnTask("pkg-v0-freeze");
        check(optTask.has_value(), "冻结契约：契约 0 任务已入队");
        if (optTask.has_value()) {
            const sp::Json jsTask = sp::parseJsonStrict(*optTask, "task");
            check(jsTask.value("parameters", sp::Json::object())
                      .value("quality_config", sp::Json()) == jsConfig,
                  "冻结契约：契约 0 正文同样冻结");
            check(jsTask.value("required_capabilities", sp::Json::object())
                          .value("config_contract_versions", sp::Json::array()) ==
                      sp::Json::array({"0"}),
                  "冻结契约：契约 0 能力声明为 0");
        }
    }

    // 超限存量配置：整次提交失败，不产生写集合。
    {
        sp::Json jsHuge = legacyProjectConfig();
        jsHuge["labels"] = sp::Json::array(
            {{{"label_id", "pick"}, {"name", std::string(140000, 'x')}}});
        const auto [strConfigId, strDigest] = fnSeed(jsHuge);
        std::vector<MetaState::RawWrite> vWrites;
        sp::Json jsResponse;
        const std::string strError = workflow::appendSubmission(
            *fixture.m_pMeta, fnCommand("pkg-huge-freeze", strConfigId, strDigest, jsHuge), 8,
            vWrites, jsResponse);
        check(strError.find("128 KiB") != std::string::npos,
              "冻结契约：超过 128 KiB 的配置拒绝冻结（got " + strError + "）");
        check(vWrites.empty(), "冻结契约：超限配置不产生写集合");
    }
}

// 新版提交冻结（§4.2/§5.3）：激活门控、冻结身份与能力要求。
//
// - 激活记录不存在：旧模式任务 JSON 不含新键，行为不变。
// - 启用：flow 与 task 冻结同一配置与 generation，任务写 required_capabilities。
// - 暂停且曾启用：Leader 返回 409 quality_submission_paused；apply 拒绝已组装命令。
// - 提交后、apply 前激活记录变化：apply 返回“激活配置已变化”，不产生写集合。
void testQualitySubmissionFreeze(const fs::path &pathRoot) {
    const auto fnQualityConfig = [] {
        return sp::Json{{"mode", workflow::kQualityModeAnnotatedMultimodalV1},
                        {"rules_version", "rules_v1"},
                        {"extractor_version", "extractor_v1"},
                        {"report_schema_version", "2"},
                        {"mapping_version", "mapping_v1"},
                        {"labels", sp::Json::array({{{"label_id", "pick"}, {"name", "抓取"}}})},
                        {"layout", {{"cameras", sp::Json::array(
                                         {{{"role", "top"}, {"file", "observation.images.top"}}})},
                                    {"arms", sp::Json::object()},
                                    {"grippers", sp::Json::object()}}},
                        {"robot", {{"version", "robot02_v3"}}},
                        {"time", {{"clock_source", "host"}}},
                        {"thresholds", {{"candidate", 0.5}}},
                        {"training", {{"camera_usage", "all"}}},
                        {"evidence", {{"chunk_bytes", 1048576}}}};
    };
    const auto fnSeedProjectQuality = [&](WorkflowFixture &fixture, const sp::Json &jsConfig) {
        const std::string strDigest = workflow::projectConfigDigest(jsConfig);
        const std::string strConfigId = strDigest.substr(0, 32);
        fixture.put(workflow::projectConfigKey(kProject, strConfigId),
                    {{"schema_version", 1}, {"project_id", kProject},
                     {"config_id", strConfigId}, {"config_digest", strDigest},
                     {"config", jsConfig}, {"created_at", "2026-05-28T00:00:00Z"},
                     {"created_by", fixture.m_strUser}});
        fixture.put(workflow::activationKey(kProject),
                    {{"schema_version", 1}, {"project_id", kProject}, {"enabled", true},
                     {"revision", 1}, {"config_id", strConfigId}, {"config_digest", strDigest},
                     {"updated_at", "2026-05-28T00:00:00Z"}, {"updated_by", fixture.m_strUser}});
    };
    const auto fnNewCommand = [](const std::string &strPackageId, const sp::Json &jsConfig,
                                 const std::string &strConfigId, const std::string &strDigest) {
        return sp::Json{{"op", cmd::kSubmitAnnotationEpisodeV3},
                        {"cv", cmd::kQualitySubmissionCommandVersion},
                        {"project_id", kProject}, {"package_id", strPackageId},
                        {"episode_index", 0}, {"submission_id", "submission-" + strPackageId},
                        {"blob_sha256", "digest-" + strPackageId},
                        {"created_at", "2026-05-28T00:00:00Z"},
                        {"annotation_path", "annotations/lerobot_events_v2/000000.jsonl"},
                        {"source_manifest_digest", "manifest-digest"},
                        {"annotator_id", "annotator"},
                        {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
                        {"quality_config_id", strConfigId},
                        {"quality_config_digest", strDigest},
                        {"quality_report_schema_version",
                         jsConfig.value("report_schema_version", "")},
                        {"quality_rules_version", jsConfig.value("rules_version", "")},
                        {"quality_extractor_version", jsConfig.value("extractor_version", "")},
                        {"quality_generation", uint64_t{1}},
                        {"quality_attempt", uint64_t{1}},
                        {"derived_digest", "derived-version-digest"}};
    };

    // 激活记录不存在：旧模式行为与形状不变。
    {
        WorkflowFixture fixture(pathRoot / "quality-submit-legacy");
        const workflow::SubmissionQuality quality =
            workflow::submissionQuality(*fixture.m_pMeta, kProject);
        check(!quality.m_bNewMode && !quality.m_bPaused && quality.m_strError.empty(),
              "提交冻结：无激活记录的项目按旧模式处理");
        fixture.put(workflow::kFeature, {{"enabled", true}, {"created_at", "2026-05-28T00:00:00Z"}});
        const sp::Json jsOld = {{"op", "submit_annotation_episode_v2"}, {"cv", 7},
                                {"project_id", kProject}, {"package_id", "pkg-legacy"},
                                {"episode_index", 0}, {"submission_id", "sub-legacy"},
                                {"blob_sha256", "digest-legacy"},
                                {"created_at", "2026-05-28T00:00:00Z"},
                                {"annotation_path", "annotations/lerobot_events/000000.jsonl"},
                                {"source_manifest_digest", "manifest-legacy"},
                                {"annotator_id", "annotator"}};
        std::vector<MetaState::RawWrite> vWrites;
        sp::Json jsResponse;
        check(workflow::appendSubmission(*fixture.m_pMeta, jsOld, 7, vWrites, jsResponse).empty(),
              "提交冻结：旧模式提交通配");
        check(fixture.m_pMeta->applyBatch(vWrites), "提交冻结：旧模式写集合落盘");
        const sp::Json jsFlow =
            workflow::read(*fixture.m_pMeta, workflow::key(kProject, "pkg-legacy", 0));
        check(jsFlow.value("state", "") == "QC_QUEUED" && jsFlow.value("round", 0) == 1 &&
                  jsFlow.value("attempt", 0) == 1,
              "提交冻结：旧模式流转仍从 QC_QUEUED/round1/attempt1 开始");
        check(!jsFlow.contains("quality_mode") && !jsFlow.contains("generation"),
              "提交冻结：旧模式流转不写新版字段");
        const std::string strTaskId = sp::sha256Hex("sub-legacy/qc/1").substr(0, 32);
        const auto optTask = fixture.m_pMeta->getConversion(strTaskId);
        check(optTask.has_value(), "提交冻结：旧模式任务已入队");
        const sp::Json jsTask = sp::parseJsonStrict(*optTask, "task");
        check(!jsTask.contains("quality_mode") && !jsTask.contains("quality_config_id") &&
                  !jsTask.contains("quality_generation") &&
                  !jsTask.contains("quality_attempt") &&
                  !jsTask.contains("required_capabilities"),
              "提交冻结：旧模式任务 JSON 不含新版键");
    }

    // 启用：flow/task 冻结配置与代次，任务声明能力要求。
    {
        WorkflowFixture fixture(pathRoot / "quality-submit-new");
        check(!workflow::enabled(*fixture.m_pMeta),
              "提交冻结：新版模式不依赖旧 quality_workflow 总开关");
        const sp::Json jsConfig = fnQualityConfig();
        fnSeedProjectQuality(fixture, jsConfig);
        const std::string strDigest = workflow::projectConfigDigest(jsConfig);
        const std::string strConfigId = strDigest.substr(0, 32);
        const workflow::SubmissionQuality quality =
            workflow::submissionQuality(*fixture.m_pMeta, kProject);
        check(quality.m_bNewMode && !quality.m_bPaused && quality.m_strError.empty(),
              "提交冻结：enabled 激活记录让提交进入新版模式");
        check(quality.m_strMode == workflow::kQualityModeAnnotatedMultimodalV1 &&
                  quality.m_strConfigId == strConfigId &&
                  quality.m_strConfigDigest == strDigest &&
                  quality.m_strReportSchemaVersion == "2" &&
                  quality.m_strRulesVersion == "rules_v1" &&
                  quality.m_strExtractorVersion == "extractor_v1",
              "提交冻结：解析出模式、配置与版本字段");
        const sp::Json jsCommand =
            fnNewCommand("pkg-new", jsConfig, strConfigId, strDigest);
        std::vector<MetaState::RawWrite> vWrites;
        sp::Json jsResponse;
        check(workflow::appendSubmission(*fixture.m_pMeta, jsCommand, 8, vWrites, jsResponse)
                  .empty(),
              "提交冻结：新版命令生成写集合");
        check(fixture.m_pMeta->applyBatch(vWrites), "提交冻结：新版写集合落盘");
        const sp::Json jsFlow =
            workflow::read(*fixture.m_pMeta, workflow::key(kProject, "pkg-new", 0));
        check(jsFlow.value("quality_mode", "") == workflow::kQualityModeAnnotatedMultimodalV1 &&
                  jsFlow.value("quality_config_id", "") == strConfigId &&
                  jsFlow.value("quality_config_digest", "") == strDigest &&
                  jsFlow.value("quality_report_schema_version", "") == "2" &&
                  jsFlow.value("generation", 0ULL) == 1ULL &&
                  jsFlow.value("attempt", 0) == 1,
              "提交冻结：流转冻结模式、配置、报告格式与 generation（got " + jsFlow.dump() +
                  "）");
        check(!jsFlow.contains("qc_ref"), "提交冻结：qc_ref 仍只由完成报告写入");
        const auto optTask = fixture.m_pMeta->getConversion(jsFlow.value("task_id", ""));
        check(optTask.has_value(), "提交冻结：新版任务已入队");
        const sp::Json jsTask = sp::parseJsonStrict(*optTask, "task");
        check(jsTask.value("quality_mode", "") == workflow::kQualityModeAnnotatedMultimodalV1 &&
                  jsTask.value("quality_config_id", "") == strConfigId &&
                  jsTask.value("quality_config_digest", "") == strDigest &&
                  jsTask.value("quality_report_schema_version", "") == "2" &&
                  jsTask.value("quality_generation", 0ULL) == 1ULL &&
                  jsTask.value("quality_attempt", 0ULL) == 1ULL,
              "提交冻结：任务冻结同一配置身份与代次");
        const sp::Json jsParams = jsTask.value("parameters", sp::Json::object());
        check(jsParams.value("derived_version", 0ULL) == 8ULL &&
                  jsParams.value("derived_digest", "") == "derived-version-digest",
              "提交冻结：任务冻结派生输入版本与摘要（got " + jsParams.dump() + "）");
        const sp::Json jsCaps = jsTask.value("required_capabilities", sp::Json::object());
        check(jsCaps.value("converter", "") == "lerobot-event-qc" &&
                  jsCaps.value("modes", sp::Json::array()) ==
                      sp::Json::array({workflow::kQualityModeAnnotatedMultimodalV1}) &&
                  jsCaps.value("report_schema_versions", sp::Json::array()) ==
                      sp::Json::array({"2"}) &&
                  jsCaps.value("qc_rule_versions", sp::Json::array()) ==
                      sp::Json::array({jsConfig["rules_version"]}) &&
                  jsCaps.value("extractor_versions", sp::Json::array()) ==
                      sp::Json::array({jsConfig["extractor_version"]}),
              "提交冻结：required_capabilities 与冻结配置一致（got " + jsCaps.dump() + "）");
        check(jsResponse.value("generation", 0ULL) == 1ULL &&
                  jsResponse.value("quality_mode", "") ==
                      workflow::kQualityModeAnnotatedMultimodalV1 &&
                  jsResponse.value("workflow", sp::Json::object())
                          .value("quality_config_id", "") == strConfigId,
              "提交冻结：提交响应回带冻结身份");
        check(cmd::kQualitySubmissionCommandVersion == uint64_t{10} &&
                  cmd::minimumCommandVersionForOp(cmd::kSubmitAnnotationEpisodeV3) ==
                      uint64_t{10},
              "提交冻结：新提交 op 登记 cv=10");
        check(cmd::minimumCommandVersionForOp("submit_annotation_episode_v2") == uint64_t{7},
              "提交冻结：旧提交 op 的历史最低版本仍为 7");

        // 暂停且曾启用：Leader 门控返回 409，apply 拒绝已组装命令。
        fixture.put(workflow::activationKey(kProject),
                    {{"schema_version", 1}, {"project_id", kProject}, {"enabled", false},
                     {"revision", 2}, {"config_id", strConfigId},
                     {"config_digest", strDigest},
                     {"updated_at", "2026-05-28T00:01:00Z"}, {"updated_by", fixture.m_strUser}});
        const workflow::SubmissionQuality qualityPaused =
            workflow::submissionQuality(*fixture.m_pMeta, kProject);
        check(qualityPaused.m_bPaused && !qualityPaused.m_bNewMode &&
                  qualityPaused.m_strError.empty(),
              "提交冻结：暂停且曾启用的项目标记为 paused");
        const int64_t i64PausedBefore = metricCounter("sp_quality_submission_paused_total");
        const EngineResult resPaused = fixture.m_engine.annotationSubmit(
            kProject, "pkg-paused", 0, "lease-paused", 0, 0, "paused-idempotency",
            sp::Json::object(), fixture.m_strUser,
            sp::Json{{"session_digest", fixture.m_strSession}});
        check(resPaused.m_nStatus == 409 &&
                  resPaused.m_jsBody["error"].value("code", std::string()) ==
                      workflow::kQualitySubmissionPaused,
              "提交冻结：暂停提交返回 409 quality_submission_paused（实际 " +
                  std::to_string(resPaused.m_nStatus) + " " + resPaused.m_jsBody.dump() + "）");
        check(metricCounter("sp_quality_submission_paused_total") == i64PausedBefore + 1,
              "提交冻结指标：暂停拒绝计一次");
        std::vector<MetaState::RawWrite> vPausedWrites;
        sp::Json jsPausedResponse;
        check(workflow::appendSubmission(*fixture.m_pMeta, jsCommand, 8, vPausedWrites,
                                         jsPausedResponse) == "激活配置已变化",
              "提交冻结：apply 复核暂停状态后拒绝");
        check(vPausedWrites.empty(), "提交冻结：拒绝时不产生写集合");

        // 换配置后，旧命令冻结的引用失效；恢复旧配置后篡改摘要同样拒绝。
        sp::Json jsOtherConfig = jsConfig;
        jsOtherConfig["rules_version"] = "rules_v2";
        fnSeedProjectQuality(fixture, jsOtherConfig);
        std::vector<MetaState::RawWrite> vChangedWrites;
        sp::Json jsChangedResponse;
        check(workflow::appendSubmission(*fixture.m_pMeta, jsCommand, 8, vChangedWrites,
                                         jsChangedResponse) == "激活配置已变化",
              "提交冻结：提交后换配置，apply 拒绝旧冻结依据");
        fnSeedProjectQuality(fixture, jsConfig);
        sp::Json jsTampered = jsCommand;
        jsTampered["quality_config_digest"] = std::string(64, 'a');
        std::vector<MetaState::RawWrite> vTamperedWrites;
        sp::Json jsTamperedResponse;
        check(workflow::appendSubmission(*fixture.m_pMeta, jsTampered, 8, vTamperedWrites,
                                         jsTamperedResponse) == "激活配置已变化",
              "提交冻结：命令摘要与激活记录不一致时 apply 拒绝");
    }
}
// ---- schema=2 质检报告：纯校验函数与流转投影 ----
namespace {
// 一条合法覆盖项；stream/rule 命名与 Worker 报告模型一致。
sp::Json mmCoverageItem(const std::string &strStream, const std::string &strRule,
                        const std::string &strExecution, const std::string &strResult) {
    return {{"stream", strStream}, {"rule", strRule}, {"execution", strExecution},
            {"result", strResult}, {"valid_start_us", 0}, {"valid_end_us", 1000000},
            {"gaps_us", sp::Json::array()}, {"sample_count", 30}, {"reason", ""}};
}
// 合法 schema=2 报告：REVIEW 结论，右臂/右夹爪记为缺流，与报告语义自洽。
sp::Json mmReportFixture() {
    return {{"schema_version", 2},
        {"mode", workflow::kQualityModeAnnotatedMultimodalV1},
        {"identity", {{"project_id", kProject}, {"package_id", "episode-package"},
                      {"episode_index", 0}, {"submission_id", "submission-1"},
                      {"round", 1}, {"generation", 1}, {"attempt", 1},
                      {"task_id", "task-1"}}},
        {"inputs", {{"raw", {{"version", 3}, {"digest", "raw-digest"}}},
                    {"derived", {{"version", 3}, {"digest", "derived-digest"}}},
                    {"annotation", {{"version", 5}, {"digest", "annotation-digest"}}}}},
        {"configuration", {{"mode", workflow::kQualityModeAnnotatedMultimodalV1},
                           {"config_id", "config-id"}, {"config_digest", "config-digest"},
                           {"qc_rule_version", "rules_v1"}, {"extractor_version", "extractor_v1"},
                           {"ontology_version", "event_v2.0"}, {"binding_digest", "binding-digest"},
                           {"template_version", "tpl_v1"}, {"robot_profile_version", "robot02_v3"},
                           {"calibration_version", ""}}},
        {"execution", {{"status", "completed"}, {"worker_version", "worker-v1"},
                       {"converter_version", "converter-v1"}}},
        {"coverage", sp::Json::array({
            mmCoverageItem("time_axis", "MM-T01", "completed", "clear"),
            mmCoverageItem("time_axis", "MM-T02", "completed", "clear"),
            mmCoverageItem("cameras/top", "MM-I02", "completed", "clear"),
            mmCoverageItem("arm/left", "MM-I02", "completed", "clear"),
            mmCoverageItem("arm/right", "MM-I02", "not_applicable", "unknown"),
            mmCoverageItem("gripper/left", "MM-I02", "completed", "clear"),
            mmCoverageItem("gripper/right", "MM-I02", "insufficient", "unknown")})},
        {"decision", "REVIEW"}, {"decision_reasons", sp::Json::array()},
        {"issues", sp::Json::array()}, {"evidence_index", sp::Json::array()},
        {"limitations", sp::Json::array({{{"code", "mm_camera_rules_not_implemented"},
                                          {"detail", "相机画质规则未实现"}}})},
        {"training_blockers", sp::Json::array({"stream_insufficient:gripper/right"})}};
}
// 与 mmReportFixture 对应的任务冻结值。
workflow::MmReportExpectation mmReportExpectation() {
    workflow::MmReportExpectation expect;
    expect.m_bQualityMode = true;
    expect.m_strSchemaVersion = "2";
    expect.m_strProjectId = kProject;
    expect.m_strPackageId = "episode-package";
    expect.m_strEpisodeIndex = "0";
    expect.m_strSubmissionId = "submission-1";
    expect.m_strRound = "1";
    expect.m_strGeneration = "1";
    expect.m_strAttempt = "1";
    expect.m_strTaskId = "task-1";
    expect.m_strMode = workflow::kQualityModeAnnotatedMultimodalV1;
    expect.m_strConfigId = "config-id";
    expect.m_strConfigDigest = "config-digest";
    expect.m_strRawVersion = "3";
    expect.m_strRawDigest = "raw-digest";
    expect.m_strDerivedVersion = "3";
    expect.m_strDerivedDigest = "derived-digest";
    expect.m_strAnnotationVersion = "5";
    expect.m_strAnnotationDigest = "annotation-digest";
    expect.m_setRuleVersions = {"rules_v1"};
    expect.m_setExtractorVersions = {"extractor_v1"};
    return expect;
}
// 旧形态条目的证据上下文：只登记 Blob 集合。
workflow::MmEvidenceExpectation evidenceBlobExpectation(std::set<std::string> setManifest,
                                                        std::set<std::string> setCommitted) {
    workflow::MmEvidenceExpectation expect;
    expect.m_setManifestBlobIds = std::move(setManifest);
    expect.m_setCommittedBlobIds = std::move(setCommitted);
    return expect;
}
// 新形态条目的证据上下文：清单路径 → {blob, 内容}；读文件走内存。
workflow::MmEvidenceExpectation evidencePathExpectation(
    const std::map<std::string, std::pair<std::string, std::string>> &mapFiles,
    const std::string &strEpisodeIndex, const std::string &strConfigDigest,
    const std::string &strExtractorVersion) {
    workflow::MmEvidenceExpectation expect;
    expect.m_strEpisodeIndex = strEpisodeIndex;
    expect.m_strConfigDigest = strConfigDigest;
    expect.m_strExtractorVersion = strExtractorVersion;
    for (const auto &[strPath, pairFile] : mapFiles) {
        workflow::QcManifestEntry entry;
        entry.m_strPath = strPath;
        entry.m_strBlobId = pairFile.first;
        entry.m_strSha256 = sp::sha256Hex(pairFile.second);
        entry.m_u64Size = pairFile.second.size();
        entry.m_bCommitted = true;
        expect.m_mapEntries[strPath] = entry;
        expect.m_setManifestBlobIds.insert(pairFile.first);
        expect.m_setCommittedBlobIds.insert(pairFile.first);
    }
    return expect;
}
// 按 blob_id 返回内存内容；不在表内即不可读（模拟超过 4MiB 或缺失）。
workflow::MmEvidenceBlobReader evidenceMemoryReader(
    const std::map<std::string, std::pair<std::string, std::string>> &mapFiles) {
    return [mapFiles](const std::string &strBlobId, std::string &strOut) {
        for (const auto &[strPath, pairFile] : mapFiles) {
            if (pairFile.first != strBlobId) continue;
            strOut = pairFile.second;
            return true;
        }
        return false;
    };
}
// 合法 path 证据条目（事件 e1）；range/timebase/source_refs 齐全。
sp::Json mmEvidenceItem(const std::string &strPath, const std::string &strBody) {
    return {{"evidence_id", "e-0123456789abcdef01234567"},
            {"kind", "event_window"}, {"path", strPath},
            {"sha256", sp::sha256Hex(strBody)}, {"size", strBody.size()},
            {"episode_index", 0}, {"event_id", "e1"},
            {"streams", sp::Json::array({"arm/left", "gripper/left"})},
            {"range_us", sp::Json::array({120000, 480000})},
            {"timebase", {{"unit", "us"}, {"clock_domain", "host_monotonic"},
                          {"timestamp_kind", "recorded"}, {"reference_stream", "state"}}},
            {"source_refs", sp::Json::array({{{"package_id", "pkg-src"}, {"version", 3},
                                              {"path", "data/chunk-000/file-000.parquet"},
                                              {"range_us", sp::Json::array({120000, 480000})},
                                              {"manifest_digest", std::string(64, 'a')}}})},
            {"config_digest", "config-digest"},
            {"extractor_version", "extractor_v1"}};
}
// 合法 candidates_ref + index + part（内存）。
struct CandidatesFixture {
    std::map<std::string, std::pair<std::string, std::string>> m_mapFiles;
    sp::Json m_jsRef;
};
CandidatesFixture candidatesFixture() {
    CandidatesFixture fixture;
    const std::string strPartBody = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 0},
         {"candidates", sp::Json::array({{{"side", "left"}, {"kind", "open"},
                                          {"range_us", sp::Json::array({1000, 2000})}}})}});
    const std::string strIndexBody = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"count", 2},
         {"parts", sp::Json::array({{{"path", "qc/candidates/000000/part-000.json"},
                                     {"sha256", sp::sha256Hex(strPartBody)},
                                     {"size", strPartBody.size()}, {"count", 2}}})},
         {"config_digest", "config-digest"}, {"extractor_version", "extractor_v1"}});
    fixture.m_mapFiles["qc/candidates/000000/part-000.json"] = {"blob-part", strPartBody};
    fixture.m_mapFiles["qc/candidates/000000/index.json"] = {"blob-index", strIndexBody};
    fixture.m_jsRef = {{"path", "qc/candidates/000000/index.json"},
                       {"sha256", sp::sha256Hex(strIndexBody)},
                       {"size", strIndexBody.size()}, {"count", 2}};
    return fixture;
}
// 合法曲线附件：30 帧、无缺口、单系列；与 mmReportFixture 的 MM-T02 完全一致。
sp::Json curvesSidecarFixture() {
    sp::Json jsTimes = sp::Json::array();
    sp::Json jsValues = sp::Json::array();
    for (int nIndex = 0; nIndex < 30; ++nIndex) {
        jsTimes.push_back(nIndex * 33333);
        jsValues.push_back(sp::Json::array({nIndex * 0.5}));
    }
    return {{"schema_version", 1},
            {"episode_index", 0},
            {"timebase", {{"unit", "us"},
                          {"clock_domain", "host_monotonic"},
                          {"timestamp_kind", "recorded"},
                          {"reference_stream", "state"}}},
            {"t_us", jsTimes},
            {"gaps_us", sp::Json::array()},
            {"series", sp::Json::array({{{"stream", "arm/left"},
                                          {"kind", "recorded"},
                                          {"dims", sp::Json::array({"joint_1"})},
                                          {"values", jsValues}}})}};
}
struct CurvesFixture {
    std::string m_strPath = "qc/episodes/000000.curves.json";
    std::map<std::string, std::pair<std::string, std::string>> m_mapFiles;
    sp::Json m_jsSidecar = curvesSidecarFixture();
    sp::Json m_jsRef;
};
// 用当前 sidecar 正文重封 ref；测试在改 sidecar 后必须调用。
void curvesReseal(CurvesFixture &fixture) {
    const std::string strBody = sp::dumpJson(fixture.m_jsSidecar);
    fixture.m_mapFiles.clear();
    fixture.m_mapFiles[fixture.m_strPath] = {"blob-curves", strBody};
    fixture.m_jsRef = {{"path", fixture.m_strPath},
                       {"sha256", sp::sha256Hex(strBody)},
                       {"size", strBody.size()},
                       {"schema_version", 1}};
}
CurvesFixture curvesFixture() {
    CurvesFixture fixture;
    curvesReseal(fixture);
    return fixture;
}
sp::Json curvesReport(const sp::Json &jsRef) {
    sp::Json jsReport = mmReportFixture();
    jsReport["curves_ref"] = jsRef;
    return jsReport;
}
}  // namespace

void testMmReportValidation() {
    const auto fnReport = [] { return mmReportFixture(); };
    const auto fnExpect = [] { return mmReportExpectation(); };
    const auto fnValid = [&](const sp::Json &jsReport) {
        return workflow::validateMmReport(jsReport, fnExpect());
    };
    const std::string strValid = fnValid(fnReport());
    check(strValid.empty(), "schema2 校验：合法报告通过（原因 " + strValid + "）");
    const sp::Json jsEmptyEvidence = fnReport();
    const auto fnNoBlob = [](const std::string &, std::string &) { return false; };
    check(workflow::validateMmReportEvidence(
              jsEmptyEvidence, evidenceBlobExpectation({"blob-1"}, {"blob-1"}), fnNoBlob)
              .empty(),
          "schema2 校验：空 evidence_index 允许");

    // 格式版本配对：同版通过，混合与未知版本拒绝，缺省按 1。
    check(workflow::validateQcSchemaPair({{"schema_version", 1}}, {{"schema_version", 1}}).empty(),
          "schema 配对：1/1 通过");
    check(workflow::validateQcSchemaPair({{"schema_version", 2}}, {{"schema_version", 2}}).empty(),
          "schema 配对：2/2 通过");
    check(!workflow::validateQcSchemaPair({{"schema_version", 2}}, {{"schema_version", 1}}).empty(),
          "schema 配对：index=2/report=1 拒绝");
    check(!workflow::validateQcSchemaPair({{"schema_version", 1}}, {{"schema_version", 2}}).empty(),
          "schema 配对：index=1/report=2 拒绝");
    check(!workflow::validateQcSchemaPair({{"schema_version", 3}}, {{"schema_version", 3}}).empty(),
          "schema 配对：未知版本拒绝");
    check(workflow::validateQcSchemaPair(sp::Json::object(), sp::Json::object()).empty(),
          "schema 配对：缺省按 1 兼容旧报告");

    // coverage 必备项：缺项与检查未完成都必须拒绝，不能改写成正式结论。
    const std::vector<size_t> vCoverageSlots = {0, 1, 2, 3, 4, 5, 6};
    for (const size_t nErase : vCoverageSlots) {
        sp::Json jsReport = fnReport();
        jsReport["coverage"].erase(nErase);
        check(!fnValid(jsReport).empty(),
              "schema2 校验：删除 coverage 第 " + std::to_string(nErase) + " 项后拒绝");
    }
    {
        sp::Json jsReport = fnReport();
        jsReport["coverage"][3]["execution"] = "error";
        check(!fnValid(jsReport).empty(), "schema2 校验：coverage execution=error 拒绝");
        jsReport = fnReport();
        jsReport["coverage"][3]["execution"] = "not_run";
        check(!fnValid(jsReport).empty(), "schema2 校验：coverage execution=not_run 拒绝");
        jsReport = fnReport();
        jsReport["coverage"][3]["result"] = "bad";
        check(!fnValid(jsReport).empty(), "schema2 校验：coverage result 取值非法拒绝");
        jsReport = fnReport();
        jsReport["coverage"] = sp::Json::array();
        check(!fnValid(jsReport).empty(), "schema2 校验：空 coverage 拒绝");
    }
    {
        sp::Json jsReport = fnReport();
        jsReport["execution"]["status"] = "failed";
        check(!fnValid(jsReport).empty(), "schema2 校验：execution=failed 拒绝");
    }
    // identity / configuration / inputs 与任务冻结值不符一律拒绝。
    {
        sp::Json jsReport = fnReport();
        jsReport["identity"]["package_id"] = "other-package";
        check(!fnValid(jsReport).empty(), "schema2 校验：identity.package_id 不符拒绝");
        jsReport = fnReport();
        jsReport["identity"]["episode_index"] = 2;
        check(!fnValid(jsReport).empty(), "schema2 校验：identity.episode_index 不符拒绝");
        jsReport = fnReport();
        jsReport["identity"].erase("generation");
        check(!fnValid(jsReport).empty(), "schema2 校验：identity 缺 generation 拒绝");
        jsReport = fnReport();
        jsReport["configuration"]["config_id"] = "other-config";
        check(!fnValid(jsReport).empty(), "schema2 校验：configuration.config_id 不符拒绝");
        jsReport = fnReport();
        jsReport["configuration"]["qc_rule_version"] = "rules_v9";
        check(!fnValid(jsReport).empty(), "schema2 校验：规则版本不在能力集内拒绝");
        jsReport = fnReport();
        jsReport["inputs"]["annotation"]["digest"] = "other-digest";
        check(!fnValid(jsReport).empty(), "schema2 校验：inputs.annotation.digest 不符拒绝");
        // 派生输入：提交时冻结的版本/摘要参与比对。
        jsReport = fnReport();
        jsReport["inputs"]["derived"]["digest"] = "other-derived";
        workflow::MmReportExpectation expectDerived = fnExpect();
        expectDerived.m_strDerivedDigest = "derived-digest";
        check(!workflow::validateMmReport(jsReport, expectDerived).empty(),
              "schema2 校验：inputs.derived.digest 与冻结值不符拒绝");
        jsReport = fnReport();
        jsReport["inputs"]["derived"]["version"] = 9;
        expectDerived = fnExpect();
        expectDerived.m_strDerivedVersion = "3";
        check(!workflow::validateMmReport(jsReport, expectDerived).empty(),
              "schema2 校验：inputs.derived.version 与冻结值不符拒绝");
        jsReport = fnReport();
        jsReport["mode"] = "legacy_mode";
        check(!fnValid(jsReport).empty(), "schema2 校验：报告模式不符拒绝");
    }
    // 任务侧前提：没有冻结新版模式的 schema=2 报告拒收。
    {
        workflow::MmReportExpectation expect = fnExpect();
        expect.m_bQualityMode = false;
        check(!workflow::validateMmReport(fnReport(), expect).empty(),
              "schema2 校验：任务无 quality_mode 时拒收");
        expect = fnExpect();
        expect.m_strSchemaVersion = "1";
        check(!workflow::validateMmReport(fnReport(), expect).empty(),
              "schema2 校验：任务冻结报告版本为 1 时拒收");
    }
    // decision 与 coverage/issues 自洽。
    {
        sp::Json jsReport = fnReport();
        jsReport["decision"] = "QC_FAILED";
        check(!fnValid(jsReport).empty(), "schema2 校验：decision=QC_FAILED 不是正式结论");
        jsReport = fnReport();
        jsReport["decision"] = "REJECT";
        check(!fnValid(jsReport).empty(), "schema2 校验：REJECT 无 issues 拒绝");
        jsReport["issues"] = sp::Json::array(
            {{{"rule", "MM-T01"}, {"severity", "P0"}, {"reason", "时间列倒退"},
              {"stream", "time_axis"}}});
        check(!fnValid(jsReport).empty(),
              "schema2 校验：REJECT 缺少硬拒绝问题拒绝");
        jsReport["issues"] = sp::Json::array({{{"rule", "MM-T01"}, {"severity", "P0"},
                                               {"reason", "时间列倒退"},
                                               {"stream", "time_axis"},
                                               {"hard_reject", true}}});
        check(fnValid(jsReport).empty(), "schema2 校验：REJECT 带硬拒绝问题通过");
        jsReport = fnReport();
        jsReport["decision"] = "PASS";
        jsReport["coverage"][3]["result"] = "finding";
        check(!fnValid(jsReport).empty(), "schema2 校验：PASS 带 finding 拒绝");
        jsReport = fnReport();
        jsReport["decision"] = "PASS";
        jsReport["coverage"][2]["result"] = "unknown";
        check(!fnValid(jsReport).empty(), "schema2 校验：PASS 带 unknown 拒绝");
        jsReport = fnReport();
        jsReport["decision"] = "PASS";
        jsReport["coverage"][6]["execution"] = "completed";
        jsReport["coverage"][6]["result"] = "clear";
        jsReport["training_blockers"] = sp::Json::array();
        check(fnValid(jsReport).empty(), "schema2 校验：全部 clear 的 PASS 通过");
        jsReport["issues"] = sp::Json::array(
            {{{"rule", "R21"}, {"severity", "P2"}, {"reason", "候选事件"}}});
        check(!fnValid(jsReport).empty(), "schema2 校验：PASS 带非提示级问题拒绝");
        jsReport["issues"] = sp::Json::array(
            {{{"rule", "R23"}, {"severity", "P2"}, {"reason", "提示补齐"},
              {"stream", "arm/left"}}});
        check(fnValid(jsReport).empty(), "schema2 校验：PASS 允许提示级问题");
    }
    // issues 元素形状与 evidence_index 引用闭合。
    {
        sp::Json jsReport = fnReport();
        jsReport["issues"] = sp::Json::array(
            {{{"rule", "R01"}, {"severity", "P1"}, {"stream", "arm/left"}}});
        check(!fnValid(jsReport).empty(), "schema2 校验：issues 缺 reason 拒绝");
        jsReport = fnReport();
        jsReport["evidence_index"] = sp::Json::array({{{"source", "x"}}});
        check(!fnValid(jsReport).empty(), "schema2 校验：证据条目无可解析引用拒绝");
        jsReport = fnReport();
        jsReport["evidence_index"] = sp::Json::array({{{"path", "qc/evidence/0/e.json"}}});
        check(fnValid(jsReport).empty(), "schema2 校验：path 证据条目形状合法通过");
        jsReport = fnReport();
        jsReport["evidence_index"] = sp::Json::array({{{"blob_id", "blob-1"}}});
        check(!fnValid(jsReport).empty(),
              "schema2 校验：无 path 的旧形态证据拒绝");
        check(!workflow::validateMmReportEvidence(
                   jsReport, evidenceBlobExpectation({"blob-1"}, {"blob-1"}), fnNoBlob)
                   .empty(),
              "schema2 校验：证据闭包不再接受 blob_id 形态");
        jsReport = fnReport();
        jsReport["training_blockers"] = "not-array";
        check(!fnValid(jsReport).empty(), "schema2 校验：training_blockers 非数组拒绝");
    }

    // qc_ref 投影：schema=2 的新字段齐全，coverage 原样保留。
    const sp::Json jsQcRef = workflow::mmReportQcRef(fnReport());
    check(jsQcRef.value("quality_mode", std::string()) ==
                  workflow::kQualityModeAnnotatedMultimodalV1 &&
              jsQcRef.value("quality_config_id", std::string()) == "config-id" &&
              jsQcRef.value("quality_config_digest", std::string()) == "config-digest" &&
              jsQcRef.value("quality_report_schema_version", std::string()) == "2" &&
              jsQcRef.value("quality_generation", uint64_t{0}) == 1 &&
              jsQcRef.value("quality_attempt", uint64_t{0}) == 1,
          "qc_ref：schema2 身份与配置字段齐全（got " + jsQcRef.dump() + "）");
    check(jsQcRef.value("coverage", sp::Json::array()) == fnReport()["coverage"] &&
              jsQcRef.value("training_blockers", sp::Json::array()) ==
                  sp::Json::array({"stream_insufficient:gripper/right"}) &&
              jsQcRef.value("limitations", sp::Json::array()).size() == 1,
          "qc_ref：coverage/training_blockers/limitations 原样投影");
}

void testMmReportFlowUpdate(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "mm-report-flow");
    const std::string strPackage = "mm-package";
    const sp::Json jsFlow = {{"project_id", kProject}, {"package_id", strPackage},
        {"episode_index", 0}, {"state", "QC_RUNNING"}, {"revision", 3}, {"round", 1},
        {"attempt", 1}, {"submission_id", "submission-1"}, {"task_id", "task-1"},
        {"generation", 1}};
    fixture.put(workflow::key(kProject, strPackage, 0), jsFlow);
    const auto fnTask = [&](const sp::Json &jsQualityResult) {
        return sp::Json{{"task_id", "task-1"}, {"project_id", kProject},
            {"source_package_id", strPackage}, {"state", "SUCCEEDED"},
            {"parameters", {{"episodes", sp::Json::array({0})}, {"workflow_round", 1}}},
            {"quality_result", jsQualityResult}};
    };
    // schema=2：qc_ref 新字段同步进流转顶层，machine_decision/issues/qc_ref 语义不变。
    {
        sp::Json jsQcRef = workflow::mmReportQcRef(mmReportFixture());
        jsQcRef["package_id"] = strPackage;
        jsQcRef["version"] = 3;
        const sp::Json jsQualityResult = {{"decision", "REVIEW"}, {"issues", sp::Json::array()},
                                          {"qc_ref", jsQcRef}};
        std::vector<MetaState::RawWrite> vWrites;
        workflow::appendTaskState(*fixture.m_pMeta, fnTask(jsQualityResult), vWrites);
        check(!vWrites.empty() && fixture.m_pMeta->applyBatch(vWrites),
              "流转投影：schema2 结果落盘");
        const sp::Json jsAfter =
            workflow::read(*fixture.m_pMeta, workflow::key(kProject, strPackage, 0));
        check(jsAfter.value("state", "") == "AWAITING_REVIEW" &&
                  jsAfter.value("machine_decision", "") == "REVIEW" &&
                  jsAfter.value("qc_ref", sp::Json::object()) == jsQcRef,
              "流转投影：结论与 qc_ref 原样保留");
        check(jsAfter.value("generation", uint64_t{0}) == 1 &&
                  jsAfter.value("quality_mode", std::string()) ==
                      workflow::kQualityModeAnnotatedMultimodalV1 &&
                  jsAfter.value("quality_config_id", std::string()) == "config-id" &&
                  jsAfter.value("quality_config_digest", std::string()) == "config-digest" &&
                  jsAfter.value("quality_report_schema_version", std::string()) == "2" &&
                  jsAfter.value("quality_attempt", uint64_t{0}) == 1,
              "流转投影：generation 与 quality_* 写入流转（got " + jsAfter.dump() + "）");
        check(jsAfter.value("coverage", sp::Json::array()) ==
                      mmReportFixture()["coverage"] &&
                  jsAfter.value("training_blockers", sp::Json::array()) ==
                      sp::Json::array({"stream_insufficient:gripper/right"}),
              "流转投影：coverage 与 training_blockers 写入流转");
    }
    // schema=1：旧 qc_ref 形状不追加任何新键。
    {
        const std::string strLegacyPackage = "legacy-package";
        fixture.put(workflow::key(kProject, strLegacyPackage, 0),
                    {{"project_id", kProject}, {"package_id", strLegacyPackage},
                     {"episode_index", 0}, {"state", "QC_RUNNING"}, {"revision", 1},
                     {"round", 1}, {"task_id", "legacy-task"}});
        const sp::Json jsQcRef = {{"package_id", strLegacyPackage}, {"version", 2},
                                  {"report_sha256", "legacy-sha"}};
        sp::Json jsTask = fnTask({{"decision", "PASS"}, {"issues", sp::Json::array()},
                                  {"qc_ref", jsQcRef}});
        jsTask["task_id"] = "legacy-task";
        jsTask["source_package_id"] = strLegacyPackage;
        std::vector<MetaState::RawWrite> vWrites;
        workflow::appendTaskState(*fixture.m_pMeta, jsTask, vWrites);
        check(!vWrites.empty() && fixture.m_pMeta->applyBatch(vWrites),
              "流转投影：schema1 结果落盘");
        const sp::Json jsAfter =
            workflow::read(*fixture.m_pMeta, workflow::key(kProject, strLegacyPackage, 0));
        check(jsAfter.value("qc_ref", sp::Json::object()) == jsQcRef &&
                  !jsAfter.contains("quality_mode") && !jsAfter.contains("coverage") &&
                  !jsAfter.contains("training_blockers") && !jsAfter.contains("quality_attempt"),
              "流转投影：schema1 不写新版字段（got " + jsAfter.dump() + "）");
    }
}

// 显式复检（§5.3）：管理员新建检查代次，沿用冻结配置与输入，旧审核归档且清单不动。
void testWorkflowRecheckGeneration(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "recheck-generation");
    const std::string strPackage = "recheck-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    const std::string strTaskId = "task-generation-1";
    const std::string strSnapshotId = "snap-recheck";
    const sp::Json jsQcRef = {{"package_id", "qc-package"}, {"version", 1},
        {"report_sha256", "report-1"}, {"quality_generation", 1}, {"quality_attempt", 1},
        {"quality_report_schema_version", "2"}};
    auto fnTask = [&](const std::string &strState) {
        return sp::Json{{"task_id", strTaskId}, {"project_id", kProject}, {"state", strState},
            {"source_package_id", strPackage}, {"source_version", 3},
            {"converter", "lerobot-event-qc"},
            {"parameters", {{"workflow_round", 1}, {"submission_id", "submission-recheck"},
                            {"annotation_digest", "ann-digest"},
                            {"episodes", sp::Json::array({0})}}},
            {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
            {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
            {"quality_report_schema_version", "2"}, {"quality_generation", 1},
            {"quality_attempt", 1},
            {"required_capabilities", {{"converter", "lerobot-event-qc"},
                {"modes", sp::Json::array({workflow::kQualityModeAnnotatedMultimodalV1})},
                {"report_schema_versions", sp::Json::array({"2"})},
                {"qc_rule_versions", sp::Json::array({"rules_v1"})},
                {"extractor_versions", sp::Json::array({"extractor_v1"})}}},
            {"worker_id", "worker-1"}, {"progress", 100}, {"lease_expires_ms", 123},
            {"quality_result", {{"decision", "REVIEW"}}},
            {"completed_at", "2026-05-28T00:00:00Z"}};
    };
    auto fnFlow = [&](bool bQualityMode) {
        sp::Json jsFlow = {{"project_id", kProject}, {"package_id", strPackage},
            {"episode_index", 0}, {"state", "APPROVED"}, {"revision", 7}, {"round", 1},
            {"attempt", 1}, {"submission_id", "submission-recheck"},
            {"annotation_digest", "ann-digest"}, {"task_id", strTaskId},
            {"qc_ref", jsQcRef}, {"machine_decision", "REVIEW"},
            {"issues", sp::Json::array({{{"issue_id", "i-1"}}})},
            {"coverage", sp::Json::array()},
            {"training_blockers", sp::Json::array({"camera_missing:right_wrist"})},
            {"review", {{"review_id", "review-1"}, {"decision", "ACCEPT"}, {"round", 1},
                        {"generation", 1}, {"qc_ref", jsQcRef}}}};
        if (bQualityMode) {
            jsFlow["quality_mode"] = workflow::kQualityModeAnnotatedMultimodalV1;
            jsFlow["quality_config_id"] = "config-a";
            jsFlow["quality_config_digest"] = "digest-a";
            jsFlow["quality_report_schema_version"] = "2";
            jsFlow["generation"] = 1;
        }
        return jsFlow;
    };
    auto fnSeed = [&](bool bQualityMode, const std::string &strTaskState) {
        fixture.put(strFlowKey, fnFlow(bQualityMode));
        fixture.put(keyConversion(strTaskId), fnTask(strTaskState));
        fixture.put(snapshotKeyForTest(strSnapshotId),
            {{"schema_version", 1}, {"snapshot_id", strSnapshotId}, {"project_id", kProject},
             {"state", "FROZEN"}, {"delivery_status", "ACTIVE"}, {"revision", 2},
             {"frozen_members", sp::Json::array({{{"package_id", strPackage},
                                                  {"episode_index", 0},
                                                  {"annotation_digest", "ann-digest"}}})}});
    };
    auto fnInput = [&](const sp::Json &jsOverrides) {
        sp::Json jsInput = {{"package_id", strPackage}, {"episode_index", 0},
            {"expected_revision", 7}, {"qc_ref", jsQcRef},
            {"reason", "更换规则版本后显式复检"}};
        for (auto iter = jsOverrides.begin(); iter != jsOverrides.end(); ++iter)
            jsInput[iter.key()] = iter.value();
        return jsInput;
    };
    auto fnRun = [&](const sp::Json &jsInput, const std::string &strKey) {
        return fixture.apply(fixture.commandNew("recheck", strKey, jsInput));
    };
    auto fnExpect = [&](const sp::Json &jsInput, const std::string &strKey,
                        const std::string &strCode, const std::string &strWhat) {
        const sp::Json jsResult = fnRun(jsInput, strKey);
        check(!jsResult.value("ok", true) && jsResult.value("code", "") == strCode,
              strWhat + "（got " + jsResult.dump() + "）");
    };

    fnSeed(true, "SUCCEEDED");
    fnExpect(fnInput({{"reason", ""}}), "recheck-no-reason", "invalid_request",
             "复检：必须填写原因");
    fnExpect(fnInput({{"reason", std::string(4097, 'x')}}), "recheck-long-reason",
             "invalid_request", "复检：原因超过 4096 字节被拒");
    fnExpect(fnInput({{"config_id", "config-b"}}), "recheck-config", "invalid_request",
             "复检：目标配置必须等于流转冻结值");
    fnExpect(fnInput({{"expected_revision", 6}}), "recheck-revision", "workflow_conflict",
             "复检：修订号不匹配按冲突拒绝");
    fnExpect(fnInput({{"qc_ref", sp::Json{{"report_sha256", "report-other"}}}}),
             "recheck-qc-ref", "qc_stale", "复检：qc_ref 与当前依据不一致须重看结果");
    fnSeed(false, "SUCCEEDED");
    fnExpect(fnInput({}), "recheck-legacy", "invalid_request",
             "复检：旧模式流转不能创建新代次");
    fnSeed(true, "RUNNING");
    fnExpect(fnInput({}), "recheck-running", "invalid_state",
             "复检：活动执行期间不能叠加创建");
    fnSeed(true, "QUEUED");
    fnExpect(fnInput({}), "recheck-queued", "invalid_state",
             "复检：排队中的任务同样视为活动执行");

    // 非管理员：即使持有 quality.review 也不能发起复检。
    const std::string strReader = "recheck-reader";
    const std::string strReaderSession = sp::sha256Hex("recheck-reader-session");
    check(sp::parseJsonStrict(applyCommandForTest(fixture.m_engine,
              cmd::encodeCreateWebUser(strReader, strReader, strReader, "unused-hash", strReader,
                                       kNow)), "recheck reader")
              .value("ok", false), "复检权限：创建非管理员用户");
    WebUserProjectRecord grant;
    grant.m_strUserId = strReader;
    grant.m_strProjectId = kProject;
    grant.m_jsPermissions = sp::Json::array({"data.read", "quality.review"});
    grant.m_bCanWrite = true;
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), keyUserProject(strReader, kProject),
                                      encodeUserProject(grant)), "复检权限：审核授权");
    check(sp::parseJsonStrict(applyCommandForTest(fixture.m_engine,
              cmd::encodeCreateWebSession(strReaderSession, strReader, kProject, "program",
                                          "metadata", kNow, kNow + 3600000, "")),
              "recheck reader session")
              .value("ok", false), "复检权限：非管理员会话");
    fnSeed(true, "SUCCEEDED");
    const int64_t i64RecheckBefore = metricCounter("sp_quality_recheck_total");
    const sp::Json jsForbidden = fixture.apply(fixture.commandAs(
        strReader, strReaderSession, "recheck", "recheck-forbidden", fnInput({})));
    check(jsForbidden.value("code", "") == "forbidden",
          "复检：非项目管理员返回 forbidden（got " + jsForbidden.dump() + "）");
    check(metricCounter("sp_quality_recheck_total") == i64RecheckBefore,
          "复检指标：被拒的复检不计数");

    // 成功：generation+1、attempt=1、新任务身份与旧审核归档。
    fnSeed(true, "SUCCEEDED");
    const sp::Json jsInput = fnInput({{"config_id", "config-a"}});
    const sp::Json jsResult = fnRun(jsInput, "recheck-ok");
    check(jsResult.value("ok", false), "复检：合法请求成功（" + jsResult.dump() + "）");
    // 契约（include/engine/engine_internal.h:84-93）：recheck_created 只出现在 apply 外层
    // envelope 且值为 JSON true；业务 response 与幂等记录都不得带该键，否则重放会重复计数。
    check(jsResult.contains("recheck_created") && jsResult["recheck_created"] == sp::Json(true),
          "复检指标：apply 外层 envelope 精确返回 recheck_created=true（got " + jsResult.dump() + "）");
    check(!jsResult.value("response", sp::Json::object()).contains("recheck_created"),
          "复检指标：业务 response 不含 recheck_created（got " + jsResult.dump() + "）");
    check(metricCounter("sp_quality_recheck_total") == i64RecheckBefore,
          "复检指标：apply 不计数（由 Leader 计数）");
    const sp::Json jsResponse = jsResult.value("response", sp::Json::object());
    const std::string strNewTaskId =
        sp::sha256Hex("submission-recheck/qc/2/1").substr(0, 32);
    check(jsResponse.value("state", "") == "QC_QUEUED" &&
              jsResponse.value("task_id", "") == strNewTaskId &&
              jsResponse.value("generation", 0ULL) == 2ULL &&
              jsResponse.value("attempt", 0ULL) == 1ULL &&
              jsResponse.value("revision", 0ULL) == 8ULL,
          "复检：响应只回状态、任务身份、代次与修订号（got " + jsResponse.dump() + "）");
    const sp::Json jsFlowAfter = workflow::read(*fixture.m_pMeta, strFlowKey);
    check(jsFlowAfter.value("state", "") == "QC_QUEUED" &&
              jsFlowAfter.value("task_id", "") == strNewTaskId &&
              jsFlowAfter.value("generation", 0ULL) == 2ULL &&
              jsFlowAfter.value("attempt", 0) == 1,
          "复检：流转进入新一代检查");
    check(!jsFlowAfter.contains("review") && !jsFlowAfter.contains("qc_ref") &&
              !jsFlowAfter.contains("machine_decision") && !jsFlowAfter.contains("issues") &&
              !jsFlowAfter.contains("coverage") && !jsFlowAfter.contains("training_blockers"),
          "复检：当前审核与上一代检查结论被清空（got " + jsFlowAfter.dump() + "）");
    check(jsFlowAfter.value("previous_review", sp::Json::object())
                  .value("review_id", "") == "review-1" &&
              jsFlowAfter.value("previous_review", sp::Json::object())
                      .value("decision", "") == "ACCEPT",
          "复检：原审核归档为 previous_review（批准失效）");
    const sp::Json jsNewTask = workflow::read(*fixture.m_pMeta, keyConversion(strNewTaskId));
    check(jsNewTask.value("state", "") == "QUEUED" &&
              jsNewTask.value("quality_generation", 0ULL) == 2ULL &&
              jsNewTask.value("quality_attempt", 0ULL) == 1ULL &&
              jsNewTask.value("quality_config_id", "") == "config-a" &&
              jsNewTask.value("quality_config_digest", "") == "digest-a" &&
              jsNewTask.value("required_capabilities", sp::Json::object())
                      .value("report_schema_versions", sp::Json::array()) ==
                  sp::Json::array({"2"}) &&
              !jsNewTask.contains("quality_result") && !jsNewTask.contains("completed_at"),
          "复检：新任务沿用冻结配置与能力要求并清空结果（got " + jsNewTask.dump() + "）");
    const sp::Json jsOldTask = workflow::read(*fixture.m_pMeta, keyConversion(strTaskId));
    check(jsOldTask.value("state", "") == "SUCCEEDED" &&
              jsOldTask.value("quality_generation", 0ULL) == 1ULL,
          "复检：旧任务保留为历史记录");
    const sp::Json jsSnapshot = workflow::read(*fixture.m_pMeta,
                                               snapshotKeyForTest(strSnapshotId));
    check(jsSnapshot.value("delivery_status", "") == "ACTIVE" &&
              jsSnapshot.value("revision", 0) == 2,
          "复检：冻结清单与交付状态不动");
    const std::string strHistoryKey = "quality/round/" + encodeSegment(kProject) +
        encodeSegment(strPackage) + encodeSegment("0") + encodeSegment("1");
    check(workflow::read(*fixture.m_pMeta, strHistoryKey).value("generation", 0ULL) == 2ULL,
          "复检：历史副本记入新一代检查");
    const sp::Json jsReplay = fnRun(jsInput, "recheck-ok");
    check(jsReplay.value("response", sp::Json::object())
                  .value("task_id", "") == strNewTaskId &&
              !jsReplay.value("response", sp::Json::object()).contains("replayed"),
          "复检：同一幂等编号重放返回首次结果原文");
    check(metricCounter("sp_quality_recheck_total") == i64RecheckBefore,
          "复检指标：同编号重放不再计数");
}

// 审核绑定 generation 与可接受限制（§8.1）：字段完整性、报告标记与禁止范围。
void testWorkflowReviewGenerationAndLimitation(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "review-generation-limit");
    const std::string strPackage = "review-generation-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    const std::string strLeaseToken = "review-generation-lease";
    const sp::Json jsQcRef = {{"package_id", "qc-package"}, {"version", 1},
        {"report_sha256", "report-2"}, {"quality_generation", 2}, {"quality_attempt", 1},
        {"quality_report_schema_version", "2"}};
    const sp::Json jsIssueVerified = {{"issue_id", "issue-verified"}, {"rule", "R10"},
                                      {"severity", "P0"}, {"reason", "物理冲突"}};
    const sp::Json jsIssueLimit = {{"issue_id", "issue-limit"}, {"rule", "R17"},
                                   {"severity", "P2"}, {"reason", "证据类别不足"},
                                   {"acceptable_limitation", true}};
    const sp::Json jsIssueUnmarked = {{"issue_id", "issue-unmarked"}, {"rule", "R22"},
                                      {"severity", "P2"}, {"reason", "标识可疑"}};
    const sp::Json jsIssueHard = {{"issue_id", "issue-hard"}, {"rule", "R15"},
                                  {"severity", "P2"}, {"reason", "完整性硬错误"},
                                  {"acceptable_limitation", true}};
    const sp::Json jsIssueConfig = {{"issue_id", "issue-config"}, {"rule", "R21"},
                                    {"severity", "P2"}, {"reason", "摘要过期"},
                                    {"acceptable_limitation", true}};
    const sp::Json jsIssues = sp::Json::array(
        {jsIssueVerified, jsIssueLimit, jsIssueUnmarked, jsIssueHard, jsIssueConfig});
    // 可接受限制的证据引用：质检结果清单内且已提交的 Blob。
    check(fixture.m_pMeta->putPackageVersion("qc-package", 1,
              sp::dumpJson({{"package_id", "qc-package"}, {"version", 1}, {"state", "PUBLISHED"},
                            {"created_at", "2026-05-28T00:00:00Z"},
                            {"manifest", {{"metadata", sp::Json::object()},
                                          {"entries",
                                           sp::Json::array({{{"path", "qc/evidence.mp4"},
                                                             {"role", "auxiliary"},
                                                             {"blob_id", "blob-evidence"}},
                                                            {{"path", "qc/large.mp4"},
                                                             {"role", "auxiliary"},
                                                             {"blob_id", "blob-large"}}})}}}})),
          "审核代次：质检版本");
    ObjectRecord evidence;
    evidence.m_strObjectId = "blob-evidence";
    evidence.m_strTenant = kProject;
    evidence.m_u64Size = 10;
    evidence.m_u32ChunkCount = 1;
    evidence.m_u64Version = 1;
    evidence.m_eState = ObjectState::kCommitted;
    evidence.i64CreatedAtMs = kNow;
    evidence.m_strSha256 = "sha-evidence";
    evidence.m_vChunks = {ChunkRef{0, "chunk-evidence", 10}};
    check(fixture.m_pMeta->putObject(evidence), "审核代次：证据 Blob");
    auto fnSeed = [&](const std::string &strMachineDecision) {
        fixture.put(strFlowKey,
            {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
             {"state", "AWAITING_REVIEW"}, {"revision", 5}, {"round", 1}, {"attempt", 1},
             {"generation", 2}, {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
             {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
             {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
             {"submission_id", "submission-review"}, {"annotation_digest", "ann-digest"},
             {"task_id", "task-review"}, {"qc_ref", jsQcRef},
             {"machine_decision", strMachineDecision}, {"issues", jsIssues}});
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = kProject;
        episode.m_strPackageId = strPackage;
        episode.m_u64EpisodeIndex = 0;
        episode.m_u64PublishedVersion = 1;
        episode.m_strLeaseUserId = fixture.m_strUser;
        episode.m_strLeasePurpose = "review";
        episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
        episode.i64LeaseExpiresMs = kNow + 60000;
        check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
                  keyAnnotationEpisode(kProject, strPackage, 0), encodeAnnotationEpisode(episode)),
              "审核代次：审核租约");
    };
    auto fnLimitResolution = [&](const sp::Json &jsOverrides) {
        sp::Json jsResolution = {{"issue_id", "issue-limit"}, {"status", "accepted_limitation"},
            {"reason", "画面遮挡无法复核该区间"},
            {"window_us", sp::Json::array({100, 200})},
            {"confirmed_facts", sp::Json::array({"该区间画面被遮挡"})},
            {"unknown_facts", sp::Json::array({"遮挡期间的抓取细节"})},
            {"evidence", sp::Json::array({{{"blob_id", "blob-evidence"},
                                            {"path", "qc/evidence.mp4"}}})},
            {"training_impact", "blocks"}};
        for (auto iter = jsOverrides.begin(); iter != jsOverrides.end(); ++iter)
            jsResolution[iter.key()] = iter.value();
        return jsResolution;
    };
    auto fnInput = [&](const sp::Json &jsLimitResolution, const sp::Json &jsOverrides) {
        sp::Json jsResolutions = sp::Json::array({
            {{"issue_id", "issue-verified"}, {"status", "verified"}, {"reason", "已对照画面核实"}},
            jsLimitResolution,
            {{"issue_id", "issue-unmarked"}, {"status", "verified"}, {"reason", "已核实"}},
            {{"issue_id", "issue-hard"}, {"status", "verified"}, {"reason", "已确认"}},
            {{"issue_id", "issue-config"}, {"status", "verified"}, {"reason", "已确认"}}});
        sp::Json jsInput = {{"package_id", strPackage}, {"episode_index", 0},
            {"expected_revision", 5}, {"round", 1}, {"generation", 2},
            {"qc_ref", jsQcRef}, {"lease_token", strLeaseToken},
            {"decision", "ACCEPT"}, {"reason", "复核通过"},
            {"issue_resolutions", jsResolutions}};
        for (auto iter = jsOverrides.begin(); iter != jsOverrides.end(); ++iter)
            jsInput[iter.key()] = iter.value();
        return jsInput;
    };
    auto fnReview = [&](const sp::Json &jsInput, const std::string &strKey) {
        return fixture.apply(fixture.commandNew("review", strKey, jsInput));
    };
    auto fnExpect = [&](const sp::Json &jsInput, const std::string &strKey,
                        const std::string &strCode, const std::string &strWhat) {
        const sp::Json jsResult = fnReview(jsInput, strKey);
        check(!jsResult.value("ok", true) && jsResult.value("code", "") == strCode,
              strWhat + "（got " + jsResult.dump() + "）");
    };

    fnSeed("REVIEW");
    sp::Json jsNoGeneration = fnInput(fnLimitResolution({}), {});
    jsNoGeneration.erase("generation");
    fnExpect(jsNoGeneration, "review-no-generation", "invalid_request",
             "审核代次：新版审核缺 generation 按非法请求拒绝");
    fnExpect(fnInput(fnLimitResolution({}), {{"generation", 1}}), "review-old-generation",
             "qc_stale", "审核代次：generation 不匹配须重看当前结果");

    // 逐项缺字段：任何一项都不能省。
    fnExpect(fnInput(fnLimitResolution({{"window_us", sp::Json::array({100})}}), {}),
             "review-limit-window", "invalid_request", "限制审核：window_us 必须是两整数");
    fnExpect(fnInput(fnLimitResolution({{"confirmed_facts", sp::Json::array()}}), {}),
             "review-limit-confirmed", "invalid_request", "限制审核：已确认事实不能为空");
    fnExpect(fnInput(fnLimitResolution({{"unknown_facts", sp::Json::array()}}), {}),
             "review-limit-unknown", "invalid_request", "限制审核：未知事实不能为空");
    fnExpect(fnInput(fnLimitResolution({{"reason", ""}}), {}), "review-limit-reason",
             "invalid_request", "限制审核：理由不能为空");
    fnExpect(fnInput(fnLimitResolution({{"evidence", sp::Json::array()}}), {}),
             "review-limit-evidence", "invalid_request", "限制审核：证据不能为空");
    fnExpect(fnInput(fnLimitResolution({{"training_impact", ""}}), {}),
             "review-limit-impact", "invalid_request", "限制审核：必须说明训练影响");
    fnExpect(fnInput(fnLimitResolution({{"evidence",
                  sp::Json::array({{{"blob_id", "blob-missing"}}})}}), {}),
             "review-limit-evidence-missing", "invalid_request",
             "限制审核：证据必须命中质检结果清单");
    fnExpect(fnInput(fnLimitResolution({{"issue_id", "issue-unmarked"}}), {}),
             "review-limit-unmarked", "invalid_request",
             "限制审核：报告未标记可接受的问题拒绝");
    fnExpect(fnInput(fnLimitResolution({{"issue_id", "issue-hard"}}), {}),
             "review-limit-hard", "invalid_request", "限制审核：硬拒绝问题不能用限制换取批准");
    fnExpect(fnInput(fnLimitResolution({{"issue_id", "issue-config"}}), {}),
             "review-limit-config", "invalid_request",
             "限制审核：身份/配置类问题不能用限制换取批准");

    // REJECT 结论下 ACCEPT（含限制）仍禁止。
    fnSeed("REJECT");
    fnExpect(fnInput(fnLimitResolution({}), {}), "review-reject-accept", "invalid_state",
             "审核代次：REJECT 下批准仍被拒绝");

    // 成功：review 原样保留确认项并绑定代次，limitations 累积到流转。
    fnSeed("REVIEW");
    const sp::Json jsAccepted = fnReview(fnInput(fnLimitResolution({}), {}), "review-limit-ok");
    check(jsAccepted.value("ok", false), "限制审核：合法请求成功（" + jsAccepted.dump() + "）");
    const sp::Json jsFlowAfter = workflow::read(*fixture.m_pMeta, strFlowKey);
    check(jsFlowAfter.value("state", "") == "APPROVED" &&
              jsFlowAfter.value("review", sp::Json::object()).value("generation", 0ULL) == 2ULL,
          "审核代次：判定写入当前 generation（got " + jsFlowAfter.dump() + "）");
    const sp::Json jsReviewBody = jsFlowAfter.value("review", sp::Json::object());
    check(jsReviewBody.value("issue_resolutions", sp::Json::array()).size() == 5,
          "限制审核：review 原样保留全部问题确认");
    const sp::Json jsLimitations = jsFlowAfter.value("limitations", sp::Json::array());
    check(jsLimitations.size() == 1 &&
              jsLimitations[0].value("issue_id", "") == "issue-limit" &&
              jsLimitations[0].value("training_impact", "") == "blocks" &&
              jsLimitations[0].value("window_us", sp::Json::array()) ==
                  sp::Json::array({100, 200}) &&
              jsLimitations[0].value("review_id", "") ==
                  jsReviewBody.value("review_id", std::string()) &&
              jsLimitations[0].value("generation", 0ULL) == 2ULL &&
              jsLimitations[0].value("evidence", sp::Json::array()).size() == 1,
          "限制审核：限制记录带审核人、代次与证据累积到流转（got " +
              jsLimitations.dump() + "）");

    // path 形态证据（新前端）：摘要与大小必须与质检版本对象一致。
    fnSeed("REVIEW");
    const sp::Json jsPathEvidence = fnLimitResolution(
        {{"evidence", sp::Json::array({{{"path", "qc/evidence.mp4"},
                                        {"sha256", "sha-evidence"}, {"size", 10}}})}});
    check(fnReview(fnInput(jsPathEvidence, {}), "review-limit-path")
              .value("ok", false),
          "限制审核：path 形态证据通过");
    fnSeed("REVIEW");
    fnExpect(fnInput(fnLimitResolution({{"evidence",
                                         sp::Json::array({{{"path", "qc/missing.mp4"},
                                                           {"sha256", "sha-evidence"},
                                                           {"size", 10}}})}}),
                   {}),
             "review-limit-path-missing", "invalid_request",
             "限制审核：path 不在质检结果清单内拒绝");
    fnSeed("REVIEW");
    fnExpect(fnInput(fnLimitResolution({{"evidence",
                                         sp::Json::array({{{"path", "qc/evidence.mp4"},
                                                           {"sha256", std::string(64, 'f')},
                                                           {"size", 10}}})}}),
                   {}),
             "review-limit-path-sha", "invalid_request",
             "限制审核：path 证据摘要与对象不符拒绝");
    fnSeed("REVIEW");
    fnExpect(fnInput(fnLimitResolution({{"evidence",
                                         sp::Json::array({{{"path", "qc/evidence.mp4"},
                                                           {"sha256", "sha-evidence"},
                                                           {"size", 11}}})}}),
                   {}),
             "review-limit-path-size", "invalid_request",
             "限制审核：path 证据大小与对象不符拒绝");
    // 超过 4MiB 的证据按对象元数据拒绝（正文复核在请求侧）。
    ObjectRecord largeEvidence;
    largeEvidence.m_strObjectId = "blob-large";
    largeEvidence.m_strTenant = kProject;
    largeEvidence.m_u64Size = (4ULL << 20) + 1;
    largeEvidence.m_u32ChunkCount = 1;
    largeEvidence.m_u64Version = 1;
    largeEvidence.m_eState = ObjectState::kCommitted;
    largeEvidence.i64CreatedAtMs = kNow;
    largeEvidence.m_strSha256 = "sha-large";
    largeEvidence.m_vChunks = {ChunkRef{0, "chunk-large", (4ULL << 20) + 1}};
    check(fixture.m_pMeta->putObject(largeEvidence), "限制审核：超限证据对象落盘");
    fnSeed("REVIEW");
    fnExpect(fnInput(fnLimitResolution({{"evidence",
                                         sp::Json::array({{{"path", "qc/large.mp4"},
                                                           {"sha256", "sha-large"},
                                                           {"size", (4ULL << 20) + 1}}})}}),
                   {}),
             "review-limit-path-large", "invalid_request",
             "限制审核：path 证据超过 4MiB 拒绝");
}

// 审核定义绑定：config_digest 与 label_definitions_digest 写入 review 并复核冻结值。
void testReviewDefinitionBinding(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "review-definition-binding");
    WorkflowFixture fixture(pathRoot / "review-definition-binding");
    const std::string strPackage = "definition-binding-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    const std::string strLeaseToken = "definition-binding-lease";
    const sp::Json jsQcRef = {{"package_id", "qc-package"}, {"version", 1},
        {"report_sha256", "report-binding"}, {"quality_generation", 1},
        {"quality_report_schema_version", "2"}};
    const sp::Json jsLabels = sp::Json::array(
        {{{"label_id", "label-pick"}, {"name", "抓取"}, {"event_kind", "interval"},
          {"start_definition", "夹爪闭合起点"}, {"end_definition", "夹爪张开止点"},
          {"arm_requirement", "required"}, {"allowed_arms", sp::Json::array({"left", "right"})}}});
    fixture.put(keyConversion("task-binding"),
                {{"task_id", "task-binding"}, {"project_id", kProject},
                 {"source_package_id", strPackage}, {"state", "SUCCEEDED"},
                 {"parameters", {{"workflow_round", 1}, {"episodes", sp::Json::array({uint64_t{0}})},
                                 {"quality_config", {{"config_contract_version", "1"},
                                                     {"labels", jsLabels}}}}}});
    fixture.put(strFlowKey,
        {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
         {"state", "AWAITING_REVIEW"}, {"revision", 5}, {"round", 1}, {"attempt", 1},
         {"generation", 1}, {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
         {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
         {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
         {"submission_id", "submission-binding"}, {"annotation_digest", "ann-binding"},
         {"task_id", "task-binding"}, {"qc_ref", jsQcRef},
         {"machine_decision", "REVIEW"}, {"issues", sp::Json::array()},
         {"submitted_episode", {{"outcome", "success"}, {"events", sp::Json::array()}}}});
    {
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = kProject;
        episode.m_strPackageId = strPackage;
        episode.m_u64EpisodeIndex = 0;
        episode.m_u64PublishedVersion = 1;
        episode.m_strLeaseUserId = fixture.m_strUser;
        episode.m_strLeasePurpose = "review";
        episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
        episode.i64LeaseExpiresMs = kNow + 60000;
        check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
                  keyAnnotationEpisode(kProject, strPackage, 0), encodeAnnotationEpisode(episode)),
              "定义绑定：审核租约");
    }
    const std::string strLabelDigest = workflow::labelDefinitionsDigest(jsLabels);
    check(strLabelDigest.size() == 64, "定义绑定：标签定义摘要为 64 位十六进制");
    const sp::Json jsLabelsReordered = sp::Json::array(
        {sp::Json{{"name", "抓取"}, {"label_id", "label-pick"}, {"event_kind", "interval"},
                  {"start_definition", "夹爪闭合起点"}, {"end_definition", "夹爪张开止点"},
                  {"arm_requirement", "required"},
                  {"allowed_arms", sp::Json::array({"right", "left"})}}});
    check(workflow::labelDefinitionsDigest(jsLabelsReordered) == strLabelDigest,
          "定义绑定：字段顺序与 allowed_arms 顺序不影响摘要");
    auto fnInput = [&](const std::string &strDecision, const sp::Json &jsBasis) {
        sp::Json jsInput = {{"package_id", strPackage}, {"episode_index", 0},
            {"expected_revision", 5}, {"round", 1}, {"generation", 1},
            {"qc_ref", jsQcRef}, {"lease_token", strLeaseToken},
            {"decision", strDecision}, {"reason", "复核通过"},
            {"issue_resolutions", sp::Json::array()},
            {"event_confirmations", sp::Json::array()}};
        if (!jsBasis.is_null()) jsInput["empty_event_basis"] = jsBasis;
        return jsInput;
    };
    auto fnReview = [&](const sp::Json &jsInput, const std::string &strKey,
                        const sp::Json &jsFrozenDigest) {
        sp::Json jsCommand = fixture.commandNew("review", strKey, jsInput);
        jsCommand["quality_interpretation_version"] = uint64_t{2};
        jsCommand["label_definitions_digest"] = jsFrozenDigest;
        jsCommand["review_event_ids"] = sp::Json::array();
        jsCommand["review_event_set_known"] = true;
        jsCommand["review_evidence_set_known"] = true;
        return fixture.apply(jsCommand);
    };
    const sp::Json jsAccepted =
        fnReview(fnInput("ACCEPT", "空事件集已核验"), "review-binding-ok", strLabelDigest);
    check(jsAccepted.value("ok", false),
          "定义绑定：合法审核通过（" + jsAccepted.dump() + "）");
    const sp::Json jsReview =
        workflow::read(*fixture.m_pMeta, strFlowKey).value("review", sp::Json::object());
    check(jsReview.value("config_digest", std::string()) == "digest-a" &&
              jsReview.value("label_definitions_digest", std::string()) == strLabelDigest,
          "定义绑定：review 写入配置与标签定义摘要（got " + jsReview.dump() + "）");
    // 冻结摘要与当前定义不符：说明定义在表单打开后变过，拒绝写入。
    fixture.put(strFlowKey,
        {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
         {"state", "AWAITING_REVIEW"}, {"revision", 5}, {"round", 1}, {"attempt", 1},
         {"generation", 1}, {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
         {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
         {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
         {"submission_id", "submission-binding"}, {"annotation_digest", "ann-binding"},
         {"task_id", "task-binding"}, {"qc_ref", jsQcRef},
         {"machine_decision", "REVIEW"}, {"issues", sp::Json::array()},
         {"submitted_episode", {{"outcome", "success"}, {"events", sp::Json::array()}}}});
    {
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = kProject;
        episode.m_strPackageId = strPackage;
        episode.m_u64EpisodeIndex = 0;
        episode.m_u64PublishedVersion = 1;
        episode.m_strLeaseUserId = fixture.m_strUser;
        episode.m_strLeasePurpose = "review";
        episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
        episode.i64LeaseExpiresMs = kNow + 60000;
        (void)fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
            keyAnnotationEpisode(kProject, strPackage, 0), encodeAnnotationEpisode(episode));
    }
    const sp::Json jsStale = fnReview(fnInput("ACCEPT", "空事件集已核验"),
                                      "review-binding-stale", std::string(64, 'a'));
    check(!jsStale.value("ok", true) &&
              jsStale.value("code", "") == "invalid_state",
          "定义绑定：冻结摘要与当前定义不符拒绝（got " + jsStale.dump() + "）");
}

// 训练独立判定（§8.2）：报告阻断透传、限制阻断、审核过期与前端布尔不豁免。
void testTrainingAdmissionBlockers() {
    const sp::Json jsQcRef = {{"package_id", "qc-package"}, {"version", 1},
        {"report_sha256", "report-gate"}, {"quality_generation", 2},
        {"quality_report_schema_version", "2"}};
    auto fnEligibleFlow = [&] {
        return sp::Json{{"project_id", "proj-training"}, {"package_id", "pkg-training"},
            {"episode_index", 0}, {"state", "APPROVED"}, {"annotation_digest", "ann-digest"},
            {"qc_ref", jsQcRef}, {"generation", 2}, {"quality_report_schema_version", "2"},
            {"submitted_episode", {{"outcome", "success"}}},
            {"review", {{"decision", "ACCEPT"}, {"generation", 2}, {"qc_ref", jsQcRef}}},
            {"training_evidence",
             {{"english_verified", true}, {"outcome", "success"},
              {"control_mode", "teleop_only"},
              {"control_evidence",
               sp::Json::array({{{"package_id", "pkg-training"}, {"version", 1},
                                 {"path", "raw/episode.mcap"},
                                 {"coverage", "whole_episode"}}})},
              {"conflicting_control", false}, {"instruction", "抓取"},
              {"instruction_english", "pick"}, {"instruction_source", "annotator"},
              {"collection_batch_id", "batch-1"}, {"robot_id", "robot-1"},
              {"task_id", "task-1"}, {"scene_id", "scene-1"}, {"verified_by", "user-1"},
              {"verified_at", "2026-05-28T00:00:00Z"},
              {"annotation_digest", "ann-digest"}, {"qc_ref", jsQcRef}}}};
    };
    // 基线与前端布尔：依据齐全时 eligible=true，布尔字段既不改变也不豁免结果。
    const sp::Json jsBaseline = fnEligibleFlow();
    const sp::Json jsEligible = workflow::admission(jsBaseline);
    check(jsEligible.value("eligible", false) &&
              jsEligible.value("blockers", sp::Json::array()).empty(),
          "训练判定：依据齐全时合格且无阻断（got " + jsEligible.dump() + "）");
    sp::Json jsFrontEligible = jsBaseline;
    jsFrontEligible["eligible"] = true;
    jsFrontEligible["training"] = sp::Json{{"eligible", true}};
    jsFrontEligible["training_evidence"]["eligible"] = true;
    jsFrontEligible["training_evidence"]["training_eligible"] = true;
    check(workflow::admission(jsFrontEligible) == jsEligible,
          "训练判定：前端 eligible 布尔不改变服务端结论");

    // schema=2 报告阻断：原码透传并归入固定类别。
    sp::Json jsBlocked = jsBaseline;
    jsBlocked["training_blockers"] =
        sp::Json::array({"camera_missing:right_wrist", "stream_insufficient:gripper/right",
                         "stream_insufficient:time_axis", "state_columns_missing",
                         "weird_blocker_code"});
    const sp::Json jsBlockedResult = workflow::admission(jsBlocked);
    check(!jsBlockedResult.value("eligible", true), "训练判定：报告阻断使训练不合格");
    const sp::Json jsBlockers = jsBlockedResult.value("blockers", sp::Json::array());
    std::map<std::string, std::string> mapCategory;
    for (const sp::Json &jsBlocker : jsBlockers) {
        mapCategory[jsBlocker.value("code", std::string())] =
            jsBlocker.value("category", std::string());
    }
    check(jsBlockers.size() == 5 &&
              mapCategory["camera_missing:right_wrist"] == "camera_incomplete" &&
              mapCategory["stream_insufficient:gripper/right"] == "key_semantics_unconfirmed" &&
              mapCategory["stream_insufficient:time_axis"] == "time_mapping_unconfirmed" &&
              mapCategory["state_columns_missing"] == "state_semantics_unconfirmed" &&
              mapCategory["weird_blocker_code"] == "training_input_incomplete",
          "训练判定：阻断码透传并区分相机/状态/时间/关键语义（got " +
              jsBlockers.dump() + "）");
    check(!jsBlockers.empty() && !jsBlockers[0].value("message", "").empty(),
          "训练判定：每个阻断都带说明");

    // 已接受限制只在 training_impact=blocks 时阻断，且不解除报告阻断。
    sp::Json jsLimitation = jsBaseline;
    jsLimitation["limitations"] = sp::Json::array(
        {{{"issue_id", "issue-1"}, {"training_impact", "none"}}});
    check(workflow::admission(jsLimitation).value("eligible", false),
          "训练判定：不阻断训练的限制不影响资格");
    jsLimitation["limitations"] = sp::Json::array(
        {{{"issue_id", "issue-1"}, {"training_impact", "blocks"}}});
    const sp::Json jsLimited = workflow::admission(jsLimitation);
    check(!jsLimited.value("eligible", true) &&
              jsLimited.value("blockers", sp::Json::array())[0].value("category", "") ==
                  "accepted_limitation_blocks_training",
          "训练判定：限制声明阻断训练时不合格（got " + jsLimited.dump() + "）");
    jsBlocked["limitations"] = sp::Json::array(
        {{{"issue_id", "issue-1"}, {"training_impact", "blocks"}}});
    check(workflow::admission(jsBlocked).value("blockers", sp::Json::array()).size() == 6,
          "训练判定：限制不解除报告给出的阻断");

    // 审核/报告过期与训练证据过期。
    sp::Json jsStaleReview = jsBaseline;
    jsStaleReview["review"]["generation"] = 1;
    check(workflow::admission(jsStaleReview)
                  .value("blockers", sp::Json::array())[0]
                  .value("code", "") == "review_generation_mismatch",
          "训练判定：审核代次过期阻断");
    sp::Json jsStaleQc = jsBaseline;
    jsStaleQc["review"]["qc_ref"] = sp::Json{{"report_sha256", "old"}};
    check(workflow::admission(jsStaleQc)
                  .value("blockers", sp::Json::array())[0]
                  .value("code", "") == "review_qc_ref_mismatch",
          "训练判定：审核引用的报告过期阻断");
    sp::Json jsStaleEvidence = jsBaseline;
    jsStaleEvidence["training_evidence"]["qc_ref"] = sp::Json{{"report_sha256", "old"}};
    check(workflow::admission(jsStaleEvidence)
                  .value("blockers", sp::Json::array())[0]
                  .value("code", "") == "training_evidence_qc_ref_mismatch",
          "训练判定：训练证据引用的报告过期阻断");

    // 旧流转没有新型事实时 blockers 为空，既有 reasons 语义不变。
    const sp::Json jsLegacy = {{"state", "APPROVED"}, {"annotation_digest", "ann"},
                               {"qc_ref", sp::Json{{"report_sha256", "r"}}},
                               {"review", {{"decision", "ACCEPT"}}}};
    check(workflow::admission(jsLegacy).value("blockers", sp::Json::array()).empty(),
          "训练判定：旧流转不产生新阻断");
}
// 问题分页纯函数：顺序、边界、总数与游标绑定。
void testMmIssuesPaging() {
    auto fnIssue = [](const std::string &strReason) {
        return sp::Json{{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", strReason}};
    };
    sp::Json jsReport = {{"schema_version", 1}, {"episode_index", 0},
                         {"annotation_digest", "ann"}, {"decision", "REVIEW"},
                         {"issues", sp::Json::array({fnIssue("问题0"), fnIssue("问题1"),
                                                     fnIssue("问题1"), fnIssue("问题3"),
                                                     fnIssue("问题4")})}};
    const std::string strSha = sp::sha256Hex(sp::dumpJson(jsReport));
    const sp::Json jsIssues = jsReport["issues"];

    const workflow::MmIssuesPage page1 = workflow::mmIssuesPage(jsReport, 0, 2);
    check(page1.m_bOk && page1.m_u64Total == 5 && page1.m_bMore && page1.m_jsItems.size() == 2,
          "问题分页：首页条数、总数与是否有下一页");
    check(page1.m_jsItems == sp::Json::array({jsIssues[0], jsIssues[1]}),
          "问题分页：首页顺序与报告一致");
    const workflow::MmIssuesPage page2 = workflow::mmIssuesPage(jsReport, 2, 2);
    check(page2.m_bOk && page2.m_bMore &&
              page2.m_jsItems == sp::Json::array({jsIssues[2], jsIssues[3]}),
          "问题分页：第二页保留重复问题，不去重");
    const workflow::MmIssuesPage page3 = workflow::mmIssuesPage(jsReport, 4, 2);
    check(page3.m_bOk && !page3.m_bMore && page3.m_jsItems.size() == 1 &&
              page3.m_jsItems[0] == jsIssues[4],
          "问题分页：末页不足一页且没有下一页");
    const workflow::MmIssuesPage pageEnd = workflow::mmIssuesPage(jsReport, 5, 2);
    check(pageEnd.m_bOk && pageEnd.m_jsItems.empty() && !pageEnd.m_bMore,
          "问题分页：偏移等于总数返回空页");
    const workflow::MmIssuesPage pageOver = workflow::mmIssuesPage(jsReport, 6, 2);
    check(!pageOver.m_bOk && !pageOver.m_strError.empty(), "问题分页：偏移越界拒绝");
    check(!workflow::mmIssuesPage(jsReport, 0, 0).m_bOk, "问题分页：limit=0 拒绝");
    check(!workflow::mmIssuesPage(sp::Json::object(), 0, 10).m_bOk,
          "问题分页：报告缺少 issues 拒绝");
    sp::Json jsEmpty = jsReport;
    jsEmpty["issues"] = sp::Json::array();
    const workflow::MmIssuesPage pageEmpty = workflow::mmIssuesPage(jsEmpty, 0, 10);
    check(pageEmpty.m_bOk && pageEmpty.m_u64Total == 0 && pageEmpty.m_jsItems.empty() &&
              !pageEmpty.m_bMore,
          "问题分页：空问题集合 total=0");

    const std::string strCursor = workflow::encodeIssuesCursor(strSha, 2);
    const workflow::IssuesCursor cursorOk = workflow::decodeIssuesCursor(strCursor, strSha);
    check(cursorOk.m_eStatus == workflow::IssuesCursorStatus::kOk && cursorOk.m_u64Offset == 2,
          "问题分页：游标 round-trip 带偏移");
    check(workflow::decodeIssuesCursor(strCursor, std::string(64, 'd')).m_eStatus ==
              workflow::IssuesCursorStatus::kStale,
          "问题分页：游标绑定报告摘要，换报告即 stale");
    check(workflow::decodeIssuesCursor(strCursor, "").m_eStatus ==
              workflow::IssuesCursorStatus::kStale,
          "问题分页：当前摘要缺失时游标 stale");
    check(workflow::decodeIssuesCursor("!!!", strSha).m_eStatus ==
              workflow::IssuesCursorStatus::kInvalid,
          "问题分页：非 base64url 游标非法");
    check(workflow::decodeIssuesCursor(sp::base64UrlEncode("not-json"), strSha).m_eStatus ==
              workflow::IssuesCursorStatus::kInvalid,
          "问题分页：正文不是 JSON 的游标非法");
    check(workflow::decodeIssuesCursor(
              sp::base64UrlEncode(sp::dumpJson(sp::Json{{"report_sha256", strSha}})), strSha)
                  .m_eStatus == workflow::IssuesCursorStatus::kInvalid,
          "问题分页：缺 offset 的游标非法");
    check(workflow::decodeIssuesCursor(
              sp::base64UrlEncode(sp::dumpJson(
                  sp::Json{{"report_sha256", strSha}, {"offset", -1}})), strSha)
                  .m_eStatus == workflow::IssuesCursorStatus::kInvalid,
          "问题分页：负偏移游标非法");
    check(workflow::decodeIssuesCursor("", strSha).m_eStatus ==
              workflow::IssuesCursorStatus::kInvalid,
          "问题分页：空游标非法");
}

// 问题分页接口（§9）：真实引擎上的读取、分页、过期与错误码。
void testIssuesEndpoint(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "issues-paging");
    DistributedEngine engine(workflowConfig(pathRoot / "issues-paging"),
                             manualMetricsComponentsForTest());
    check(engine.start(), "问题分页：引擎启动");
    waitEngineLeader(engine, "问题分页");
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->putProject(kProject, sp::dumpJson({{"project_id", kProject},
                                                    {"project_name", "workflow"}})),
          "问题分页：项目就绪");
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    auto [strUser, strSession] =
        seedAdminAndSession(engine, "issues-admin", "issues-admin", i64Now, i64Now + 3600000);
    auto fnIssue = [](const std::string &strReason) {
        return sp::Json{{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", strReason}};
    };
    // 造一个可读的质检报告：块文件 + 块记录 + 已提交对象 + 已发布版本 + 流转 qc_ref。
    auto fnSeed = [&](const std::string &strPackage, const sp::Json &jsReport) {
        const std::string strBody = sp::dumpJson(jsReport);
        const std::string strSha = sp::sha256Hex(strBody);
        const std::string strBlobId = sp::sha256Hex(strPackage + "/blob").substr(0, 32);
        ChunkRecord chunk;
        chunk.m_strChunkId = strSha;
        chunk.m_u64Length = strBody.size();
        chunk.m_strSha256 = strSha;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_u64Generation = 1;
        chunk.m_eState = ChunkState::kCommitted;
        chunk.m_i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
        check(chunkRecordForTest(engine, strSha).has_value(), "问题分页：块记录落盘");
        ObjectRecord object;
        object.m_strObjectId = strBlobId;
        object.m_strTenant = kProject;
        object.m_u64Size = strBody.size();
        object.m_u32ChunkCount = 1;
        object.m_u64Version = 1;
        object.m_strSha256 = strSha;
        object.m_vChunks = {{0, strSha, strBody.size()}};
        object.i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutObject(object));
        check(pMeta->getObject(strBlobId).has_value(), "问题分页：对象记录落盘");
        const fs::path pathChunk = chunkStoreForTest(engine)->chunkPath(strSha);
        fs::create_directories(pathChunk.parent_path());
        writeFileBytesForTest(pathChunk.string(), strBody);

        (void)applyCommandForTest(
            engine, cmd::encodePutPackageMeta(strPackage,
                                              pkgMetaJson(kProject, strPackage, 1)));
        const sp::Json jsEntry = {{"path", "qc/episodes/000000.json"}, {"role", "auxiliary"},
                                  {"blob_id", strBlobId}, {"size", strBody.size()},
                                  {"sha256", strSha}};
        const sp::Json jsVersion = {
            {"package_id", strPackage}, {"version", 1}, {"state", "PUBLISHED"},
            {"manifest_digest", strSha}, {"created_at", "2026-05-28T00:00:00Z"},
            {"published_at", "2026-05-28T00:00:00Z"},
            {"manifest",
             {{"metadata",
               {{"tags", {{"source_task", "task-1"}, {"converted_by", "lerobot-event-qc@converter-v1"}}}}},
              {"entries", sp::Json::array({jsEntry})}}}};
        (void)applyCommandForTest(engine,
                                  cmd::encodePutPackageVersion(strPackage, 1,
                                                               sp::dumpJson(jsVersion)));
        const sp::Json jsQcRef = {{"package_id", strPackage}, {"version", 1},
                                  {"report_sha256", strSha}, {"report_blob_id", strBlobId},
                                  {"task_id", "task-1"}, {"episode_index", 0},
                                  {"source_package_id", "src-package"}, {"source_version", 1},
                                  {"annotation_digest", "ann-digest"}};
        const sp::Json jsFlow = {{"project_id", kProject}, {"package_id", strPackage},
                                 {"episode_index", 0}, {"state", "AWAITING_REVIEW"},
                                 {"round", 1}, {"revision", 1}, {"task_id", "task-1"},
                                 {"qc_ref", jsQcRef}};
        check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, strPackage, 0),
                                sp::dumpJson(jsFlow)),
              "问题分页：流转记录落盘");
        return jsQcRef;
    };
    auto fnRequest = [&](const sp::Json &jsInput) {
        return engine.workflowRequest(kProject, strUser, strSession, "issues", jsInput, "");
    };

    const sp::Json jsReport = {{"schema_version", 1}, {"episode_index", 0},
        {"annotation_digest", "ann-digest"}, {"decision", "REVIEW"},
        {"issues", sp::Json::array({fnIssue("问题0"), fnIssue("问题1"), fnIssue("问题1"),
                                    fnIssue("问题3"), fnIssue("问题4")})}};
    const sp::Json jsQcRef = fnSeed("qc-package", jsReport);
    const std::string strSha = jsQcRef.value("report_sha256", "");
    // 分页条目带 issue_id：由报告 sha 与该问题在**报告内的原始序号**共同决定
    // （workflow.cpp:2031-2043）。期望值必须用同一公式构造，才能仍然逐字段比较。
    const std::string strReportShaForId =
        jsQcRef.value("report_sha256", std::string());
    auto fnExpectIssue = [&](size_t nOrdinal) {
        sp::Json jsItem = jsReport["issues"][nOrdinal];
        jsItem["issue_id"] = workflow::issueIdFor(strReportShaForId,
                                                  jsReport["issues"][nOrdinal], nOrdinal);
        return jsItem;
    };

    // 首页：顺序与报告一致，next_cursor 带偏移 2。
    const EngineResult resPage1 = fnRequest({{"package_id", "qc-package"},
                                             {"episode_index", 0},
                                             {"qc_ref", jsQcRef},
                                             {"limit", 2}});
    check(resPage1.m_nStatus == 200, "问题分页：首页 200（实际 " +
                                         std::to_string(resPage1.m_nStatus) + " " +
                                         resPage1.m_jsBody.dump() + "）");
    check(resPage1.m_jsBody.value("total", uint64_t{0}) == 5 &&
              resPage1.m_jsBody.value("items", sp::Json::array()).size() == 2 &&
              resPage1.m_jsBody.value("items", sp::Json::array()) ==
                  sp::Json::array({fnExpectIssue(0), fnExpectIssue(1)}),
          "问题分页：首页内容、总数与顺序");
    const std::string strNext1 = resPage1.m_jsBody.value("next_cursor", "");
    const workflow::IssuesCursor cursor1 = workflow::decodeIssuesCursor(strNext1, strSha);
    check(!strNext1.empty() && cursor1.m_eStatus == workflow::IssuesCursorStatus::kOk &&
              cursor1.m_u64Offset == 2,
          "问题分页：next_cursor 编码下一页偏移");
    check(resPage1.m_jsBody.dump().find(pathRoot.string()) == std::string::npos,
          "问题分页：响应不含服务端本地路径");

    // 紧凑身份：只给 report_sha256 也应匹配当前报告（避免超长请求行）。
    const EngineResult resCompact = fnRequest({{"package_id", "qc-package"},
                                               {"episode_index", 0},
                                               {"qc_ref", sp::Json{{"report_sha256", strSha}}},
                                               {"limit", 1}});
    check(resCompact.m_nStatus == 200 &&
              resCompact.m_jsBody.value("items", sp::Json::array()) ==
                  sp::Json::array({fnExpectIssue(0)}) &&
              resCompact.m_jsBody.value("total", uint64_t{0}) == 5,
          "问题分页：紧凑 qc_ref（仅报告摘要）可读取同一报告");

    // 第二页：继续用游标，仍保留重复问题。
    const EngineResult resPage2 = fnRequest({{"package_id", "qc-package"},
                                             {"episode_index", 0},
                                             {"qc_ref", jsQcRef},
                                             {"cursor", strNext1},
                                             {"limit", 2}});
    check(resPage2.m_nStatus == 200 &&
              resPage2.m_jsBody.value("items", sp::Json::array()) ==
                  sp::Json::array({fnExpectIssue(2), fnExpectIssue(3)}),
          "问题分页：第二页按原顺序且不去重");
    const std::string strNext2 = resPage2.m_jsBody.value("next_cursor", "");
    check(workflow::decodeIssuesCursor(strNext2, strSha).m_u64Offset == 4,
          "问题分页：第二页游标偏移 4");

    // 末页：只剩一条，next_cursor 为 null。
    const EngineResult resPage3 = fnRequest({{"package_id", "qc-package"},
                                             {"episode_index", 0},
                                             {"qc_ref", jsQcRef},
                                             {"cursor", strNext2},
                                             {"limit", 2}});
    check(resPage3.m_nStatus == 200 &&
              resPage3.m_jsBody.value("items", sp::Json::array()).size() == 1 &&
              resPage3.m_jsBody["next_cursor"].is_null(),
          "问题分页：末页 next_cursor 为 null");

    // 跨页 ID 稳定性：同一问题在任何页都必须得到与报告原始序号一致的 ID，
    // 不能因为出现在不同页/不同偏移而改变。
    check(resPage1.m_jsBody["items"][1].value("issue_id", "") ==
              fnExpectIssue(1).value("issue_id", "") &&
              resPage2.m_jsBody["items"][0].value("issue_id", "") ==
                  fnExpectIssue(2).value("issue_id", ""),
          "问题分页：跨页 issue_id 保持报告原始序号");
    // 报告正文里伪造的 issue_id 不可信：服务端按 report_sha + 原始序号重算。
    {
        sp::Json jsForgedIssues = sp::Json::array();
        for (int n = 0; n < 3; ++n) {
            sp::Json jsItem = fnIssue("伪造" + std::to_string(n));
            jsItem["issue_id"] = "forged-issue-id-" + std::to_string(n);
            jsForgedIssues.push_back(jsItem);
        }
        const sp::Json jsForgedReport = {{"schema_version", 1}, {"episode_index", 0},
            {"annotation_digest", "ann-digest"}, {"decision", "REVIEW"},
            {"issues", jsForgedIssues}};
        const std::string strForgedPackage = "qc-package-forged";
        const sp::Json jsForgedRef = fnSeed(strForgedPackage, jsForgedReport);
        const std::string strForgedSha = jsForgedRef.value("report_sha256", "");
        const EngineResult resForged = fnRequest({{"package_id", strForgedPackage},
                                                  {"episode_index", 0},
                                                  {"qc_ref", jsForgedRef},
                                                  {"limit", 3}});
        const sp::Json jsForgedItems = resForged.m_jsBody.value("items", sp::Json::array());
        bool bAllRecomputed = resForged.m_nStatus == 200 && jsForgedItems.size() == 3;
        for (size_t n = 0; n < jsForgedItems.size() && bAllRecomputed; ++n) {
            sp::Json jsWant = jsForgedIssues[n];
            jsWant["issue_id"] =
                workflow::issueIdFor(strForgedSha, jsForgedIssues[n], n);
            bAllRecomputed = jsForgedItems[n] == jsWant;
        }
        check(bAllRecomputed, "问题分页：报告正文伪造的 issue_id 被服务端重算覆盖（got " +
                                  resForged.m_jsBody.dump() + "）");
    }
    // 报告身份过期：qc_ref 与 flow 不一致。
    check(fnRequest({{"package_id", "qc-package"}, {"episode_index", 0},
                     {"qc_ref", sp::Json{{"package_id", "qc-package"}, {"version", 2}}},
                     {"limit", 2}})
                  .m_jsBody["error"].value("code", "") == "qc_stale",
          "问题分页：qc_ref 与流转不一致返回 409 qc_stale");
    // 缺 qc_ref 同样按过期处理（客户端必须携带当前报告身份）。
    check(fnRequest({{"package_id", "qc-package"}, {"episode_index", 0}, {"limit", 2}})
                  .m_jsBody["error"].value("code", "") == "qc_stale",
          "问题分页：缺 qc_ref 返回 409 qc_stale");
    // 不存在的流转 -> 404。
    const EngineResult resNoFlow = fnRequest({{"package_id", "missing-package"},
                                              {"episode_index", 0},
                                              {"qc_ref", jsQcRef},
                                              {"limit", 2}});
    check(resNoFlow.m_nStatus == 404 &&
              resNoFlow.m_jsBody["error"].value("code", "") == "not_found",
          "问题分页：不存在的流转返回 404");
    // 非法游标 -> 400；跨报告游标 -> 409。
    check(fnRequest({{"package_id", "qc-package"}, {"episode_index", 0},
                     {"qc_ref", jsQcRef}, {"cursor", "!!!"}, {"limit", 2}})
                  .m_jsBody["error"].value("code", "") == "invalid_request",
          "问题分页：非法游标返回 400");
    check(fnRequest({{"package_id", "qc-package"}, {"episode_index", 0},
                     {"qc_ref", jsQcRef},
                     {"cursor", workflow::encodeIssuesCursor(std::string(64, 'd'), 0)},
                     {"limit", 2}})
                  .m_jsBody["error"].value("code", "") == "qc_stale",
          "问题分页：跨报告游标返回 409 qc_stale");
    // 偏移越界与非法页大小 -> 400。
    check(fnRequest({{"package_id", "qc-package"}, {"episode_index", 0},
                     {"qc_ref", jsQcRef},
                     {"cursor", workflow::encodeIssuesCursor(strSha, 6)}, {"limit", 2}})
                  .m_jsBody["error"].value("code", "") == "invalid_request",
          "问题分页：偏移越界返回 400");
    check(fnRequest({{"package_id", "qc-package"}, {"episode_index", 0},
                     {"qc_ref", jsQcRef}, {"limit", 0}})
                  .m_jsBody["error"].value("code", "") == "invalid_request",
          "问题分页：limit=0 返回 400");
    check(fnRequest({{"package_id", "qc-package"}, {"episode_index", 0},
                     {"qc_ref", jsQcRef}, {"limit", 201}})
                  .m_jsBody["error"].value("code", "") == "invalid_request",
          "问题分页：limit>200 返回 400");

    // 空问题集合：total=0、items 为空、next_cursor 为 null。
    const sp::Json jsEmptyQcRef =
        fnSeed("qc-empty", {{"schema_version", 1}, {"episode_index", 0},
                            {"annotation_digest", "ann-empty"}, {"decision", "PASS"},
                            {"issues", sp::Json::array()}});
    const EngineResult resEmpty = fnRequest({{"package_id", "qc-empty"},
                                             {"episode_index", 0},
                                             {"qc_ref", jsEmptyQcRef},
                                             {"limit", 10}});
    check(resEmpty.m_nStatus == 200 &&
              resEmpty.m_jsBody.value("total", uint64_t{1}) == 0 &&
              resEmpty.m_jsBody.value("items", sp::Json::array()).empty() &&
              resEmpty.m_jsBody["next_cursor"].is_null(),
          "问题分页：空问题集合返回空页");

    // 报告版本不存在：qc_ref 指向未发布版本 -> 404。
    sp::Json jsMissingVersion = jsQcRef;
    jsMissingVersion["version"] = 9;
    const sp::Json jsMissingFlow = {{"project_id", kProject}, {"package_id", "qc-missing"},
        {"episode_index", 0}, {"state", "AWAITING_REVIEW"}, {"round", 1}, {"revision", 1},
        {"task_id", "task-1"}, {"qc_ref", jsMissingVersion}};
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, "qc-missing", 0),
                            sp::dumpJson(jsMissingFlow)),
          "问题分页：缺报告版本的流转落盘");
    check(fnRequest({{"package_id", "qc-missing"}, {"episode_index", 0},
                     {"qc_ref", jsMissingVersion}, {"limit", 2}})
                  .m_nStatus == 404,
          "问题分页：报告版本不存在返回 404");

    // 报告摘要被替换：qc_ref 仍指向旧摘要 -> 409 qc_stale（报告路径仍存在，仅摘要不符）。
    sp::Json jsWrongSha = jsQcRef;
    jsWrongSha["report_sha256"] = std::string(64, 'a');
    const sp::Json jsWrongFlow = {{"project_id", kProject}, {"package_id", "qc-package"},
        {"episode_index", 0}, {"state", "AWAITING_REVIEW"}, {"round", 1}, {"revision", 1},
        {"task_id", "task-1"}, {"qc_ref", jsWrongSha}};
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, "qc-package", 0),
                            sp::dumpJson(jsWrongFlow)),
          "问题分页：摘要不符的流转落盘");
    const EngineResult resReplaced = fnRequest({{"package_id", "qc-package"},
                                                {"episode_index", 0},
                                                {"qc_ref", jsWrongSha}, {"limit", 2}});
    check(resReplaced.m_nStatus == 409 &&
              resReplaced.m_jsBody["error"].value("code", "") == "qc_stale",
          "问题分页：报告摘要变化返回 409 qc_stale");

    // 报告超过 4MiB 读取上限：存在但不可用，按状态冲突拒绝而不是截断分页。
    {
        const uint64_t u64LargeSize = (4ULL << 20) + 1;
        const std::string strLargeSha = sp::sha256Hex("large-report");
        ChunkRecord chunk;
        chunk.m_strChunkId = strLargeSha;
        chunk.m_u64Length = u64LargeSize;
        chunk.m_strSha256 = strLargeSha;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_u64Generation = 1;
        chunk.m_eState = ChunkState::kCommitted;
        chunk.m_i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
        ObjectRecord object;
        object.m_strObjectId = sp::sha256Hex("qc-large/blob").substr(0, 32);
        object.m_strTenant = kProject;
        object.m_u64Size = u64LargeSize;
        object.m_u32ChunkCount = 1;
        object.m_u64Version = 1;
        object.m_strSha256 = strLargeSha;
        object.m_vChunks = {{0, strLargeSha, u64LargeSize}};
        object.i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutObject(object));
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageMeta("qc-large", pkgMetaJson(kProject, "qc-large", 1)));
        const sp::Json jsEntry = {{"path", "qc/episodes/000000.json"}, {"role", "auxiliary"},
                                  {"blob_id", object.m_strObjectId}, {"size", u64LargeSize},
                                  {"sha256", strLargeSha}};
        (void)applyCommandForTest(engine,
                                  cmd::encodePutPackageVersion(
                                      "qc-large", 1,
                                      sp::dumpJson({{"package_id", "qc-large"}, {"version", 1},
                                          {"state", "PUBLISHED"}, {"manifest_digest", strLargeSha},
                                          {"created_at", "2026-05-28T00:00:00Z"},
                                          {"published_at", "2026-05-28T00:00:00Z"},
                                          {"manifest", {{"metadata", sp::Json::object()},
                                                        {"entries", sp::Json::array({jsEntry})}}}})));
        const sp::Json jsLargeQcRef = {{"package_id", "qc-large"}, {"version", 1},
            {"report_sha256", strLargeSha}, {"task_id", "task-1"}, {"episode_index", 0}};
        const sp::Json jsLargeFlow = {{"project_id", kProject}, {"package_id", "qc-large"},
            {"episode_index", 0}, {"state", "AWAITING_REVIEW"}, {"round", 1}, {"revision", 1},
            {"task_id", "task-1"}, {"qc_ref", jsLargeQcRef}};
        check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, "qc-large", 0),
                                sp::dumpJson(jsLargeFlow)),
              "问题分页：超限报告的流转落盘");
        const EngineResult resLarge = fnRequest({{"package_id", "qc-large"},
                                                 {"episode_index", 0},
                                                 {"qc_ref", jsLargeQcRef}, {"limit", 2}});
        check(resLarge.m_nStatus == 409 &&
                  resLarge.m_jsBody["error"].value("code", "") == "invalid_state" &&
                  resLarge.m_jsBody["error"].value("message", "").find("4MiB") !=
                      std::string::npos,
              "问题分页：报告超过 4MiB 返回 409 invalid_state（got " +
                  std::to_string(resLarge.m_nStatus) + " " + resLarge.m_jsBody.dump() + "）");
    }
    engine.stop();
}

// 证据与候选附件契约（证据契约 §2/§4）：path 闭包、字段完整性、candidates 计数。
void testMmEvidenceContract() {
    const std::string strPath = "qc/evidence/000000/e-0123456789abcdef01234567.json";
    const std::string strBody = sp::dumpJson(
        {{"schema_version", 1}, {"evidence_id", "e-0123456789abcdef01234567"}});
    std::map<std::string, std::pair<std::string, std::string>> mapFiles;
    mapFiles[strPath] = {"blob-evidence", strBody};
    const auto fnRead = evidenceMemoryReader(mapFiles);
    auto fnExpect = [&](bool bEventKnown = true) {
        workflow::MmEvidenceExpectation expect =
            evidencePathExpectation(mapFiles, "0", "config-digest", "extractor_v1");
        expect.m_setEventIds = {"e1"};
        expect.m_bEventSetKnown = bEventKnown;
        return expect;
    };
    const auto fnReport = [](const sp::Json &jsItem) {
        return sp::Json{{"evidence_index", sp::Json::array({jsItem})}};
    };
    const sp::Json jsValid = mmEvidenceItem(strPath, strBody);
    const std::string strValidError =
        workflow::validateMmReportEvidence(fnReport(jsValid), fnExpect(), fnRead);
    check(strValidError.empty(), "证据契约：合法 path 条目通过（原因 " + strValidError + "）");
    // 缺失事件集时只要求 event_id 非空。
    check(workflow::validateMmReportEvidence(fnReport(jsValid), fnExpect(false), fnRead).empty(),
          "证据契约：事件集不可得时只校验非空");

    auto fnItemWith = [&](const char *szField, const sp::Json &jsValue) {
        sp::Json jsItem = jsValid;
        if (jsValue.is_null()) jsItem.erase(szField);
        else jsItem[szField] = jsValue;
        return jsItem;
    };
    auto fnReject = [&](const sp::Json &jsItem, const workflow::MmEvidenceExpectation &expect,
                        const std::string &strWhat) {
        check(!workflow::validateMmReportEvidence(fnReport(jsItem), expect, fnRead).empty(),
              "证据契约：" + strWhat + " 拒绝");
    };
    fnReject(fnItemWith("path", "qc/evidence/000000/not-registered.json"), fnExpect(),
             "path 未登记");
    fnReject(fnItemWith("path", "/etc/passwd"), fnExpect(), "绝对路径");
    fnReject(fnItemWith("path", "qc/evidence/../escape.json"), fnExpect(), "上级目录");
    fnReject(fnItemWith("path", "https://host/x.json"), fnExpect(), "URL");
    fnReject(fnItemWith("sha256", std::string(64, 'f')), fnExpect(), "sha256 不符");
    fnReject(fnItemWith("size", jsValid.value("size", 0) + 1), fnExpect(), "size 不符");
    fnReject(fnItemWith("evidence_id", nullptr), fnExpect(), "缺 evidence_id");
    fnReject(fnItemWith("kind", nullptr), fnExpect(), "缺 kind");
    fnReject(fnItemWith("event_id", nullptr), fnExpect(), "缺 event_id");
    fnReject(fnItemWith("event_id", "e2"), fnExpect(), "event_id 不在已提交事件集内");
    fnReject(fnItemWith("streams", sp::Json::array()), fnExpect(), "streams 为空");
    fnReject(fnItemWith("range_us", sp::Json::array({480000, 120000})), fnExpect(),
             "range_us 起点不小于止点");
    fnReject(fnItemWith("range_us", sp::Json::array({0})), fnExpect(), "range_us 长度非法");
    fnReject(fnItemWith("timebase", sp::Json{{"unit", "us"}}), fnExpect(),
             "timebase 缺字段");
    {
        sp::Json jsItem = jsValid;
        jsItem["source_refs"] = sp::Json::array({sp::Json{{"package_id", "pkg"}}});
        fnReject(jsItem, fnExpect(), "source_refs 缺字段");
        jsItem["source_refs"] = sp::Json::array();
        check(workflow::validateMmReportEvidence(fnReport(jsItem), fnExpect(), fnRead).empty(),
              "证据契约：source_refs 允许为空数组");
    }
    fnReject(fnItemWith("config_digest", "other-digest"), fnExpect(), "config_digest 不符");
    fnReject(fnItemWith("extractor_version", "fx_v9"), fnExpect(),
             "extractor_version 不符");
    {
        // 声明与清单一致，但读到的正文被替换：正文摘要复核拒绝。
        const workflow::MmEvidenceBlobReader fnTampered =
            [&](const std::string &, std::string &strOut) {
                strOut = "tampered";
                return true;
            };
        check(!workflow::validateMmReportEvidence(fnReport(jsValid), fnExpect(), fnTampered)
                   .empty(),
              "证据契约：正文摘要与声明不符拒绝");
        const workflow::MmEvidenceBlobReader fnTooLarge = [](const std::string &, std::string &) {
            return false;
        };
        check(workflow::validateMmReportEvidence(fnReport(jsValid), fnExpect(), fnTooLarge)
                      .find("4MiB") != std::string::npos,
              "证据契约：文件读不到或超过 4MiB 拒绝");
        sp::Json jsDuplicateReport = {{"evidence_index", sp::Json::array({jsValid, jsValid})}};
        check(!workflow::validateMmReportEvidence(jsDuplicateReport, fnExpect(), fnRead).empty(),
              "证据契约：evidence_id 重复拒绝");
    }

    // candidates_ref：index/parts 的路径、摘要与计数。
    CandidatesFixture candidates = candidatesFixture();
    const auto fnCandidatesRead = evidenceMemoryReader(candidates.m_mapFiles);
    auto fnCandidatesExpect = [&] {
        return evidencePathExpectation(candidates.m_mapFiles, "0", "config-digest",
                                       "extractor_v1");
    };
    auto fnCandidatesReport = [&](const sp::Json &jsRef) {
        return sp::Json{{"evidence_index", sp::Json::array()}, {"candidates_ref", jsRef}};
    };
    check(workflow::validateMmReportEvidence(fnCandidatesReport(candidates.m_jsRef),
                                             fnCandidatesExpect(), fnCandidatesRead)
              .empty(),
          "候选契约：合法 index/parts 通过");
    {
        sp::Json jsRef = candidates.m_jsRef;
        jsRef["path"] = "qc/candidates/000000/other.json";
        check(!workflow::validateMmReportEvidence(fnCandidatesReport(jsRef),
                                                  fnCandidatesExpect(), fnCandidatesRead)
                   .empty(),
              "候选契约：index 路径未登记拒绝");
        jsRef = candidates.m_jsRef;
        jsRef["sha256"] = std::string(64, 'f');
        check(!workflow::validateMmReportEvidence(fnCandidatesReport(jsRef),
                                                  fnCandidatesExpect(), fnCandidatesRead)
                   .empty(),
              "候选契约：index sha256 不符拒绝");
        jsRef = candidates.m_jsRef;
        jsRef["count"] = 3;
        check(!workflow::validateMmReportEvidence(fnCandidatesReport(jsRef),
                                                  fnCandidatesExpect(), fnCandidatesRead)
                   .empty(),
              "候选契约：candidates_ref.count 与索引不符拒绝");
        jsRef = candidates.m_jsRef;
        jsRef["path"] = "qc/candidates/000001/index.json";
        check(!workflow::validateMmReportEvidence(fnCandidatesReport(jsRef),
                                                  fnCandidatesExpect(), fnCandidatesRead)
                   .empty(),
              "候选契约：index 不在集号目录下拒绝");
    }
    {
        // part 越界：换成别的集号目录，即使清单登记也拒绝。
        CandidatesFixture badPart;
        const std::string strPartBody = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 0},
             {"candidates", sp::Json::array()}});
        const std::string strIndexBody = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"count", 1},
             {"parts", sp::Json::array({{{"path", "qc/candidates/000001/part-000.json"},
                                         {"sha256", sp::sha256Hex(strPartBody)},
                                         {"size", strPartBody.size()}, {"count", 1}}})}});
        badPart.m_mapFiles["qc/candidates/000001/part-000.json"] = {"blob-part", strPartBody};
        badPart.m_mapFiles["qc/candidates/000000/index.json"] = {"blob-index", strIndexBody};
        badPart.m_jsRef = {{"path", "qc/candidates/000000/index.json"},
                           {"sha256", sp::sha256Hex(strIndexBody)},
                           {"size", strIndexBody.size()}, {"count", 1}};
        check(!workflow::validateMmReportEvidence(
                   fnCandidatesReport(badPart.m_jsRef),
                   evidencePathExpectation(badPart.m_mapFiles, "0", "config-digest",
                                           "extractor_v1"),
                   evidenceMemoryReader(badPart.m_mapFiles))
                   .empty(),
              "候选契约：part 越界路径拒绝");
    }
    {
        // part 计数之和与 index.count 不一致。
        CandidatesFixture badCount;
        const std::string strPartBody = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 0},
             {"candidates", sp::Json::array()}});
        const std::string strIndexBody = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"count", 2},
             {"parts", sp::Json::array({{{"path", "qc/candidates/000000/part-000.json"},
                                         {"sha256", sp::sha256Hex(strPartBody)},
                                         {"size", strPartBody.size()}, {"count", 1}}})}});
        badCount.m_mapFiles["qc/candidates/000000/part-000.json"] = {"blob-part", strPartBody};
        badCount.m_mapFiles["qc/candidates/000000/index.json"] = {"blob-index", strIndexBody};
        badCount.m_jsRef = {{"path", "qc/candidates/000000/index.json"},
                            {"sha256", sp::sha256Hex(strIndexBody)},
                            {"size", strIndexBody.size()}, {"count", 2}};
        check(!workflow::validateMmReportEvidence(
                   fnCandidatesReport(badCount.m_jsRef),
                   evidencePathExpectation(badCount.m_mapFiles, "0", "config-digest",
                                           "extractor_v1"),
                   evidenceMemoryReader(badCount.m_mapFiles))
                   .empty(),
              "候选契约：parts 计数之和与索引不符拒绝");
    }
    {
        // part 声明摘要与清单条目不符（清单仍登记真实文件）。
        CandidatesFixture badPartSha;
        const std::string strPartBody = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 0},
             {"candidates", sp::Json::array()}});
        const std::string strIndexBody = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"count", 1},
             {"parts", sp::Json::array({{{"path", "qc/candidates/000000/part-000.json"},
                                         {"sha256", std::string(64, 'f')},
                                         {"size", strPartBody.size()}, {"count", 1}}})}});
        badPartSha.m_mapFiles["qc/candidates/000000/part-000.json"] = {"blob-part",
                                                                        strPartBody};
        badPartSha.m_mapFiles["qc/candidates/000000/index.json"] = {"blob-index", strIndexBody};
        badPartSha.m_jsRef = {{"path", "qc/candidates/000000/index.json"},
                              {"sha256", sp::sha256Hex(strIndexBody)},
                              {"size", strIndexBody.size()}, {"count", 1}};
        check(!workflow::validateMmReportEvidence(
                   fnCandidatesReport(badPartSha.m_jsRef),
                   evidencePathExpectation(badPartSha.m_mapFiles, "0", "config-digest",
                                           "extractor_v1"),
                   evidenceMemoryReader(badPartSha.m_mapFiles))
                   .empty(),
              "候选契约：part sha256 不符拒绝");
    }
}

// 曲线附件契约 v1：可选 ref、固定路径/manifest/正文摘要、MM-T02 与 series 形状。
void testMmCurvesContract() {
    const workflow::MmEvidenceBlobReader fnNever = [](const std::string &, std::string &) {
        return false;
    };
    const auto fnValidate = [](const CurvesFixture &fixture,
                               const workflow::MmEvidenceBlobReader &fnRead) {
        return workflow::validateMmReportEvidence(
            curvesReport(fixture.m_jsRef),
            evidencePathExpectation(fixture.m_mapFiles, "0", "", ""), fnRead);
    };
    CurvesFixture valid = curvesFixture();
    const std::string strValid = fnValidate(valid, evidenceMemoryReader(valid.m_mapFiles));
    check(strValid.empty(), "曲线契约：合法 ref + 正文通过（原因 " + strValid + "）");
    check(workflow::validateMmReportEvidence(mmReportFixture(), evidenceBlobExpectation({}, {}),
                                             fnNever)
              .empty(),
          "曲线契约：历史报告无曲线字段通过");
    {
        // 非空缺口与 null 缺口都必须按 MM-T02 原样接受。
        CurvesFixture gapFixture = curvesFixture();
        gapFixture.m_jsSidecar["gaps_us"] = sp::Json::array({sp::Json::array({0, 33333})});
        curvesReseal(gapFixture);
        sp::Json jsGapReport = curvesReport(gapFixture.m_jsRef);
        jsGapReport["coverage"][1]["gaps_us"] = sp::Json::array({sp::Json::array({0, 33333})});
        const std::string strGapError = workflow::validateMmReportEvidence(
            jsGapReport, evidencePathExpectation(gapFixture.m_mapFiles, "0", "", ""),
            evidenceMemoryReader(gapFixture.m_mapFiles));
        check(strGapError.empty(), "曲线契约：合法非空 gaps 通过（原因 " + strGapError + "）");
        CurvesFixture nullGapFixture = curvesFixture();
        nullGapFixture.m_jsSidecar["gaps_us"] = nullptr;
        curvesReseal(nullGapFixture);
        sp::Json jsNullGapReport = curvesReport(nullGapFixture.m_jsRef);
        jsNullGapReport["coverage"][1]["gaps_us"] = nullptr;
        const std::string strNullGapError = workflow::validateMmReportEvidence(
            jsNullGapReport, evidencePathExpectation(nullGapFixture.m_mapFiles, "0", "", ""),
            evidenceMemoryReader(nullGapFixture.m_mapFiles));
        check(strNullGapError.empty(), "曲线契约：null gaps 通过（原因 " + strNullGapError + "）");
    }

    sp::Json jsReason = mmReportFixture();
    jsReason["curves_unavailable_reason"] = "insufficient_samples";
    check(workflow::validateMmReportEvidence(jsReason, evidenceBlobExpectation({}, {}), fnNever)
              .empty(),
          "曲线契约：合法 unavailable reason 通过");
    jsReason["curves_unavailable_reason"] = "not_a_reason";
    check(!workflow::validateMmReportEvidence(jsReason, evidenceBlobExpectation({}, {}), fnNever)
               .empty(),
          "曲线契约：非法 unavailable reason 拒绝");
    jsReason["curves_unavailable_reason"] = "no_streams";
    jsReason["curves_ref"] = valid.m_jsRef;
    check(!workflow::validateMmReportEvidence(jsReason, evidenceBlobExpectation({}, {}), fnNever)
               .empty(),
          "曲线契约：ref 与 reason 互斥");

    const auto fnRejectRef = [&](const sp::Json &jsRef, const char *szWhat,
                                 const char *szReason) {
        const std::string strError = workflow::validateMmReportEvidence(
            curvesReport(jsRef), evidencePathExpectation(valid.m_mapFiles, "0", "", ""),
            evidenceMemoryReader(valid.m_mapFiles));
        check(!strError.empty() && strError.find(szReason) != std::string::npos,
              std::string("曲线契约：") + szWhat + " 拒绝（原因 " + strError + "）");
    };
    sp::Json jsRef = valid.m_jsRef;
    jsRef["path"] = "qc/episodes/000001.curves.json";
    fnRejectRef(jsRef, "错误固定路径", "path 必须是");
    jsRef = valid.m_jsRef;
    jsRef["schema_version"] = 2;
    fnRejectRef(jsRef, "ref schema_version 非 1", "schema_version 必须是 1");
    jsRef = valid.m_jsRef;
    jsRef["size"] = (2ULL << 20) + 1;
    fnRejectRef(jsRef, "ref 超出 2MiB", "size 必须在");
    jsRef = valid.m_jsRef;
    jsRef["sha256"] = std::string(64, '0');
    fnRejectRef(jsRef, "ref 摘要与清单不符", "sha256 与清单条目不符");
    jsRef = valid.m_jsRef;
    jsRef.erase("sha256");
    fnRejectRef(jsRef, "ref 缺 sha256", "sha256 必须是");
    const std::string strTampered = fnValidate(valid, [](const std::string &, std::string &strOut) {
        strOut = "tampered";
        return true;
    });
    check(strTampered.find("文件摘要与声明不符") != std::string::npos,
          "曲线契约：实际正文摘要不符拒绝（原因 " + strTampered + "）");

    const auto fnRejectSidecar = [&](const sp::Json &jsSidecar, const char *szWhat,
                                     const char *szReason) {
        CurvesFixture fixture = curvesFixture();
        fixture.m_jsSidecar = jsSidecar;
        curvesReseal(fixture);
        const std::string strError =
            fnValidate(fixture, evidenceMemoryReader(fixture.m_mapFiles));
        check(!strError.empty() && strError.find(szReason) != std::string::npos,
              std::string("曲线契约：") + szWhat + " 拒绝（原因 " + strError + "）");
    };
    sp::Json jsSidecar = valid.m_jsSidecar;
    jsSidecar["episode_index"] = 1;
    fnRejectSidecar(jsSidecar, "episode 身份不符", "episode_index 与目标集不符");
    jsSidecar = valid.m_jsSidecar;
    jsSidecar["t_us"][1] = 0;
    fnRejectSidecar(jsSidecar, "t_us 非严格递增", "严格递增");
    jsSidecar = valid.m_jsSidecar;
    jsSidecar["t_us"][29] = 9007199254740992ULL;
    fnRejectSidecar(jsSidecar, "t_us 超出 JS 安全整数", "JS 安全");
    jsSidecar = valid.m_jsSidecar;
    jsSidecar["gaps_us"] = sp::Json::array({sp::Json::array({0, 33333})});
    fnRejectSidecar(jsSidecar, "gaps 与 MM-T02 不一致", "gaps_us 与 MM-T02");
    jsSidecar = valid.m_jsSidecar;
    jsSidecar["gaps_us"] = sp::Json::array(
        {sp::Json::array({33333, 66666}), sp::Json::array({0, 33333})});
    fnRejectSidecar(jsSidecar, "gaps 非有序", "有序");
    jsSidecar = valid.m_jsSidecar;
    jsSidecar["series"] = sp::Json::array();
    fnRejectSidecar(jsSidecar, "series 为空", "series 必须是");
    jsSidecar = valid.m_jsSidecar;
    const sp::Json jsOneSeries = jsSidecar["series"][0];
    jsSidecar["series"].push_back(jsOneSeries);
    fnRejectSidecar(jsSidecar, "series (stream,kind) 重复", "重复");
    jsSidecar = valid.m_jsSidecar;
    jsSidecar["series"][0]["dims"] = sp::Json::array();
    fnRejectSidecar(jsSidecar, "dims 为空", "dims 必须是");
    jsSidecar = valid.m_jsSidecar;
    jsSidecar["series"][0]["values"].erase(jsSidecar["series"][0]["values"].begin());
    fnRejectSidecar(jsSidecar, "values 行数不足", "values 行数");
    jsSidecar = valid.m_jsSidecar;
    jsSidecar["series"][0]["values"][0].push_back(2.0);
    fnRejectSidecar(jsSidecar, "values 行宽不符", "values 每行");
    jsSidecar = valid.m_jsSidecar;
    jsSidecar["series"][0]["values"][0][0] = "nan";
    fnRejectSidecar(jsSidecar, "values 非有限数字", "有限数字");

    sp::Json jsReport = curvesReport(valid.m_jsRef);
    jsReport["coverage"][1]["sample_count"] = 29;  // mmReportFixture 的第 2 项是 MM-T02。
    const std::string strSampleCount = workflow::validateMmReportEvidence(
        jsReport, evidencePathExpectation(valid.m_mapFiles, "0", "", ""),
        evidenceMemoryReader(valid.m_mapFiles));
    check(strSampleCount.find("sample_count") != std::string::npos,
          "曲线契约：MM-T02 sample_count 不符拒绝（原因 " + strSampleCount + "）");
    jsReport = curvesReport(valid.m_jsRef);
    const sp::Json jsTime02 = jsReport["coverage"][1];
    jsReport["coverage"].push_back(jsTime02);
    const std::string strDuplicateT02 = workflow::validateMmReportEvidence(
        jsReport, evidencePathExpectation(valid.m_mapFiles, "0", "", ""),
        evidenceMemoryReader(valid.m_mapFiles));
    check(strDuplicateT02.find("多个 time_axis/MM-T02") != std::string::npos,
          "曲线契约：多个 MM-T02 覆盖项拒绝（原因 " + strDuplicateT02 + "）");
}

// §12.2 运维指标：报告结论、覆盖不足、训练阻断、核验失败与证据/候选校验失败。
//
// 计数器是进程级单例，断言一律用增量；同一事件只应记一个名字。
void testQualityOpsMetrics() {
    const int64_t i64PassBefore = metricCounter("sp_quality_report_pass_total");
    const int64_t i64ReviewBefore = metricCounter("sp_quality_report_review_total");
    const int64_t i64RejectBefore = metricCounter("sp_quality_report_reject_total");
    const int64_t i64CoverageBefore = metricCounter("sp_quality_coverage_insufficient_total");
    const int64_t i64BlockedBefore = metricCounter("sp_quality_training_blocked_total");

    workflow::recordQualityReportOutcome(sp::parseJsonStrict(R"({
        "decision": "PASS",
        "qc_ref": {"coverage": [{"stream": "state", "execution": "executed"}],
                   "training_blockers": []}
    })", "quality result"));
    check(metricCounter("sp_quality_report_pass_total") == i64PassBefore + 1 &&
              metricCounter("sp_quality_report_review_total") == i64ReviewBefore &&
              metricCounter("sp_quality_report_reject_total") == i64RejectBefore,
          "运维指标：PASS 只计 pass");
    check(metricCounter("sp_quality_coverage_insufficient_total") == i64CoverageBefore &&
              metricCounter("sp_quality_training_blocked_total") == i64BlockedBefore,
          "运维指标：通过且无阻断的报告不计覆盖/训练阻断");

    workflow::recordQualityReportOutcome(sp::parseJsonStrict(R"({
        "decision": "REVIEW",
        "qc_ref": {"coverage": [{"stream": "state", "execution": "insufficient"},
                                {"stream": "cameras/left", "execution": "insufficient"}],
                   "training_blockers": ["camera_missing:right"]}
    })", "quality result"));
    check(metricCounter("sp_quality_report_review_total") == i64ReviewBefore + 1 &&
              metricCounter("sp_quality_coverage_insufficient_total") == i64CoverageBefore + 1,
          "运维指标：REVIEW 计一次，覆盖不足按报告只计一次");
    check(metricCounter("sp_quality_training_blocked_total") == i64BlockedBefore + 1,
          "运维指标：training_blockers 非空计训练阻断");

    workflow::recordQualityReportOutcome(
        sp::parseJsonStrict(R"({"decision": "REJECT"})", "quality result"));
    check(metricCounter("sp_quality_report_reject_total") == i64RejectBefore + 1,
          "运维指标：REJECT 计 reject");
    // 未知结论不猜测归类，也不改动任何结论计数器。
    const int64_t i64PassAfterReject = metricCounter("sp_quality_report_pass_total");
    workflow::recordQualityReportOutcome(
        sp::parseJsonStrict(R"({"decision": "MAYBE"})", "quality result"));
    check(metricCounter("sp_quality_report_pass_total") == i64PassAfterReject,
          "运维指标：未知结论不计入 PASS/REVIEW/REJECT");

    const int64_t i64QcFailedBefore = metricCounter("sp_quality_report_qc_failed_total");
    workflow::recordQualityQcFailed();
    check(metricCounter("sp_quality_report_qc_failed_total") == i64QcFailedBefore + 1,
          "运维指标：报告核验失败计 QC_FAILED");

    // 证据正文不可读：归入读取失败，不计结构/引用失败。
    const std::string strPath = "qc/evidence/000000/e-0123456789abcdef01234567.json";
    const std::string strBody = sp::dumpJson(
        {{"schema_version", 1}, {"evidence_id", "e-0123456789abcdef01234567"}});
    std::map<std::string, std::pair<std::string, std::string>> mapFiles;
    mapFiles[strPath] = {"blob-evidence", strBody};
    auto fnExpect = [&] {
        workflow::MmEvidenceExpectation expect =
            evidencePathExpectation(mapFiles, "0", "config-digest", "extractor_v1");
        expect.m_setEventIds = {"e1"};
        expect.m_bEventSetKnown = true;
        return expect;
    };
    const auto fnReport = [](const sp::Json &jsItem) {
        return sp::Json{{"evidence_index", sp::Json::array({jsItem})}};
    };
    const sp::Json jsItem = mmEvidenceItem(strPath, strBody);
    const int64_t i64EvidenceReadBefore = metricCounter("sp_quality_evidence_read_failed_total");
    const int64_t i64EvidenceInvalidBefore = metricCounter("sp_quality_evidence_invalid_total");
    const int64_t i64CandidatesInvalidBefore =
        metricCounter("sp_quality_candidates_invalid_total");
    const workflow::MmEvidenceBlobReader fnReadFail =
        [](const std::string &, std::string &) { return false; };
    workflow::MmEvidenceFailure eFailure = workflow::MmEvidenceFailure::kNone;
    check(!workflow::validateMmReportEvidence(fnReport(jsItem), fnExpect(), fnReadFail, &eFailure)
               .empty() &&
              eFailure == workflow::MmEvidenceFailure::kReadFailed,
          "运维指标：证据正文不可读归类为读取失败");
    check(metricCounter("sp_quality_evidence_read_failed_total") == i64EvidenceReadBefore + 1,
          "运维指标：读取失败计 evidence_read_failed");
    check(metricCounter("sp_quality_evidence_invalid_total") == i64EvidenceInvalidBefore &&
              metricCounter("sp_quality_candidates_invalid_total") ==
                  i64CandidatesInvalidBefore,
          "运维指标：读取失败不计其它证据/候选指标");

    // 结构/清单引用不符：归入证据结构失败。
    sp::Json jsBadItem = jsItem;
    jsBadItem["path"] = "qc/evidence/000000/not-registered.json";
    eFailure = workflow::MmEvidenceFailure::kNone;
    check(!workflow::validateMmReportEvidence(fnReport(jsBadItem), fnExpect(),
                                              evidenceMemoryReader(mapFiles), &eFailure)
               .empty() &&
              eFailure == workflow::MmEvidenceFailure::kInvalid,
          "运维指标：未登记证据路径归类为结构失败");
    check(metricCounter("sp_quality_evidence_invalid_total") == i64EvidenceInvalidBefore + 1 &&
              metricCounter("sp_quality_evidence_read_failed_total") ==
                  i64EvidenceReadBefore + 1,
          "运维指标：结构失败计 evidence_invalid 且不重复计读取失败");

    // 候选索引计数不符：归入候选校验失败。
    CandidatesFixture candidates = candidatesFixture();
    sp::Json jsBadRef = candidates.m_jsRef;
    jsBadRef["count"] = 3;
    const auto fnCandidatesReport = [](const sp::Json &jsRef) {
        return sp::Json{{"evidence_index", sp::Json::array()}, {"candidates_ref", jsRef}};
    };
    eFailure = workflow::MmEvidenceFailure::kNone;
    check(!workflow::validateMmReportEvidence(
               fnCandidatesReport(jsBadRef),
               evidencePathExpectation(candidates.m_mapFiles, "0", "config-digest",
                                       "extractor_v1"),
               evidenceMemoryReader(candidates.m_mapFiles), &eFailure)
               .empty() &&
              eFailure == workflow::MmEvidenceFailure::kCandidatesInvalid,
          "运维指标：候选计数不符归类为候选校验失败");
    check(metricCounter("sp_quality_candidates_invalid_total") ==
                  i64CandidatesInvalidBefore + 1 &&
              metricCounter("sp_quality_evidence_invalid_total") ==
                  i64EvidenceInvalidBefore + 1,
          "运维指标：候选失败只计 candidates_invalid");
}

// §12.2 冻结失败：训练准入不满足时冻结整次取消并计数。
void testQualityFreezeMetrics(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "quality-freeze-metrics");
    // 成员没有质检流转：admission.reasons 非空，冻结在 apply 内被拒。
    const sp::Json jsMembers =
        sp::Json::array({{{"package_id", "missing-package"}, {"episode_index", 0}}});
    const sp::Json jsCreated =
        fixture.apply(fixture.command("snapshot-create", "freeze-metrics-create",
                                      {{"members", jsMembers}}));
    check(jsCreated.value("ok", false), "冻结失败指标：创建草稿（got " + jsCreated.dump() + "）");
    const std::string strId = jsCreated.value("response", sp::Json::object())
                                  .value("snapshot_id", std::string());
    check(!strId.empty(), "冻结失败指标：草稿编号");
    const int64_t i64FreezeFailedBefore = metricCounter("sp_quality_freeze_failed_total");
    const sp::Json jsFreeze = fixture.apply(fixture.command(
        "snapshot-freeze", "freeze-metrics-fail",
        {{"snapshot_id", strId}, {"expected_revision", 1}}));
    check(jsFreeze.value("code", "") == "training_ineligible",
          "冻结失败指标：训练条件不足返回 training_ineligible（got " + jsFreeze.dump() + "）");
    check(metricCounter("sp_quality_freeze_failed_total") == i64FreezeFailedBefore + 1,
          "冻结失败指标：training_ineligible 计一次");
}

// 人工语义确认契约（证据契约 §5）：枚举、覆盖、证据引用与空事件集依据。
void testEventConfirmations() {
    auto fnConfirm = [](const std::string &strEventId) {
        return sp::Json{{"event_id", strEventId}, {"semantic_status", "confirmed"},
                        {"start_status", "confirmed"}, {"end_status", "confirmed"},
                        {"arm_status", "confirmed"},
                        {"evidence_ids", sp::Json::array({"e-1"})},
                        {"reason", "已对照画面核实"}};
    };
    auto fnExpect = [](std::set<std::string> setEvents, bool bKnown, bool bCoverage) {
        workflow::EventConfirmationExpectation expect;
        expect.m_setEventIds = std::move(setEvents);
        expect.m_bEventSetKnown = bKnown;
        expect.m_bRequireCoverage = bCoverage;
        expect.m_setEvidenceIds = {"e-1"};
        expect.m_bEvidenceSetKnown = true;
        return expect;
    };
    auto fnInput = [](const sp::Json &jsConfirmations, const sp::Json &jsBasis) {
        sp::Json jsInput = {{"event_confirmations", jsConfirmations}};
        if (!jsBasis.is_null()) jsInput["empty_event_basis"] = jsBasis;
        return jsInput;
    };
    const std::set<std::string> setEvents = {"e1", "e2"};
    check(workflow::validateEventConfirmations(
              fnInput(sp::Json::array({fnConfirm("e1"), fnConfirm("e2")}), sp::Json()),
              fnExpect(setEvents, true, true))
              .empty(),
          "语义确认：逐条覆盖通过");
    auto jsRejected = fnConfirm("e1");
    jsRejected["semantic_status"] = "rejected";
    auto strictAccept = fnExpect(setEvents, true, true);
    strictAccept.m_bStrictAcceptSemantics = true;
    check(!workflow::validateEventConfirmations(
               fnInput(sp::Json::array({jsRejected, fnConfirm("e2")}), sp::Json()),
               strictAccept)
               .empty(),
          "人工审核：任一事件语义不成立时不能确认合格");
    check(!workflow::validateEventConfirmations(
               fnInput(sp::Json::array({fnConfirm("e1")}), sp::Json()),
               fnExpect(setEvents, true, true))
               .empty(),
          "语义确认：漏项拒绝");
    check(!workflow::validateEventConfirmations(
               fnInput(sp::Json::array({fnConfirm("e1"), fnConfirm("e2"), fnConfirm("e3")}),
                       sp::Json()),
               fnExpect(setEvents, true, true))
               .empty(),
          "语义确认：多项拒绝");
    check(!workflow::validateEventConfirmations(
               fnInput(sp::Json::array({fnConfirm("e1"), fnConfirm("e1"), fnConfirm("e2")}),
                       sp::Json()),
               fnExpect(setEvents, true, true))
               .empty(),
          "语义确认：重复拒绝");
    auto fnItemWith = [&](const std::string &strEventId, const char *szField,
                          const sp::Json &jsValue) {
        sp::Json jsItem = fnConfirm(strEventId);
        if (jsValue.is_null()) jsItem.erase(szField);
        else jsItem[szField] = jsValue;
        return jsItem;
    };
    for (const auto &[szField, jsValue] : std::vector<std::pair<const char *, sp::Json>>{
             {"semantic_status", sp::Json("maybe")}, {"start_status", sp::Json("maybe")},
             {"end_status", sp::Json("maybe")}, {"arm_status", sp::Json("maybe")}}) {
        check(!workflow::validateEventConfirmations(
                   fnInput(sp::Json::array({fnItemWith("e1", szField, jsValue),
                                            fnConfirm("e2")}), sp::Json()),
                   fnExpect(setEvents, true, true))
                   .empty(),
              std::string("语义确认：非法枚举拒绝：") + szField);
    }
    check(!workflow::validateEventConfirmations(
               fnInput(sp::Json::array({fnItemWith("e1", "reason", sp::Json("")),
                                        fnConfirm("e2")}), sp::Json()),
               fnExpect(setEvents, true, true))
               .empty(),
          "语义确认：空 reason 拒绝");
    check(!workflow::validateEventConfirmations(
               fnInput(sp::Json::array({fnItemWith("e1", "evidence_ids",
                                                   sp::Json::array({"e-404"})),
                                        fnConfirm("e2")}), sp::Json()),
               fnExpect(setEvents, true, true))
               .empty(),
          "语义确认：证据 ID 不在当前报告拒绝");
    // 空事件集：必须空确认且给出依据。
    check(!workflow::validateEventConfirmations(
               fnInput(sp::Json::array(), sp::Json()), fnExpect({}, true, true))
               .empty(),
          "语义确认：空事件集缺 empty_event_basis 拒绝");
    check(!workflow::validateEventConfirmations(
               fnInput(sp::Json::array({fnConfirm("e1")}), sp::Json("空集")),
               fnExpect({}, true, true))
               .empty(),
          "语义确认：空事件集带确认项拒绝");
    check(workflow::validateEventConfirmations(
              fnInput(sp::Json::array(), sp::Json("已提交标注确认无事件")),
              fnExpect({}, true, true))
              .empty(),
          "语义确认：空事件集带依据通过");
    check(!workflow::validateEventConfirmations(
               fnInput(sp::Json::array(), sp::Json(std::string(4097, 'x'))),
               fnExpect({}, true, true))
               .empty(),
          "语义确认：empty_event_basis 超长拒绝");
    // 非 ACCEPT：不要求覆盖，已提供项仍做结构校验。
    check(workflow::validateEventConfirmations(
              fnInput(sp::Json::array({fnConfirm("e1")}), sp::Json()),
              fnExpect(setEvents, true, false))
              .empty(),
          "语义确认：非 ACCEPT 允许部分确认");
    // 事件集不可得：不做覆盖校验，只校验结构。
    check(workflow::validateEventConfirmations(
              fnInput(sp::Json::array({fnConfirm("e9")}), sp::Json()),
              fnExpect({}, false, true))
              .empty(),
          "语义确认：事件集不可得时只做结构校验");
    check(!workflow::validateEventConfirmations(
               sp::Json{{"event_confirmations", "not-array"}}, fnExpect({}, false, true))
               .empty(),
          "语义确认：event_confirmations 非数组拒绝");
    // ACCEPT 只能确认；否定/存疑必须走对应动作，且提示正确动作。
    {
        auto fnInputOf = [&](const sp::Json &jsItem) {
            return fnInput(sp::Json::array({jsItem, fnConfirm("e2")}), sp::Json());
        };
        auto fnSemantic = [&](const char *szField, const sp::Json &jsValue) {
            sp::Json jsItem = fnConfirm("e1");
            jsItem[szField] = jsValue;
            return jsItem;
        };
        const std::string strRejected = workflow::validateEventConfirmations(
            fnInputOf(fnSemantic("semantic_status", "rejected")), fnExpect(setEvents, true, true));
        check(strRejected.find("RETURN_FOR_EDIT") != std::string::npos,
              "语义确认：ACCEPT 下语义被拒绝提示走退回修改");
        const std::string strUnsure = workflow::validateEventConfirmations(
            fnInputOf(fnSemantic("semantic_status", "unsure")), fnExpect(setEvents, true, true));
        check(strUnsure.find("ESCALATE") != std::string::npos,
              "语义确认：ACCEPT 下语义存疑提示走待进一步确认");
        for (const char *szField : {"start_status", "end_status"}) {
            const std::string strError = workflow::validateEventConfirmations(
                fnInputOf(fnSemantic(szField, "rejected")), fnExpect(setEvents, true, true));
            check(strError.find("RETURN_FOR_EDIT") != std::string::npos,
                  std::string("语义确认：ACCEPT 下 ") + szField + " 被拒绝提示走退回修改");
        }
        const std::string strArm = workflow::validateEventConfirmations(
            fnInputOf(fnSemantic("arm_status", "rejected")), fnExpect(setEvents, true, true));
        check(strArm.find("RETURN_FOR_EDIT") != std::string::npos,
              "语义确认：ACCEPT 下 arm_status 被拒绝提示走退回修改");
        // 非 ACCEPT 时 rejected 是合法输入（退回修改表单本身）。
        check(workflow::validateEventConfirmations(
                  fnInputOf(fnSemantic("semantic_status", "rejected")),
                  fnExpect(setEvents, true, false))
                  .empty(),
              "语义确认：非 ACCEPT 允许语义拒绝");
    }
}

// 检查代次与执行尝试：重试任务 ID 必须包含 generation，且不复用上一代身份。
void testRetryTaskIdentity(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "retry-identity");
    WorkflowFixture fixture(pathRoot / "retry-identity");
    const std::string strPackage = "retry-identity-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    auto fnSeed = [&](const std::string &strTaskId, const sp::Json &jsExtra) {
        sp::Json jsFlow = {{"project_id", kProject}, {"package_id", strPackage},
            {"episode_index", 0}, {"state", "QC_FAILED"}, {"revision", 5}, {"round", 1},
            {"attempt", 1}, {"submission_id", "submission-retry"}, {"task_id", strTaskId},
            {"annotation_digest", "ann-retry"}, {"submitted_episode", sp::Json::object()},
            {"issues", sp::Json::array()}};
        for (auto iter = jsExtra.begin(); iter != jsExtra.end(); ++iter)
            jsFlow[iter.key()] = iter.value();
        fixture.put(strFlowKey, jsFlow);
        fixture.put(keyConversion(strTaskId),
                    {{"task_id", strTaskId}, {"project_id", kProject},
                     {"source_package_id", strPackage}, {"converter", "lerobot-event-qc"},
                     {"state", "FAILED"}, {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                                                          {"workflow_round", uint64_t{1}}}}});
    };
    auto fnRetry = [&](const std::string &strKey, bool bV2 = true) {
        sp::Json jsCommand = fixture.commandNew(
            "retry", strKey,
            sp::Json{{"package_id", strPackage}, {"episode_index", 0},
                     {"expected_revision", 5}, {"round", 1}, {"reason", "重试"}});
        if (bV2) jsCommand["quality_interpretation_version"] = uint64_t{2};
        return fixture.apply(jsCommand);
    };
    // generation=1：第一次重试 attempt=2。
    fnSeed("task-gen1", {{"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
                         {"quality_config_id", "config-a"},
                         {"quality_config_digest", "digest-a"},
                         {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
                         {"generation", 1}});
    check(fnRetry("retry-gen1").value("ok", false), "重试身份：generation=1 重试成功");
    const sp::Json jsFlowGen1 = workflow::read(*fixture.m_pMeta, strFlowKey);
    const std::string strTaskGen1 =
        sp::sha256Hex("submission-retry/qc/1/2").substr(0, 32);
    check(jsFlowGen1.value("task_id", "") == strTaskGen1 &&
              jsFlowGen1.value("attempt", 0) == 2,
          "重试身份：任务 ID 含 generation 与 attempt（got " +
              jsFlowGen1.value("task_id", "") + "）");
    const sp::Json jsTaskGen1 =
        sp::parseJsonStrict(*fixture.m_pMeta->getConversion(strTaskGen1), "task");
    check(jsTaskGen1.value("quality_generation", uint64_t{0}) == 1 &&
              jsTaskGen1.value("quality_attempt", uint64_t{0}) == 2,
          "重试身份：任务同步冻结 generation/attempt");
    // generation=2（复检后）：第一次重试与 generation=1 的任务 ID 不同。
    fnSeed("task-gen2", {{"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
                         {"quality_config_id", "config-a"},
                         {"quality_config_digest", "digest-a"},
                         {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
                         {"generation", 2}});
    check(fnRetry("retry-gen2").value("ok", false), "重试身份：generation=2 重试成功");
    const sp::Json jsFlowGen2 = workflow::read(*fixture.m_pMeta, strFlowKey);
    const std::string strTaskGen2 =
        sp::sha256Hex("submission-retry/qc/2/2").substr(0, 32);
    check(jsFlowGen2.value("task_id", "") == strTaskGen2 &&
              strTaskGen2 != strTaskGen1,
          "重试身份：不同代次的第一次重试任务 ID 不冲突");
    // 旧模式（无 generation）：沿用旧规则，保持历史身份。
    fnSeed("task-legacy", {{"quality_mode", nullptr}});
    fixture.put(strFlowKey, {{"project_id", kProject}, {"package_id", strPackage},
        {"episode_index", 0}, {"state", "QC_FAILED"}, {"revision", 5}, {"round", 1},
        {"attempt", 1}, {"submission_id", "submission-retry"}, {"task_id", "task-legacy"}});
    fixture.put(keyConversion("task-legacy"),
                {{"task_id", "task-legacy"}, {"project_id", kProject},
                 {"source_package_id", strPackage}, {"converter", "lerobot-event-qc"},
                 {"state", "FAILED"}, {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                                                      {"workflow_round", uint64_t{1}}}}});
    check(fnRetry("retry-legacy").value("ok", false), "重试身份：旧模式重试成功");
    check(workflow::read(*fixture.m_pMeta, strFlowKey).value("task_id", "") ==
              sp::sha256Hex("submission-retry/qc/2").substr(0, 32),
          "重试身份：旧模式沿用旧任务 ID 规则");
}

// 能力声明：config_contract_versions 由任务冻结，旧 Worker 缺该字段不得领取。
void testCapabilityContractVersions() {
    const sp::Json jsRequired = {{"config_contract_versions", sp::Json::array({"1"})}};
    check(sp::engine::conversionCapabilitiesMatch(
              jsRequired, {{"config_contract_versions", sp::Json::array({"1"})}}),
          "能力匹配：契约版本匹配可领取");
    check(!sp::engine::conversionCapabilitiesMatch(jsRequired, sp::Json::object()),
          "能力匹配：旧 Worker 不声明契约版本不得领取");
    check(!sp::engine::conversionCapabilitiesMatch(
              jsRequired, {{"config_contract_versions", sp::Json::array({"0"})}}),
          "能力匹配：契约版本不符不得领取");
    check(sp::engine::conversionCapabilitiesMatch(
              sp::Json::object(), {{"config_contract_versions", sp::Json::array({"0"})}}),
          "能力匹配：任务未要求时不约束契约版本");
}

// Worker presence 观察窗的精确边界：恰好 300000ms 仍在窗口内，300001ms 才移除。
// 时钟由测试缝替换，观察与建议字段仍走生产实现，不等待真实 300s。
void testWorkerPresenceExpiryBoundary(const fs::path &pathRoot) {
    DistributedEngine engine(workflowConfig(pathRoot / "worker-presence-expiry"),
                             manualMetricsComponentsForTest());
    const int64_t i64BaseMs = 1780000000000;
    int64_t i64NowMs = i64BaseMs;
    setWorkerPresenceClockForTest(engine, [&i64NowMs] { return i64NowMs; });

    const sp::Json jsRequired = {{"modes", sp::Json::array({"annotated_multimodal_v1"})}};
    const sp::Json jsCaps = jsRequired;
    observeQualityWorkerClaimForTest(engine, kProject, "presence-edge", jsCaps, 5);
    sp::Json jsPresence = qualityWorkerPresenceAdvisoryForTest(
        engine, kProject, true, 5, jsRequired);
    check(jsPresence.value("observed_workers", int64_t{-1}) == 1 &&
              jsPresence.value("compatible_workers", int64_t{-1}) == 1,
          "presence 边界：刚观察到的 Worker 计入 observed/compatible");

    i64NowMs = i64BaseMs + 299999;
    jsPresence = qualityWorkerPresenceAdvisoryForTest(engine, kProject, true, 5, jsRequired);
    check(jsPresence.value("observed_workers", int64_t{-1}) == 1,
          "presence 边界：299999ms 仍在窗口内");

    // 恰好 300000ms：purge 使用 `< oldest`，相等不删除。
    i64NowMs = i64BaseMs + 300000;
    jsPresence = qualityWorkerPresenceAdvisoryForTest(engine, kProject, true, 5, jsRequired);
    check(jsPresence.value("observed_workers", int64_t{-1}) == 1,
          "presence 边界：恰好 300000ms 仍保留");

    i64NowMs = i64BaseMs + 300001;
    jsPresence = qualityWorkerPresenceAdvisoryForTest(engine, kProject, true, 5, jsRequired);
    check(jsPresence.value("observed_workers", int64_t{-1}) == 0 &&
              jsPresence.value("compatible_workers", int64_t{-1}) == 0,
          "presence 边界：300001ms 后才移除");

    // 过期后重新观察建立新条目；窗口内再次观察必须刷新同一 (project, worker) 的 last_seen，
    // 而不是新增第二条。刷新后按新的起点重新计算整段 300s。
    i64NowMs = i64BaseMs + 300001;
    observeQualityWorkerClaimForTest(engine, kProject, "presence-edge", jsCaps, 5);
    const int64_t i64RefreshedAtMs = i64BaseMs + 450000;
    i64NowMs = i64RefreshedAtMs;
    observeQualityWorkerClaimForTest(engine, kProject, "presence-edge", jsCaps, 5);
    i64NowMs = i64RefreshedAtMs + 299999;
    jsPresence = qualityWorkerPresenceAdvisoryForTest(engine, kProject, true, 5, jsRequired);
    check(jsPresence.value("observed_workers", int64_t{-1}) == 1,
          "presence 边界：刷新后 299999ms 仍在窗口内");
    i64NowMs = i64RefreshedAtMs + 300000;
    jsPresence = qualityWorkerPresenceAdvisoryForTest(engine, kProject, true, 5, jsRequired);
    check(jsPresence.value("observed_workers", int64_t{-1}) == 1,
          "presence 边界：刷新后恰好 300000ms 仍保留");
    i64NowMs = i64RefreshedAtMs + 300001;
    jsPresence = qualityWorkerPresenceAdvisoryForTest(engine, kProject, true, 5, jsRequired);
    check(jsPresence.value("observed_workers", int64_t{-1}) == 0,
          "presence 边界：刷新后 300001ms 移除");

    // 超大 Worker ID 使窗口标记为不完整（counts=null），该标记同样在恰好 300000ms 恢复。
    i64NowMs = i64BaseMs;
    observeQualityWorkerClaimForTest(engine, kProject, std::string(129, 'w'), sp::Json(), 6);
    i64NowMs = i64BaseMs + 299999;
    jsPresence = qualityWorkerPresenceAdvisoryForTest(engine, kProject, true, 6, jsRequired);
    check(jsPresence["observed_workers"].is_null() &&
              jsPresence["compatible_workers"].is_null(),
          "presence 边界：不完整窗口在 299999ms 仍返回 null");
    i64NowMs = i64BaseMs + 300000;
    jsPresence = qualityWorkerPresenceAdvisoryForTest(engine, kProject, true, 6, jsRequired);
    check(jsPresence.value("observed_workers", int64_t{-1}) == 0,
          "presence 边界：不完整窗口在恰好 300000ms 恢复计数");
}

// 覆盖要求按冻结配置逐路/逐规则；契约 0 保持旧最小要求。
void testMmReportFrozenCoverage() {
    auto fnReport = [] {
        sp::Json js = mmReportFixture();
        js["decision"] = "REVIEW";
        return js;
    };
    auto fnExpect = [] {
        workflow::MmReportExpectation expect = mmReportExpectation();
        expect.m_bConfigCoverage = true;
        expect.m_mapRequiredCoverage = {{"cameras/head", "MM-C01"},
                                        {"arm/left", "MM-J01"},
                                        {"gripper/left", "MM-G01"}};
        return expect;
    };
    const std::string strMissing = workflow::validateMmReport(fnReport(), fnExpect());
    check(strMissing.find("必需检查") != std::string::npos,
          "覆盖配置：缺少冻结配置要求的逐路检查拒绝（got " + strMissing + "）");
    sp::Json jsReport = fnReport();
    jsReport["coverage"].push_back(
        mmCoverageItem("cameras/head", "MM-C01", "completed", "clear"));
    jsReport["coverage"].push_back(
        mmCoverageItem("arm/left", "MM-J01", "completed", "clear"));
    jsReport["coverage"].push_back(
        mmCoverageItem("gripper/left", "MM-G01", "completed", "clear"));
    check(workflow::validateMmReport(jsReport, fnExpect()).empty(),
          "覆盖配置：补齐逐路/逐规则检查后通过（原因 " +
              workflow::validateMmReport(jsReport, fnExpect()) + "）");
    // 同一份报告在契约 0（不按配置）时仍走旧最小要求。
    check(workflow::validateMmReport(fnReport(), mmReportExpectation()).empty(),
          "覆盖配置：契约 0 沿用旧最小要求");
}


// 人工语义确认（证据契约 §5）：apply 侧覆盖、证据引用与审核记录字段。
void testReviewEventConfirmations(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "review-confirmations");
    const std::string strPackage = "review-confirm-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    const std::string strLeaseToken = "review-confirm-lease";
    const sp::Json jsQcRef = {{"package_id", "qc-package"}, {"version", 1},
        {"report_sha256", "report-confirm"}, {"quality_generation", 1},
        {"quality_report_schema_version", "2"}};
    const auto fnSeedLease = [&] {
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = kProject;
        episode.m_strPackageId = strPackage;
        episode.m_u64EpisodeIndex = 0;
        episode.m_u64PublishedVersion = 1;
        episode.m_strLeaseUserId = fixture.m_strUser;
        episode.m_strLeasePurpose = "review";
        episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
        episode.i64LeaseExpiresMs = kNow + 60000;
        check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
                  keyAnnotationEpisode(kProject, strPackage, 0), encodeAnnotationEpisode(episode)),
              "语义确认：审核租约");
    };
    const auto fnSeedFlow = [&](const sp::Json &jsEvents, bool bQuality) {
        sp::Json jsFlow = {{"project_id", kProject}, {"package_id", strPackage},
            {"episode_index", 0}, {"state", "AWAITING_REVIEW"}, {"revision", 5},
            {"round", 1}, {"attempt", 1}, {"submission_id", "submission-confirm"},
            {"annotation_digest", "ann-confirm"}, {"task_id", "task-confirm"},
            {"machine_decision", "REVIEW"}, {"issues", sp::Json::array()},
            {"submitted_episode", {{"outcome", "success"}, {"events", jsEvents}}}};
        if (bQuality) {
            jsFlow["generation"] = 1;
            jsFlow["quality_mode"] = workflow::kQualityModeAnnotatedMultimodalV1;
            jsFlow["quality_config_id"] = "config-a";
            jsFlow["quality_config_digest"] = "digest-a";
            jsFlow["quality_report_schema_version"] = "2";
            jsFlow["quality_attempt"] = 1;
            jsFlow["qc_ref"] = jsQcRef;
        } else {
            jsFlow["qc_ref"] = sp::Json{{"package_id", "qc-legacy"}, {"version", 1},
                                        {"report_sha256", "legacy"}};
        }
        fixture.put(strFlowKey, jsFlow);
        fnSeedLease();
    };
    auto fnConfirmation = [](const std::string &strEventId,
                             const sp::Json &jsEvidenceIds) {
        return sp::Json{{"event_id", strEventId}, {"semantic_status", "confirmed"},
                        {"start_status", "confirmed"}, {"end_status", "confirmed"},
                        {"arm_status", "confirmed"}, {"evidence_ids", jsEvidenceIds},
                        {"reason", "已对照画面核实"}};
    };
    auto fnInput = [&](const sp::Json &jsConfirmations, const sp::Json &jsBasis,
                       const std::string &strDecision, bool bQuality) {
        sp::Json jsInput = {{"package_id", strPackage}, {"episode_index", 0},
            {"expected_revision", 5}, {"round", 1},
            {"qc_ref", bQuality ? jsQcRef
                                : sp::Json{{"package_id", "qc-legacy"}, {"version", 1},
                                           {"report_sha256", "legacy"}}},
            {"lease_token", strLeaseToken}, {"decision", strDecision},
            {"reason", "复核通过"}, {"issue_resolutions", sp::Json::array()},
            {"event_confirmations", jsConfirmations}};
        if (bQuality) jsInput["generation"] = 1;
        if (!jsBasis.is_null()) jsInput["empty_event_basis"] = jsBasis;
        if (strDecision == "RETURN_FOR_EDIT")
            jsInput["return_issues"] = sp::Json::array({{{"reason", "补画面"}}});
        return jsInput;
    };
    auto fnCommand = [&](const sp::Json &jsInput, const std::string &strKey,
                         const sp::Json &jsEventIds, bool bEventSetKnown) {
        sp::Json jsCommand = fixture.commandNew("review", strKey, jsInput);
        jsCommand["review_event_ids"] = jsEventIds;
        jsCommand["review_event_set_known"] = bEventSetKnown;
        jsCommand["review_evidence_ids"] = sp::Json::array({"e-1"});
        jsCommand["review_evidence_set_known"] = true;
        return jsCommand;
    };
    const sp::Json jsEvents = sp::Json::array(
        {{{"event_id", "e1"}, {"start_us", 0}, {"end_us", 100}},
         {{"event_id", "e2"}, {"start_us", 200}, {"end_us", 300}}});
    const sp::Json jsEventIds = sp::Json::array({"e1", "e2"});
    fnSeedFlow(jsEvents, true);

    // 覆盖不完整 / 多项 / 重复 / 枚举 / 空 reason / 证据不存在：均为 422。
    const auto fnExpectFail = [&](const sp::Json &jsInput, const std::string &strKey,
                                  const std::string &strWhat) {
        const sp::Json jsResult = fixture.apply(fnCommand(jsInput, strKey, jsEventIds, true));
        check(!jsResult.value("ok", true) && jsResult.value("code", "") == "invalid_request",
              "语义确认：" + strWhat + " 按非法请求拒绝（got " + jsResult.dump() + "）");
    };
    fnExpectFail(fnInput(sp::Json::array({fnConfirmation("e1", {"e-1"})}), sp::Json(),
                         "ACCEPT", true), "review-confirm-missing", "漏项");
    fnExpectFail(fnInput(sp::Json::array({fnConfirmation("e1", {"e-1"}),
                                          fnConfirmation("e2", {"e-1"}),
                                          fnConfirmation("e3", {"e-1"})}), sp::Json(),
                         "ACCEPT", true), "review-confirm-extra", "多项");
    fnExpectFail(fnInput(sp::Json::array({fnConfirmation("e1", {"e-1"}),
                                          fnConfirmation("e1", {"e-1"}),
                                          fnConfirmation("e2", {"e-1"})}), sp::Json(),
                         "ACCEPT", true), "review-confirm-duplicate", "重复");
    {
        sp::Json jsBadEnum = fnConfirmation("e1", sp::Json::array({"e-1"}));
        jsBadEnum["arm_status"] = "maybe";
        fnExpectFail(fnInput(sp::Json::array({jsBadEnum, fnConfirmation("e2", {"e-1"})}),
                             sp::Json(), "ACCEPT", true),
                     "review-confirm-enum", "非法枚举");
        sp::Json jsNoReason = fnConfirmation("e1", sp::Json::array({"e-1"}));
        jsNoReason["reason"] = "";
        fnExpectFail(fnInput(sp::Json::array({jsNoReason, fnConfirmation("e2", {"e-1"})}),
                             sp::Json(), "ACCEPT", true),
                     "review-confirm-reason", "空 reason");
        fnExpectFail(fnInput(sp::Json::array({fnConfirmation("e1", sp::Json::array({"e-404"})),
                                               fnConfirmation("e2", {"e-1"})}),
                             sp::Json(), "ACCEPT", true),
                     "review-confirm-evidence", "evidence_id 不存在");
    }
    // 空事件集：必须空确认且给出依据。
    fnSeedFlow(sp::Json::array(), true);
    fnExpectFail(fnInput(sp::Json::array(), sp::Json(), "ACCEPT", true),
                 "review-confirm-empty-basis", "空事件集缺依据");
    // 非 ACCEPT：不要求覆盖，已提供项仍做结构校验。
    check(fixture.apply(fnCommand(
              fnInput(sp::Json::array({fnConfirmation("e1", {"e-1"})}), sp::Json(),
                      "RETURN_FOR_EDIT", true), "review-confirm-return", jsEventIds, true))
              .value("ok", false),
          "语义确认：非 ACCEPT 允许部分确认");
    // 完整覆盖：写入 review 并绑定报告身份、代次与标注摘要。
    fnSeedFlow(jsEvents, true);
    const sp::Json jsAccepted = fixture.apply(fnCommand(
        fnInput(sp::Json::array({fnConfirmation("e1", sp::Json::array({"e-1"})),
                                 fnConfirmation("e2", sp::Json::array({"e-1"}))}),
                sp::Json(), "ACCEPT", true), "review-confirm-ok", jsEventIds, true));
    check(jsAccepted.value("ok", false), "语义确认：完整覆盖通过（" + jsAccepted.dump() + "）");
    const sp::Json jsReview = workflow::read(*fixture.m_pMeta, strFlowKey)
                                  .value("review", sp::Json::object());
    check(jsReview.value("event_confirmations", sp::Json::array()).size() == 2 &&
              jsReview.value("annotation_digest", std::string()) == "ann-confirm" &&
              jsReview.value("generation", uint64_t{0}) == 1 &&
              jsReview.value("qc_ref", sp::Json::object()) == jsQcRef &&
              !jsReview.value("reviewed_at", std::string()).empty() &&
              jsReview.value("empty_event_basis", std::string()).empty(),
          "语义确认：审核记录写入确认项、摘要、报告身份与时间（got " +
              jsReview.dump() + "）");
    // 非新版 flow 不强制：无 quality_mode 时允许不带确认项。
    fnSeedFlow(jsEvents, false);
    check(fixture.apply(fnCommand(fnInput(sp::Json::array(), sp::Json(), "ACCEPT", false),
                                  "review-confirm-legacy", sp::Json::array(), false))
              .value("ok", false),
          "语义确认：非新版流程不强制覆盖");
}

// 人工语义确认的请求侧预检：读取当前报告证据索引，跨报告/证据不存在按错误码拒绝。
void testReviewConfirmationsLeader(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "review-confirm-leader");
    fs::remove_all(pathRoot / "version-reference");
    fs::remove_all(pathRoot / "version-reference-delete");
    fs::remove_all(pathRoot / "chunked-acceptance");
    fs::remove_all(pathRoot / "chunked-paging");
    DistributedEngine engine(workflowConfig(pathRoot / "review-confirm-leader"),
                             manualMetricsComponentsForTest());
    check(engine.start(), "语义预检：引擎启动");
    waitEngineLeader(engine, "语义预检");
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->putProject(kProject, sp::dumpJson({{"project_id", kProject},
                                                    {"project_name", "workflow"}})),
          "语义预检：项目就绪");
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    auto [strUser, strSession] =
        seedAdminAndSession(engine, "confirm-admin", "confirm-admin", i64Now, i64Now + 3600000);
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::kFeature,
                            sp::dumpJson({{"enabled", true},
                                          {"created_at", "2026-05-28T00:00:00Z"}})),
          "语义预检：启用质量工作流");
    // 报告：证据索引包含 e-1/e-2；分块与对象按现有 4MiB 读取路径落盘。
    const std::string strReport = sp::dumpJson(
        {{"schema_version", 2}, {"episode_index", 0},
         {"configuration", {{"config_digest", "digest-a"}, {"extractor_version", "fx_v1.3"}}},
         {"evidence_index", sp::Json::array({{{"evidence_id", "e-1"}},
                                             {{"evidence_id", "e-2"}}})}});
    const std::string strSha = sp::sha256Hex(strReport);
    const std::string strBlobId = sp::sha256Hex("confirm/blob").substr(0, 32);
    ChunkRecord chunk;
    chunk.m_strChunkId = strSha;
    chunk.m_u64Length = strReport.size();
    chunk.m_strSha256 = strSha;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_u64Generation = 1;
    chunk.m_eState = ChunkState::kCommitted;
    chunk.m_i64CreatedAtMs = i64Now;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
    ObjectRecord object;
    object.m_strObjectId = strBlobId;
    object.m_strTenant = kProject;
    object.m_u64Size = strReport.size();
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_strSha256 = strSha;
    object.m_vChunks = {{0, strSha, strReport.size()}};
    object.i64CreatedAtMs = i64Now;
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    const fs::path pathChunk = chunkStoreForTest(engine)->chunkPath(strSha);
    fs::create_directories(pathChunk.parent_path());
    writeFileBytesForTest(pathChunk.string(), strReport);
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta("qc-confirm", pkgMetaJson(kProject, "qc-confirm", 1)));
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(
                    "qc-confirm", 1,
                    sp::dumpJson({{"package_id", "qc-confirm"}, {"version", 1},
                        {"state", "PUBLISHED"}, {"manifest_digest", strSha},
                        {"created_at", "2026-05-28T00:00:00Z"},
                        {"published_at", "2026-05-28T00:00:00Z"},
                        {"manifest", {{"metadata", sp::Json::object()},
                                      {"entries", sp::Json::array({{{"path",
                                          "qc/episodes/000000.json"}, {"role", "auxiliary"},
                                          {"blob_id", strBlobId}, {"size", strReport.size()},
                                          {"sha256", strSha}}})}}}})));
    const std::string strPackage = "confirm-package";
    const std::string strLeaseToken = "confirm-lease";
    const sp::Json jsQcRef = {{"package_id", "qc-confirm"}, {"version", 1},
        {"report_sha256", strSha}, {"report_blob_id", strBlobId},
        {"quality_generation", 1}, {"quality_report_schema_version", "2"}};
    auto fnSeed = [&](const sp::Json &jsQcRefSeed) {
        const sp::Json jsFlow = {{"project_id", kProject}, {"package_id", strPackage},
            {"episode_index", 0}, {"state", "AWAITING_REVIEW"}, {"revision", 5},
            {"round", 1}, {"attempt", 1}, {"generation", 1},
            {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
            {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
            {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
            {"submission_id", "submission-confirm"}, {"annotation_digest", "ann-confirm"},
            {"task_id", "task-confirm"}, {"qc_ref", jsQcRefSeed},
            {"machine_decision", "REVIEW"}, {"issues", sp::Json::array()},
            {"submitted_episode", {{"outcome", "success"},
                                   {"events", sp::Json::array(
                                        {{{"event_id", "e1"}}, {{"event_id", "e2"}}})}}}};
        check(pMeta->putGeneric(MetaState::cfMeta(),
                                workflow::key(kProject, strPackage, 0),
                                sp::dumpJson(jsFlow)),
              "语义预检：流转落盘");
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = kProject;
        episode.m_strPackageId = strPackage;
        episode.m_u64EpisodeIndex = 0;
        episode.m_u64PublishedVersion = 1;
        episode.m_strLeaseUserId = strUser;
        episode.m_strLeasePurpose = "review";
        episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
        episode.i64LeaseExpiresMs = i64Now + 60000;
        check(pMeta->putGeneric(MetaState::cfMeta(),
                                keyAnnotationEpisode(kProject, strPackage, 0),
                                encodeAnnotationEpisode(episode)),
              "语义预检：审核租约");
    };
    auto fnConfirmation = [](const std::string &strEventId, const sp::Json &jsEvidenceIds) {
        return sp::Json{{"event_id", strEventId}, {"semantic_status", "confirmed"},
                        {"start_status", "confirmed"}, {"end_status", "confirmed"},
                        {"arm_status", "confirmed"}, {"evidence_ids", jsEvidenceIds},
                        {"reason", "已对照画面核实"}};
    };
    auto fnInput = [&](const sp::Json &jsQcRefInput, const sp::Json &jsConfirmations) {
        return sp::Json{{"package_id", strPackage}, {"episode_index", 0},
            {"expected_revision", 5}, {"round", 1}, {"generation", 1},
            {"qc_ref", jsQcRefInput}, {"lease_token", strLeaseToken},
            {"decision", "ACCEPT"}, {"reason", "复核通过"},
            {"issue_resolutions", sp::Json::array()},
            {"event_confirmations", jsConfirmations}};
    };
    auto fnReview = [&](const sp::Json &jsInput, const std::string &strKey) {
        return engine.workflowRequest(kProject, strUser, strSession, "review", jsInput,
                                      strKey);
    };
    // 完整覆盖 + 证据 ID 取自当前报告：通过。
    fnSeed(jsQcRef);
    const EngineResult resOk = fnReview(
        fnInput(jsQcRef, sp::Json::array(
                             {fnConfirmation("e1", sp::Json::array({"e-1"})),
                              fnConfirmation("e2", sp::Json::array({"e-1", "e-2"}))})),
        "confirm-review-ok");
    check(resOk.m_nStatus == 200, "语义预检：完整覆盖通过（实际 " +
                                      std::to_string(resOk.m_nStatus) + " " +
                                      resOk.m_jsBody.dump() + "）");
    check(resOk.m_jsBody.value("review", sp::Json::object())
                  .value("event_confirmations", sp::Json::array())
                  .size() == 2 &&
              !resOk.m_jsBody.value("review", sp::Json::object())
                   .value("reviewed_at", std::string())
                   .empty(),
          "语义预检：审核响应回带确认项与服务端时间");
    // 证据 ID 不在当前报告：422。
    fnSeed(jsQcRef);
    const EngineResult resEvidence = fnReview(
        fnInput(jsQcRef, sp::Json::array({fnConfirmation("e1", sp::Json::array({"e-404"})),
                                          fnConfirmation("e2", sp::Json::array({"e-1"}))})),
        "confirm-review-evidence");
    check(resEvidence.m_nStatus == 422 &&
              resEvidence.m_jsBody["error"].value("code", "") == "invalid_request",
          "语义预检：evidence_id 不在当前报告返回 422");
    // 漏项：422。
    fnSeed(jsQcRef);
    const EngineResult resMissing = fnReview(
        fnInput(jsQcRef, sp::Json::array({fnConfirmation("e1", sp::Json::array({"e-1"}))})),
        "confirm-review-missing");
    check(resMissing.m_nStatus == 422, "语义预检：事件覆盖不全返回 422");
    // 报告摘要被替换：qc_ref 与 flow 一致但正文摘要不符 -> 409 qc_stale。
    sp::Json jsWrongSha = jsQcRef;
    jsWrongSha["report_sha256"] = std::string(64, 'a');
    fnSeed(jsWrongSha);
    const EngineResult resStale = fnReview(
        fnInput(jsWrongSha,
                sp::Json::array({fnConfirmation("e1", sp::Json::array({"e-1"})),
                                 fnConfirmation("e2", sp::Json::array({"e-1"}))})),
        "confirm-review-stale");
    check(resStale.m_nStatus == 409 &&
              resStale.m_jsBody["error"].value("code", "") == "qc_stale",
          "语义预检：报告摘要变化返回 409 qc_stale");
    engine.stop();
}

// 证据/源数据保护：活动流转引用的版本命中矩阵（只读 helper）。
void testVersionReferenceProtection(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "version-reference");
    const std::string strFlowKey = workflow::key(kProject, "derived-pkg", 4);
    const auto fnFlow = [&](const std::string &strState) {
        return sp::Json{{"project_id", kProject}, {"package_id", "derived-pkg"},
            {"episode_index", 4}, {"state", strState}, {"round", 1},
            {"annotation_version", 7},
            {"qc_ref", {{"package_id", "qc-pkg"}, {"version", 3},
                        {"source_package_id", "src-pkg"}, {"source_version", 2}}}};
    };
    fixture.put(strFlowKey, fnFlow("AWAITING_REVIEW"));
    std::string strHolder;
    check(workflow::versionReferencedByActiveQualityFlow(*fixture.m_pMeta, kProject, "qc-pkg", 3,
                                                         strHolder) &&
              strHolder == "derived-pkg/4/AWAITING_REVIEW",
          "引用保护：qc_ref 结果版本命中并给出位置（got " + strHolder + "）");
    strHolder.clear();
    check(workflow::versionReferencedByActiveQualityFlow(*fixture.m_pMeta, kProject,
                                                         "derived-pkg", 7, strHolder),
          "引用保护：被检派生版本命中");
    check(workflow::versionReferencedByActiveQualityFlow(*fixture.m_pMeta, kProject, "src-pkg", 2,
                                                         strHolder),
          "引用保护：qc_ref 源版本命中");
    check(!workflow::versionReferencedByActiveQualityFlow(*fixture.m_pMeta, kProject, "qc-pkg", 4,
                                                          strHolder),
          "引用保护：其它版本不命中");
    check(!workflow::versionReferencedByActiveQualityFlow(*fixture.m_pMeta, kProject, "other-pkg",
                                                          3, strHolder),
          "引用保护：其它包不命中");
    check(!workflow::versionReferencedByActiveQualityFlow(*fixture.m_pMeta, "other-project",
                                                          "qc-pkg", 3, strHolder),
          "引用保护：跨项目不命中");

    for (const char *szState :
         {"QC_QUEUED", "QC_RUNNING", "QC_FAILED", "AWAITING_REVIEW", "NEEDS_CONFIRMATION",
          "APPROVED", "RETURNED", "QUARANTINED"}) {
        fixture.put(strFlowKey, fnFlow(szState));
        check(workflow::versionReferencedByActiveQualityFlow(*fixture.m_pMeta, kProject, "qc-pkg",
                                                             3, strHolder),
              std::string("引用保护：活动状态阻断删除 ") + szState);
    }
    for (const char *szState : {"CLOSED", "UNSUBMITTED", "APPROVING", ""}) {
        fixture.put(strFlowKey, fnFlow(szState));
        check(!workflow::versionReferencedByActiveQualityFlow(*fixture.m_pMeta, kProject,
                                                              "qc-pkg", 3, strHolder),
              std::string("引用保护：非活动状态不阻断 ") + szState);
    }
    // 历史轮次副本不参与：旧判定让版本可回收。
    fixture.put(strFlowKey, fnFlow("CLOSED"));
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), "quality/round/x/y/4/1",
                                      sp::dumpJson(fnFlow("APPROVED"))),
          "引用保护：历史轮次副本落盘");
    check(!workflow::versionReferencedByActiveQualityFlow(*fixture.m_pMeta, kProject, "qc-pkg", 3,
                                                          strHolder),
          "引用保护：历史轮次副本不阻断");
    // 损坏/空/非对象记录跳过，不影响后续判定。
    fixture.put(strFlowKey, fnFlow("APPROVED"));
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
                                      workflow::prefix(kProject) + "bad", "{not-json"),
          "引用保护：损坏记录落盘");
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
                                      workflow::prefix(kProject) + "empty", ""),
          "引用保护：空记录落盘");
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
                                      workflow::prefix(kProject) + "array", "[]"),
          "引用保护：非对象记录落盘");
    check(workflow::versionReferencedByActiveQualityFlow(*fixture.m_pMeta, kProject, "qc-pkg", 3,
                                                         strHolder),
          "引用保护：损坏记录不影响其它流转判定");
}

// 证据/源数据保护：删除版本的 HTTP 码与 GC 生命周期（真实引擎）。
void testVersionReferenceDelete(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "version-reference-delete");
    DistributedEngine engine(workflowConfig(pathRoot / "version-reference-delete"),
                             manualMetricsComponentsForTest());
    check(engine.start(), "引用保护：引擎启动");
    waitEngineLeader(engine, "引用保护");
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->putProject(kProject, sp::dumpJson({{"project_id", kProject},
                                                    {"project_name", "workflow"}})),
          "引用保护：项目就绪");
    seedPublishedPackage(engine, kProject, "derived-pkg", "dev", "task");
    seedPublishedPackage(engine, kProject, "qc-pkg", "dev", "task");
    seedPublishedPackage(engine, kProject, "other-pkg", "dev", "task");
    seedPublishedPackage(engine, kProject, "pinned-pkg", "dev", "task");
    const auto fnSeedFlow = [&](const std::string &strState) {
        check(pMeta->putGeneric(MetaState::cfMeta(),
                                workflow::key(kProject, "derived-pkg", 0),
                                sp::dumpJson({{"project_id", kProject},
                                              {"package_id", "derived-pkg"},
                                              {"episode_index", 0}, {"state", strState},
                                              {"round", 1}, {"annotation_version", 1},
                                              {"qc_ref", {{"package_id", "qc-pkg"},
                                                          {"version", 1},
                                                          {"source_package_id", "derived-pkg"},
                                                          {"source_version", 1}}}})),
              "引用保护：流转落盘");
    };
    fnSeedFlow("AWAITING_REVIEW");
    const EngineResult resDerived = engine.deleteVersion(kProject, "derived-pkg", 1);
    check(resDerived.m_nStatus == 409 &&
              resDerived.m_jsBody["error"].value("code", "") == "referenced_by_quality_flow" &&
              resDerived.m_jsBody["error"].value("message", "").find(
                  "derived-pkg/0/AWAITING_REVIEW") != std::string::npos,
          "引用保护：被检派生版本删除返回 409（实际 " +
              std::to_string(resDerived.m_nStatus) + " " + resDerived.m_jsBody.dump() + "）");
    const EngineResult resQc = engine.deleteVersion(kProject, "qc-pkg", 1);
    check(resQc.m_nStatus == 409 &&
              resQc.m_jsBody["error"].value("code", "") == "referenced_by_quality_flow",
          "引用保护：质检结果版本删除返回 409");
    const EngineResult resOther = engine.deleteVersion(kProject, "other-pkg", 1);
    check(resOther.m_nStatus == 204, "引用保护：未被引用的其它版本可删除");
    check(engine.deleteVersion("other-project", "other-pkg", 1).m_nStatus == 404,
          "引用保护：跨项目删除仍返回 404");
    // 训练 pin 优先于流转引用。
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            "training/pin/" + encodeSegment("pinned-pkg") +
                                encodeSegment(std::to_string(1)),
                            sp::dumpJson(sp::Json::object())),
          "引用保护：训练 pin 落盘");
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            workflow::key(kProject, "pinned-pkg", 0),
                            sp::dumpJson({{"project_id", kProject},
                                          {"package_id", "pinned-pkg"},
                                          {"episode_index", 0}, {"state", "APPROVED"},
                                          {"round", 1}, {"annotation_version", 1},
                                          {"qc_ref", {{"package_id", "pinned-pkg"},
                                                      {"version", 1}}}})),
          "引用保护：pin 流转落盘");
    const EngineResult resPin = engine.deleteVersion(kProject, "pinned-pkg", 1);
    check(resPin.m_nStatus == 409 &&
              resPin.m_jsBody["error"].value("code", "") == "referenced_by_training_snapshot",
          "引用保护：训练 pin 优先返回 referenced_by_training_snapshot");
    // 流转结束（非活动状态）后版本可删除：证据 Blob 由 GC 按未引用对象回收。
    fnSeedFlow("CLOSED");
    check(engine.deleteVersion(kProject, "qc-pkg", 1).m_nStatus == 204,
          "引用保护：流转结束允许删除质检结果版本");
    check(engine.deleteVersion(kProject, "derived-pkg", 1).m_nStatus == 204,
          "引用保护：流转结束允许删除被检派生版本");
    engine.stop();
}

// 问题分块（契约 v1）：index/parts 的路径、摘要、计数与总大小。
void testChunkedIssues() {
    auto fnIssue = [](const std::string &strReason) {
        return sp::Json{{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", strReason}};
    };
    const std::string strPart1 = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 0},
         {"issues", sp::Json::array({fnIssue("问题0"), fnIssue("问题1")})}});
    const std::string strPart2 = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 1},
         {"issues", sp::Json::array({fnIssue("问题2")})}});
    const sp::Json jsParts = sp::Json::array(
        {{{"path", "qc/issues/0/part-000.json"}, {"sha256", sp::sha256Hex(strPart1)},
          {"size", strPart1.size()}, {"count", 2}},
         {{"path", "qc/issues/0/part-001.json"}, {"sha256", sp::sha256Hex(strPart2)},
          {"size", strPart2.size()}, {"count", 1}}});
    const auto fnIndexFor = [](const sp::Json &jsDeclaredParts, uint64_t u64Count) {
        return sp::dumpJson({{"schema_version", 1}, {"episode_index", 0},
                             {"count", u64Count}, {"parts", jsDeclaredParts}});
    };
    const auto fnRefFor = [](const std::string &strIndexBody, const sp::Json &jsDeclaredParts,
                             uint64_t u64Count) {
        return sp::Json{{"path", "qc/issues/0/index.json"},
                        {"sha256", sp::sha256Hex(strIndexBody)},
                        {"size", strIndexBody.size()}, {"count", u64Count},
                        {"parts", jsDeclaredParts}};
    };
    const auto fnReport = [](const sp::Json &jsRef) {
        return sp::Json{{"issues", sp::Json::array()}, {"issues_ref", jsRef}};
    };
    std::map<std::string, std::pair<std::string, std::string>> mapFiles;
    const std::string strIndex = fnIndexFor(jsParts, 3);
    mapFiles["qc/issues/0/index.json"] = {"blob-issues-index", strIndex};
    mapFiles["qc/issues/0/part-000.json"] = {"blob-issues-0", strPart1};
    mapFiles["qc/issues/0/part-001.json"] = {"blob-issues-1", strPart2};
    const auto fnExpect = [&] {
        return evidencePathExpectation(mapFiles, "0", "config-digest", "extractor_v1");
    };
    const auto fnRead = evidenceMemoryReader(mapFiles);
    const sp::Json jsRef = fnRefFor(strIndex, jsParts, 3);
    const workflow::MmIssuesChunks chunks =
        workflow::loadChunkedIssues(fnReport(jsRef), fnExpect(), fnRead);
    check(chunks.m_bOk, "问题分块：合法 index/parts 通过（" + chunks.m_strError + "）");
    check(chunks.m_jsIssues.size() == 3 &&
              chunks.m_jsIssues[0].value("reason", "") == "问题0" &&
              chunks.m_jsIssues[1].value("reason", "") == "问题1" &&
              chunks.m_jsIssues[2].value("reason", "") == "问题2",
          "问题分块：按分片顺序拼接完整问题");
    check(chunks.m_jsRef.value("path", "") == "qc/issues/0/index.json",
          "问题分块：返回已核验的 issues_ref");

    auto fnReject = [&](const std::string &strWhat,
                        const std::map<std::string, std::pair<std::string, std::string>> &mapCase,
                        const sp::Json &jsReportCase) {
        const workflow::MmIssuesChunks bad = workflow::loadChunkedIssues(
            jsReportCase,
            evidencePathExpectation(mapCase, "0", "config-digest", "extractor_v1"),
            evidenceMemoryReader(mapCase));
        check(!bad.m_bOk && !bad.m_strError.empty(), "问题分块：" + strWhat + " 拒绝");
    };
    // 互斥与缺字段。
    {
        sp::Json jsReport = fnReport(jsRef);
        jsReport["issues"] = sp::Json::array({fnIssue("内联")});
        fnReject("内联 issues 与 issues_ref 同时存在", mapFiles, jsReport);
        jsReport = fnReport(jsRef);
        jsReport.erase("issues");
        fnReject("issues_ref 报告缺少空 issues 数组", mapFiles, jsReport);
        fnReject("缺少 issues_ref", mapFiles, sp::Json{{"issues", sp::Json::array()}});
    }
    // 索引路径/摘要/大小/版本/集号。
    {
        for (const auto &[strWhat, strPath] :
             std::vector<std::pair<std::string, std::string>>{
                 {"index 未登记", "qc/issues/0/missing.json"},
                 {"index 绝对路径", "/etc/passwd"},
                 {"index 上级目录", "qc/issues/../index.json"},
                 {"index URL", "https://host/index.json"}}) {
            sp::Json jsRefCase = jsRef;
            jsRefCase["path"] = strPath;
            fnReject(strWhat, mapFiles, fnReport(jsRefCase));
        }
        sp::Json jsRefCase = jsRef;
        jsRefCase["sha256"] = std::string(64, 'f');
        fnReject("index sha256 不符", mapFiles, fnReport(jsRefCase));
        jsRefCase = jsRef;
        jsRefCase["size"] = jsRef.value("size", 0) + 1;
        fnReject("index size 不符", mapFiles, fnReport(jsRefCase));
        jsRefCase = jsRef;
        jsRefCase["count"] = 4;
        fnReject("ref.count 与索引不符", mapFiles, fnReport(jsRefCase));
        jsRefCase = jsRef;
        jsRefCase["parts"] = sp::Json::array();
        fnReject("ref.parts 与索引数量不一致", mapFiles, fnReport(jsRefCase));
        const std::string strIndexSchema2 = sp::dumpJson(
            {{"schema_version", 2}, {"episode_index", 0}, {"count", 3}, {"parts", jsParts}});
        std::map<std::string, std::pair<std::string, std::string>> mapCase = mapFiles;
        mapCase["qc/issues/0/index.json"] = {"blob-issues-index", strIndexSchema2};
        fnReject("index schema_version 不是 1", mapCase,
                 fnReport(fnRefFor(strIndexSchema2, jsParts, 3)));
        const std::string strIndexEpisode9 = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 9}, {"count", 3}, {"parts", jsParts}});
        mapCase["qc/issues/0/index.json"] = {"blob-issues-index", strIndexEpisode9};
        fnReject("index 集号与目标不符", mapCase,
                 fnReport(fnRefFor(strIndexEpisode9, jsParts, 3)));
    }
    // 分片路径/摘要/计数与总大小。
    {
        const std::string strCross = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 0},
             {"issues", sp::Json::array({fnIssue("问题0"), fnIssue("问题1")})}});
        std::map<std::string, std::pair<std::string, std::string>> mapCase = mapFiles;
        mapCase["qc/other/part-000.json"] = {"blob-issues-cross", strCross};
        sp::Json jsPartsCross = jsParts;
        jsPartsCross[0]["path"] = "qc/other/part-000.json";
        jsPartsCross[0]["sha256"] = sp::sha256Hex(strCross);
        jsPartsCross[0]["size"] = strCross.size();
        const std::string strIndexCross = fnIndexFor(jsPartsCross, 3);
        mapCase["qc/issues/0/index.json"] = {"blob-issues-index", strIndexCross};
        fnReject("part 跨目录", mapCase, fnReport(fnRefFor(strIndexCross, jsPartsCross, 3)));
        // part 声明摘要与清单不符。
        sp::Json jsPartsBadSha = jsParts;
        jsPartsBadSha[1]["sha256"] = std::string(64, 'f');
        const std::string strIndexBadSha = fnIndexFor(jsPartsBadSha, 3);
        mapCase = mapFiles;
        mapCase["qc/issues/0/index.json"] = {"blob-issues-index", strIndexBadSha};
        fnReject("part sha256 不符", mapCase,
                 fnReport(fnRefFor(strIndexBadSha, jsPartsBadSha, 3)));
        // parts 计数之和与索引不符。
        const std::string strIndexBadSum = fnIndexFor(jsParts, 5);
        mapCase = mapFiles;
        mapCase["qc/issues/0/index.json"] = {"blob-issues-index", strIndexBadSum};
        fnReject("parts 计数之和与索引不符", mapCase,
                 fnReport(fnRefFor(strIndexBadSum, jsParts, 5)));
        // 分片正文条数与声明 count 不符。
        const std::string strPartShrunk = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 1},
             {"issues", sp::Json::array()}});
        sp::Json jsPartsShrunk = jsParts;
        jsPartsShrunk[1]["sha256"] = sp::sha256Hex(strPartShrunk);
        jsPartsShrunk[1]["size"] = strPartShrunk.size();
        const std::string strIndexShrunk = fnIndexFor(jsPartsShrunk, 3);
        mapCase = mapFiles;
        mapCase["qc/issues/0/part-001.json"] = {"blob-issues-1", strPartShrunk};
        mapCase["qc/issues/0/index.json"] = {"blob-issues-index", strIndexShrunk};
        fnReject("分片条数与声明 count 不符", mapCase,
                 fnReport(fnRefFor(strIndexShrunk, jsPartsShrunk, 3)));
        // 分片不可读或超过 4MiB。
        const std::string strIndexOk = fnIndexFor(jsParts, 3);
        const sp::Json jsRefOk = fnRefFor(strIndexOk, jsParts, 3);
        const workflow::MmEvidenceBlobReader fnNoRead = [](const std::string &, std::string &) {
            return false;
        };
        const workflow::MmIssuesChunks badRead = workflow::loadChunkedIssues(
            fnReport(jsRefOk), fnExpect(), fnNoRead);
        check(!badRead.m_bOk && badRead.m_strError.find("4MiB") != std::string::npos,
              "问题分块：分片不可读或超过 4MiB 拒绝");
        // 合计超过 16MiB：清单声明大小放大，读取前即拒绝。
        sp::Json jsPartsBig = jsParts;
        jsPartsBig[0]["size"] = 9ULL << 20;
        jsPartsBig[1]["size"] = 9ULL << 20;
        const std::string strIndexBig = fnIndexFor(jsPartsBig, 3);
        std::map<std::string, std::pair<std::string, std::string>> mapBig = mapFiles;
        mapBig["qc/issues/0/index.json"] = {"blob-issues-index", strIndexBig};
        workflow::MmEvidenceExpectation expectBig =
            evidencePathExpectation(mapBig, "0", "config-digest", "extractor_v1");
        for (const char *szPath : {"qc/issues/0/part-000.json", "qc/issues/0/part-001.json"})
            expectBig.m_mapEntries[szPath].m_u64Size = 9ULL << 20;
        const workflow::MmIssuesChunks badTotal = workflow::loadChunkedIssues(
            fnReport(fnRefFor(strIndexBig, jsPartsBig, 3)), expectBig,
            evidenceMemoryReader(mapBig));
        check(!badTotal.m_bOk && badTotal.m_strError.find("16MiB") != std::string::npos,
              "问题分块：合计超过 16MiB 拒绝");
    }
}



// 201 条需处理问题的真实 Leader 链：分片读取 → 冻结事实 → 分页 ID → accepted_limitation。
//
// 全部经公有 `workflowRequest` 进入 Leader 预检：不直接投喂 apply，也不读私有成员。
// 关键点：第 201 条不在流转内联的 200 条里，它的限制依据只能来自 Leader 从报告分片读取后
// 冻结进命令的事实，且审核 ID 必须与分页给出的 ID 同源（同一 issueIdFor）。
void testLeaderChunkedFacts201(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "leader-201");
    fs::remove_all(pathRoot / "issue-limit-recheck");
    fs::remove_all(pathRoot / "review-limit-real");
    DistributedEngine engine(workflowConfig(pathRoot / "leader-201"),
                             manualMetricsComponentsForTest());
    check(engine.start(), "201 真实链路：引擎启动");
    waitEngineLeader(engine, "201 真实链路");
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->putProject(kProject, sp::dumpJson({{"project_id", kProject},
                                                    {"project_name", "workflow"}})),
          "201 真实链路：项目就绪");
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    auto [strUser, strSession] =
        seedAdminAndSession(engine, "chain201-admin", "chain201-admin", i64Now,
                            i64Now + 3600000);
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::kFeature,
                            sp::dumpJson({{"enabled", true},
                                          {"created_at", "2026-05-28T00:00:00Z"}})),
          "201 真实链路：启用质量工作流");
    // 201 条问题写成真实分片：index + 单分片，全部经清单登记为已提交对象。
    auto fnSeedFile = [&](const std::string &strPath, const std::string &strBody) {
        const std::string strSha = sp::sha256Hex(strBody);
        const std::string strBlobId = sp::sha256Hex(strPath + "#" + strSha).substr(0, 32);
        ChunkRecord chunk;
        chunk.m_strChunkId = strSha;
        chunk.m_u64Length = strBody.size();
        chunk.m_strSha256 = strSha;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_u64Generation = 1;
        chunk.m_eState = ChunkState::kCommitted;
        chunk.m_i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
        ObjectRecord object;
        object.m_strObjectId = strBlobId;
        object.m_strTenant = kProject;
        object.m_u64Size = strBody.size();
        object.m_u32ChunkCount = 1;
        object.m_u64Version = 1;
        object.m_strSha256 = strSha;
        object.m_vChunks = {{0, strSha, strBody.size()}};
        object.i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutObject(object));
        const fs::path pathChunk = chunkStoreForTest(engine)->chunkPath(strSha);
        fs::create_directories(pathChunk.parent_path());
        writeFileBytesForTest(pathChunk.string(), strBody);
        return sp::Json{{"path", strPath}, {"blob_id", strBlobId}, {"role", "auxiliary"},
                        {"size", strBody.size()}, {"sha256", strSha}};
    };
    sp::Json jsIssues = sp::Json::array();
    for (int n = 0; n < 201; ++n) {
        // 冻结事实完整性要求 rule/category/hard_reject/acceptable_limitation 同时存在
        // （engine_workflow.cpp:1874-1879），问题正文必须自带这四项。
        jsIssues.push_back({{"rule", "MM-T01"}, {"severity", "P1"},
                            {"reason", "分片问题" + std::to_string(n)},
                            {"stream", "arm/left"}, {"must_handle", true},
                            {"category", "limitation"},
                            {"hard_reject", false},
                            {"acceptable_limitation", true},
                            {"unknown_facts", sp::Json::array({"遮挡是否持续"})}});
    }
    // 分片正文先定稿：index 的 sha 必须绑定最终 part 文本。
    const std::string strPart = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 0},
         {"issues", jsIssues}});
    // index 正文必须在算 sha 前定稿：先拼 parts，再算 index 摘要。
    const std::string strIndexFinal = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"count", 201},
         {"parts", sp::Json::array({{{"path", "qc/issues/0/part-000.json"},
                                     {"sha256", sp::sha256Hex(strPart)},
                                     {"size", strPart.size()}, {"count", 201}}})}});
    const sp::Json jsRefFinal = {{"path", "qc/issues/0/index.json"},
                                 {"sha256", sp::sha256Hex(strIndexFinal)},
                                 {"size", strIndexFinal.size()},
                                 {"count", 201},
                                 {"parts", sp::Json::array(
                                      {{{"path", "qc/issues/0/part-000.json"},
                                        {"sha256", sp::sha256Hex(strPart)},
                                        {"size", strPart.size()}, {"count", 201}}})}};
    const std::string strReport = sp::dumpJson(
        {{"schema_version", 2}, {"episode_index", 0},
         {"decision", "REVIEW"}, {"issues", sp::Json::array()},
         {"issues_ref", jsRefFinal},
         {"configuration", {{"config_digest", "digest-a"}, {"extractor_version", "fx_v1.3"}}},
         {"evidence_index", sp::Json::array()}});
    const std::string strReportSha = sp::sha256Hex(strReport);
    sp::Json vEntries = sp::Json::array();
    vEntries.push_back(fnSeedFile("qc/episodes/000000.json", strReport));
    vEntries.push_back(fnSeedFile("qc/issues/0/index.json", strIndexFinal));
    vEntries.push_back(fnSeedFile("qc/issues/0/part-000.json", strPart));
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta("qc-201", pkgMetaJson(kProject, "qc-201", 1)));
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(
                    "qc-201", 1,
                    sp::dumpJson({{"package_id", "qc-201"}, {"version", 1},
                        {"state", "PUBLISHED"}, {"manifest_digest", strReportSha},
                        {"created_at", "2026-05-28T00:00:00Z"},
                        {"published_at", "2026-05-28T00:00:00Z"},
                        {"manifest", {{"metadata", {{"tags", {{"source_task", "task-201"},
                                                              {"converted_by",
                                                               "lerobot-event-qc@conv_v1"}}}}},
                                      {"entries", vEntries}}}})));
    // 202 条问题的 ID 只在报告摘要定稿后计算：正文不带 issue_id。
    sp::Json jsInline = sp::Json::array();
    sp::Json jsMustIds = sp::Json::array();
    sp::Json jsAllIssues = sp::Json::array();
    for (int n = 0; n < 201; ++n) {
        const std::string strIssueId =
            workflow::issueIdFor(strReportSha, jsIssues[static_cast<size_t>(n)],
                                 static_cast<uint64_t>(n));
        jsMustIds.push_back(strIssueId);
        if (n < 200) {
            sp::Json jsItem = jsIssues[static_cast<size_t>(n)];
            jsItem["issue_id"] = strIssueId;
            jsInline.push_back(jsItem);
        }
    }
    const std::string strPackage = "chain201-package";
    const std::string strLeaseToken = "chain201-lease";
    const sp::Json jsQcRef = {{"package_id", "qc-201"}, {"version", 1},
        {"report_sha256", strReportSha}, {"quality_generation", 1},
        {"quality_report_schema_version", "2"}};
    const sp::Json jsFlow = {{"project_id", kProject}, {"package_id", strPackage},
        {"episode_index", 0}, {"state", "AWAITING_REVIEW"}, {"revision", 5},
        {"round", 1}, {"attempt", 1}, {"generation", 1},
        {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
        {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
        {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
        {"submission_id", "submission-201"}, {"annotation_digest", "ann-201"},
        {"task_id", "task-201"}, {"qc_ref", jsQcRef},
        {"machine_decision", "REVIEW"}, {"issues", sp::Json::array()},
        {"issues_ref", jsRefFinal},
        {"must_handle_issues", jsInline}, {"must_handle_ids", jsMustIds},
        {"issues_truncated", true},
        {"issue_summary", {{"count", 201}, {"must_handle_count", 201},
                           {"by_rule", {{"MM-T01", 201}}},
                           {"id_digest", std::string(64, 'f')}}},
        {"submitted_episode", {{"outcome", "success"},
                               {"events", sp::Json::array()}}}};
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, strPackage, 0),
                            sp::dumpJson(jsFlow)),
          "201 真实链路：流转落盘");
    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = kProject;
    episode.m_strPackageId = strPackage;
    episode.m_u64EpisodeIndex = 0;
    episode.m_u64PublishedVersion = 1;
    episode.m_strLeaseUserId = strUser;
    episode.m_strLeasePurpose = "review";
    episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
    episode.i64LeaseExpiresMs = i64Now + 60000;
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            keyAnnotationEpisode(kProject, strPackage, 0),
                            encodeAnnotationEpisode(episode)),
          "201 真实链路：审核租约");
    // 1) 分页：最后一页含第 201 条，ID 必须与核验侧同源。
    auto fnPage = [&](const std::string &strCursor) {
        sp::Json jsInput{{"package_id", strPackage}, {"episode_index", 0},
                         {"qc_ref", jsQcRef}, {"limit", 200}};
        if (!strCursor.empty()) jsInput["cursor"] = strCursor;
        return engine.workflowRequest(kProject, strUser, strSession, "issues", jsInput,
                                      "issues-201-" + strCursor);
    };
    const EngineResult resPage1 = fnPage("");
    check(resPage1.m_nStatus == 200 &&
              resPage1.m_jsBody.value("total", 0) == 201 &&
              resPage1.m_jsBody.value("items", sp::Json::array()).size() == 200,
          "201 真实链路：首页 200/201（got " + resPage1.m_jsBody.dump() + "）");
    const std::string strNextCursor =
        resPage1.m_jsBody.value("next_cursor", sp::Json()).is_string()
            ? resPage1.m_jsBody.value("next_cursor", std::string())
            : std::string();
    check(!strNextCursor.empty(), "201 真实链路：首页给出下一页游标");
    const EngineResult resPage2 = fnPage(strNextCursor);
    const sp::Json jsPage2Items = resPage2.m_jsBody.value("items", sp::Json::array());
    check(resPage2.m_nStatus == 200 && jsPage2Items.size() == 1 &&
              jsPage2Items[0].value("issue_id", "") == jsMustIds[200].get<std::string>(),
          "201 真实链路：第 201 条的分页 ID 与核验同源（got " +
              resPage2.m_jsBody.dump() + "）");
    // 2) 逐项确认全部 201 条，其中第 201 条走 accepted_limitation。
    sp::Json jsResolutions = sp::Json::array();
    for (int n = 0; n < 201; ++n) {
        const std::string strId = jsMustIds[static_cast<size_t>(n)].get<std::string>();
        if (n == 200) {
            jsResolutions.push_back({{"issue_id", strId}, {"status", "accepted_limitation"},
                                     {"reason", "遮挡持续整段"},
                                     {"window_us", sp::Json::array({uint64_t{0}, uint64_t{100000}})},
                                     {"confirmed_facts", sp::Json::array({"机械臂遮挡"})},
                                     {"unknown_facts", sp::Json::array({"遮挡是否持续"})},
                                     {"training_impact", "none"},
                                     // 可接受限制必须引用质检结果内的证据（engine_workflow.cpp:277-294）：
                                     // 空数组直接拒收，这里引用本包已封存的单集报告证据。
                                     {"evidence", sp::Json::array(
                                          {{{"path", "qc/episodes/000000.json"},
                                            {"sha256", strReportSha},
                                            {"size", strReport.size()}}})}});
            continue;
        }
        jsResolutions.push_back({{"issue_id", strId}, {"status", "verified"},
                                 {"reason", "已核实"}});
    }
    auto fnReview = [&](const sp::Json &jsResolutionsInput, const std::string &strKey) {
        return engine.workflowRequest(
            kProject, strUser, strSession, "review",
            sp::Json{{"package_id", strPackage}, {"episode_index", 0},
                     {"expected_revision", 5}, {"round", 1}, {"generation", 1},
                     {"qc_ref", jsQcRef}, {"lease_token", strLeaseToken},
                     {"decision", "ACCEPT"}, {"reason", "复核通过"},
                     {"issue_resolutions", jsResolutionsInput},
                     {"rule_resolutions", sp::Json::array(
                          {{{"rule", "MM-T01"}, {"status", "verified"},
                            {"reason", "已核实"}}})},
                     {"event_confirmations", sp::Json::array()},
                     // 已提交事件集为空时契约要求显式给出空集依据（workflow.cpp:1438-1442），
                     // 否则审核确认在比对问题事实前就被拒。
                     {"empty_event_basis", "本集未提交事件集，按冻结事实直接确认"}},
            strKey);
    };
    const EngineResult resReview = fnReview(jsResolutions, "review-201-ok");
    check(resReview.m_nStatus == 200,
          "201 真实链路：第 201 条按 Leader 冻结事实通过（got " +
              std::to_string(resReview.m_nStatus) + " " + resReview.m_jsBody.dump() + "）");
    check(resReview.m_jsBody.value("limitations", sp::Json::array()).size() == 1,
          "201 真实链路：限制写入流转");
}

// 5000 上限只作用于合并后的需处理审核项 M，不作用于原始明细数 R。
//
// - R=6000、合并后 P/M 很小：合法报告，服务端核验接收（不是 Worker 单侧合并）。
// - 合并后仍 >5000：整份报告无效，流转 NEEDS_CONFIRMATION + 不可重试标记；
//   新代次 recheck 成功落盘后必须清掉旧标记与旧错误码。
void testIssueLimitTwoCounts(const fs::path &pathRoot) {
    // 1) 合并压缩：6000 条原始明细 → 3000 条合并投影。
    //
    // 前半段验复算与摘要（纯函数），后半段走真实 verifyWorkflowQc：只有服务端核验真的
    // 接收，才能说明 5000 上限作用在合并后的 M 而不是原始明细数 R。
    // 窗口必须真的满足“对内相邻、对间断开”，否则 1 秒规则会把 6000 条并成 1 条：
    //   - 每对基址 pair*2_000_000us，对内两条相距 1000us（≤ 1s，并入同一投影）；
    //   - 同一对占 [base, base+1000] 与 [base+1000, base+2000]，对间最近间距
    //     2_000_000 - 2_000 = 1_998_000us > 1s，必然断开。
    // 这样复算得到 3000 条投影；任何把对间也并起来的实现都会在此处被抓。
    constexpr uint64_t kPairStrideUs = 2'000'000ULL;
    constexpr uint64_t kMemberOffsetUs = 1'000ULL;
    auto fnStart = [&](int nIndex) {
        return static_cast<uint64_t>(nIndex / 2) * kPairStrideUs +
               static_cast<uint64_t>(nIndex % 2) * kMemberOffsetUs;
    };
    auto fnWindow = [&](int nIndex) {
        const uint64_t u64Start = fnStart(nIndex);
        return sp::Json::array({u64Start, u64Start + kMemberOffsetUs});
    };
    sp::Json jsDetails = sp::Json::array();
    for (int n = 0; n < 6000; ++n) {
        jsDetails.push_back({{"rule", "MM-T01"}, {"severity", "P1"},
                             {"reason", "d" + std::to_string(n)},
                             {"stream", "arm/left"}, {"must_handle", true},
                             {"window_us", fnWindow(n)}});
    }
    sp::Json jsMerged = sp::Json::array();
    for (int n = 0; n < 6000; n += 2) {
        sp::Json jsItem = jsDetails[static_cast<size_t>(n)];
        // 合并窗口 = [对内最小起, 对内最大止]；模板与 reason 取排序首成员（n）。
        // 对内 max end = n+1 的 end = base + 1000 + 1000 = base + 2000。
        jsItem["window_us"] =
            sp::Json::array({fnStart(n), fnStart(n + 1) + kMemberOffsetUs});
        jsItem["merged_count"] = 2;
        jsItem["reason"] = jsDetails[static_cast<size_t>(n)]
                               .value("reason", std::string()) + "（共 2 处）";
        jsMerged.push_back(jsItem);
    }
    {
        const sp::Json jsReport = {{"issues_merged", true}, {"issues", jsMerged}};
        const workflow::MmMergedCoverage coverage =
            workflow::validateMergedIssueProjection(jsReport, jsDetails);
        check(coverage.m_strError.empty() && coverage.m_u64MergedMemberCount == 6000 &&
                  coverage.m_u64ProjectionCount == 3000,
              "审核上限：R=6000 可合并为 3000 条审核项（got " + coverage.m_strError + "）");
        const workflow::MmIssueDigest digest = workflow::summarizeMmIssues(jsMerged);
        check(!digest.m_bExceedsReviewLimit && digest.m_u64MustHandleCount == 3000,
              "审核上限：M 取合并后审核项数，不被原始明细数放大（got " +
                  std::to_string(digest.m_u64MustHandleCount) + "）");
    }
    // 1b) 真实服务端核验接收 R=6000 的合并报告（摘要与上限都在 verifyWorkflowQc 内裁决）。
    {
        fs::remove_all(pathRoot / "issue-limit-r6000");
        WorkflowFixture fixtureR(pathRoot / "issue-limit-r6000");
        const auto fnSeedFile = [&](const std::string &strPath, const std::string &strBody) {
            const std::string strSha = sp::sha256Hex(strBody);
            const std::string strBlobId = sp::sha256Hex(strPath + "#" + strSha).substr(0, 32);
            ChunkRecord chunk;
            chunk.m_strChunkId = strSha;
            chunk.m_u64Length = strBody.size();
            chunk.m_strSha256 = strSha;
            chunk.m_vReplicaNodes = {"node-1"};
            chunk.m_u64Generation = 1;
            chunk.m_eState = ChunkState::kCommitted;
            chunk.m_i64CreatedAtMs = kNow;
            (void)applyCommandForTest(fixtureR.m_engine, cmd::encodePutChunk(chunk));
            ObjectRecord object;
            object.m_strObjectId = strBlobId;
            object.m_strTenant = kProject;
            object.m_u64Size = strBody.size();
            object.m_u32ChunkCount = 1;
            object.m_u64Version = 1;
            object.m_strSha256 = strSha;
            object.m_vChunks = {{0, strSha, strBody.size()}};
            object.i64CreatedAtMs = kNow;
            (void)applyCommandForTest(fixtureR.m_engine, cmd::encodePutObject(object));
            const fs::path pathChunk = chunkStoreForTest(fixtureR.m_engine)->chunkPath(strSha);
            fs::create_directories(pathChunk.parent_path());
            writeFileBytesForTest(pathChunk.string(), strBody);
            return sp::Json{{"path", strPath}, {"blob_id", strBlobId}, {"role", "auxiliary"},
                            {"size", strBody.size()}, {"sha256", strSha}};
        };
        // 夹具冻结值：与 schema=2 服务端夹具同一口径，身份/输入/配置/三方版本逐项对齐任务。
        const std::string strSourcePackage = "src-r6000";
        constexpr uint64_t kSourceVersion = 3;
        const std::string strQcPackage = "qc-r6000";
        const std::string strTaskId = "task-r6000";
        const std::string strSubmissionId = "submission-r6000";
        const std::string strAnnotationDigest = "ann-r6000";
        const std::string strConfigId = "config-r6000";
        const std::string strConfigDigest = "digest-r6000";
        const std::string strRuleVersion = "rules_v1";
        const std::string strExtractorVersion = "extractor_v1";
        // 报告 execution 与结果包 converted_by 标签必须同为该版本，完成回报再传同一值。
        const std::string strConverterVersion = "conv_v1";
        const std::string strConvertedBy = "lerobot-event-qc@" + strConverterVersion;
        // 原始明细 20×300：分片目录按集号 6 位定宽（契约 §2），不是流水线序号。
        constexpr int kPartItems = 300;
        constexpr int kPartCount = 20;
        constexpr int kDetailCount = kPartItems * kPartCount;
        std::vector<std::pair<std::string, std::string>> vFiles;
        sp::Json vParts = sp::Json::array();
        for (int nPart = 0; nPart < kPartCount; ++nPart) {
            const int nBegin = nPart * kPartItems;
            const int nCount = std::min(kPartItems, kDetailCount - nBegin);
            sp::Json jsSlice = sp::Json::array();
            for (int n = nBegin; n < nBegin + nCount; ++n)
                jsSlice.push_back(jsDetails[static_cast<size_t>(n)]);
            char szPath[64];
            // 集号目录与索引同形：分片必须落在 issues_ref.path 的目录前缀下（loadChunkedIssues
            // 强校验），否则整份报告在进入上限判定前就被拒收。
            std::snprintf(szPath, sizeof(szPath), "qc/issues/%06d/part-%03d.json", 0, nPart);
            const std::string strPath = szPath;
            // 分片正文按 Worker `_part_body` 形状：schema/episode_index/part_index/issues。
            const std::string strBody = sp::dumpJson(
                {{"schema_version", 1}, {"episode_index", 0}, {"part_index", nPart},
                 {"issues", jsSlice}});
            vFiles.emplace_back(strPath, strBody);
            vParts.push_back({{"path", strPath}, {"sha256", sp::sha256Hex(strBody)},
                              {"size", strBody.size()}, {"count", nCount}});
        }
        const std::string strIndexPath = "qc/issues/000000/index.json";
        const std::string strIndex = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"count", kDetailCount},
             {"parts", vParts}, {"issues_merged", true}});
        const sp::Json jsRef = {{"path", strIndexPath},
                                {"sha256", sp::sha256Hex(strIndex)},
                                {"size", strIndex.size()}, {"count", kDetailCount},
                                {"parts", vParts}, {"issues_merged", true}};
        sp::Json jsReport = mmReportFixture();
        jsReport["identity"] = {{"project_id", kProject}, {"package_id", strSourcePackage},
                                {"episode_index", 0}, {"submission_id", strSubmissionId},
                                {"round", 1}, {"generation", 1}, {"attempt", 1},
                                {"task_id", strTaskId}};
        jsReport["inputs"] = {{"raw", {{"version", kSourceVersion}, {"digest", "raw-digest"}}},
                              {"derived", {{"version", kSourceVersion},
                                           {"digest", "derived-digest"}}},
                              {"annotation", {{"version", 1},
                                              {"digest", strAnnotationDigest}}}};
        jsReport["configuration"]["config_id"] = strConfigId;
        jsReport["configuration"]["config_digest"] = strConfigDigest;
        jsReport["configuration"]["qc_rule_version"] = strRuleVersion;
        jsReport["configuration"]["extractor_version"] = strExtractorVersion;
        jsReport["execution"]["converter_version"] = strConverterVersion;
        jsReport["decision"] = "REVIEW";
        jsReport["issues"] = jsMerged;
        jsReport["issues_merged"] = true;
        jsReport["issues_ref"] = jsRef;
        const std::string strReport = sp::dumpJson(jsReport);
        sp::Json vEntries = sp::Json::array();
        vEntries.push_back(fnSeedFile("qc/episodes/000000.json", strReport));
        // 首读即 `qc/index.json`：索引源必须与任务源一致且摘要等于源版本 manifest_digest。
        vEntries.push_back(fnSeedFile(
            "qc/index.json",
            sp::dumpJson({{"schema_version", 2},
                          {"source", {{"package_id", strSourcePackage},
                                      {"version", kSourceVersion},
                                      {"manifest_digest", "digest-src"}}},
                          {"episodes", sp::Json::array(
                               {{{"episode_index", 0},
                                 {"annotation_digest", strAnnotationDigest},
                                 {"decision", "REVIEW"}}})}})));
        vEntries.push_back(fnSeedFile(strIndexPath, strIndex));
        for (const auto &[strPath, strBody] : vFiles)
            vEntries.push_back(fnSeedFile(strPath, strBody));
        (void)applyCommandForTest(
            fixtureR.m_engine,
            cmd::encodePutPackageMeta(strSourcePackage,
                                      pkgMetaJson(kProject, strSourcePackage, kSourceVersion)));
        (void)applyCommandForTest(
            fixtureR.m_engine,
            cmd::encodePutPackageVersion(
                strSourcePackage, kSourceVersion,
                sp::dumpJson({{"package_id", strSourcePackage}, {"version", kSourceVersion},
                              {"state", "PUBLISHED"}, {"manifest_digest", "digest-src"},
                              {"created_at", "2026-05-28T00:00:00Z"},
                              {"published_at", "2026-05-28T00:00:00Z"},
                              {"manifest", {{"metadata", sp::Json::object()},
                                            {"entries", sp::Json::array()}}}})));
        (void)applyCommandForTest(
            fixtureR.m_engine,
            cmd::encodePutPackageMeta(strQcPackage, pkgMetaJson(kProject, strQcPackage, 1)));
        (void)applyCommandForTest(
            fixtureR.m_engine,
            cmd::encodePutPackageVersion(
                strQcPackage, 1,
                sp::dumpJson({{"package_id", strQcPackage}, {"version", 1},
                    {"state", "PUBLISHED"}, {"manifest_digest", sp::sha256Hex(strReport)},
                    {"source", {{"package_id", strSourcePackage}, {"version", kSourceVersion},
                                {"manifest_digest", "digest-src"}}},
                    {"created_at", "2026-05-28T00:00:00Z"},
                    {"published_at", "2026-05-28T00:00:00Z"},
                    {"manifest", {{"metadata", {{"tags", {{"source_task", strTaskId},
                                                          {"converted_by", strConvertedBy}}}}},
                                  {"entries", vEntries}}}})));
        const sp::Json jsTaskR = {
            {"task_id", strTaskId}, {"project_id", kProject}, {"state", "RUNNING"},
            {"source_package_id", strSourcePackage}, {"source_version", kSourceVersion},
            {"converter", "lerobot-event-qc"},
            {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                            {"workflow_round", uint64_t{1}},
                            {"annotation_digest", strAnnotationDigest},
                            {"derived_version", kSourceVersion},
                            {"derived_digest", "derived-digest"},
                            {"quality_config_id", strConfigId},
                            {"quality_config_digest", strConfigDigest},
                            {"submission_id", strSubmissionId}}},
            {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
            {"quality_config_id", strConfigId},
            {"quality_config_digest", strConfigDigest},
            {"quality_report_schema_version", "2"},
            {"quality_generation", 1}, {"quality_attempt", 1},
            {"required_capabilities",
             {{"qc_rule_versions", sp::Json::array({strRuleVersion})},
              {"extractor_versions", sp::Json::array({strExtractorVersion})}}}};
        bool bAccepted = false;
        std::string strReject;
        try {
            const sp::Json jsResult = verifyWorkflowQcForTest(
                fixtureR.m_engine, jsTaskR, strQcPackage, 1, strConverterVersion);
            // 顶层只回 decision/issues/issue_summary/must_handle_ids/issues_truncated/
            // issues_ref/qc_ref（engine_workflow.cpp:611-618）：摘要与流转摘要必须各出现一次。
            const sp::Json jsTopSummary = jsResult.value("issue_summary", sp::Json::object());
            const sp::Json jsQcRef = jsResult.value("qc_ref", sp::Json::object());
            const sp::Json jsQcSummary = jsQcRef.value("issue_summary", sp::Json::object());
            // 审核项 P=3000：摘要按合并后条目计数，不按原始明细 6000。
            bAccepted = jsTopSummary.value("count", 0) == 3000 &&
                        jsQcSummary.value("count", 0) == 3000 &&
                        jsQcRef.value("package_id", std::string()) == strQcPackage &&
                        jsQcRef.value("version", uint64_t{0}) == 1 &&
                        jsQcRef.value("source_package_id", std::string()) == strSourcePackage &&
                        jsQcRef.value("source_version", uint64_t{0}) == kSourceVersion &&
                        jsQcRef.value("task_id", std::string()) == strTaskId &&
                        jsQcRef.value("annotation_digest", std::string()) == strAnnotationDigest &&
                        jsQcRef.value("report_sha256", std::string()) == sp::sha256Hex(strReport) &&
                        jsQcRef.value("issues_ref", sp::Json::object())
                                .value("count", uint64_t{0}) == 6000;
        } catch (const std::exception &errorAccept) {
            strReject = errorAccept.what();
        }
        check(bAccepted,
              "审核上限：R=6000 的合并报告被服务端核验接收且 qc_ref 真带摘要（got " + strReject +
                  "）");
    }
    // 2) 合并后仍超 5000：不可重试 → 新代次 recheck 成功后清理旧失败事实。
    fs::remove_all(pathRoot / "issue-limit-recheck");
    WorkflowFixture fixture(pathRoot / "issue-limit-recheck");
    const std::string strPackage = "limit-recheck-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    const std::string strTaskId = "task-limit-recheck";
    fixture.put(strFlowKey,
        {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
         {"state", "NEEDS_CONFIRMATION"}, {"revision", 6}, {"round", 1}, {"attempt", 1},
         {"generation", 1}, {"task_id", strTaskId},
         {"error_code", "quality_issues_exceed_review_limit"},
         {"error", "需人工处理的问题超过审核上限"},
         {"quality_issue_set_not_retryable", true},
         {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
         {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
         {"quality_report_schema_version", "2"},
         {"submission_id", "submission-limit"}});
    fixture.put(keyConversion(strTaskId),
        {{"task_id", strTaskId}, {"project_id", kProject},
         {"source_package_id", strPackage}, {"state", "FAILED"},
         {"error_code", "quality_issues_exceed_review_limit"},
         {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                         {"workflow_round", uint64_t{1}}}}});
    // 2a) 新代次成功落盘：清掉旧 error/error_code/不可重试标记。
    {
        sp::Json jsTask = workflow::read(*fixture.m_pMeta, keyConversion(strTaskId));
        jsTask["state"] = "SUCCEEDED";
        jsTask["quality_result"] = {{"decision", "REVIEW"},
                                    {"qc_ref", {{"package_id", "qc-x"}, {"version", 1}}},
                                    {"issue_summary", {{"count", 1}, {"must_handle_count", 1},
                                                       {"by_rule", {{"MM-T01", 1}}},
                                                       {"id_digest", std::string(64, 'a')}}},
                                    {"issues", sp::Json::array()},
                                    {"must_handle_ids", sp::Json::array({"i-1"})}};
        std::vector<MetaState::RawWrite> vWrites;
        (void)workflow::appendTaskState(*fixture.m_pMeta, jsTask, vWrites,
                                        /*bClearStaleFailure=*/true);
        check(fixture.m_pMeta->applyBatch(vWrites), "审核上限：新代次成功落盘");
        const sp::Json jsFlowAfter = workflow::read(*fixture.m_pMeta, strFlowKey);
        check(jsFlowAfter.value("state", "") == "AWAITING_REVIEW" &&
                  !jsFlowAfter.contains("error") && !jsFlowAfter.contains("error_code") &&
                  !jsFlowAfter.value("quality_issue_set_not_retryable", false),
              "审核上限：新代次成功清掉旧失败事实（got " + jsFlowAfter.dump() + "）");
    }
    // 2b) 旧命令（不请求清理）重放同样的成功结果：记录必须与当初一致，不清旧事实。
    {
        fixture.put(strFlowKey,
            {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
             {"state", "NEEDS_CONFIRMATION"}, {"revision", 6}, {"round", 1},
             {"attempt", 1}, {"generation", 1}, {"task_id", strTaskId},
             {"error_code", "quality_issues_exceed_review_limit"},
             {"error", "需人工处理的问题超过审核上限"},
             {"quality_issue_set_not_retryable", true},
             {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
             {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
             {"quality_report_schema_version", "2"},
             {"submission_id", "submission-limit"}});
        sp::Json jsTask = workflow::read(*fixture.m_pMeta, keyConversion(strTaskId));
        jsTask["state"] = "SUCCEEDED";
        jsTask["quality_result"] = {{"decision", "REVIEW"},
                                    {"qc_ref", {{"package_id", "qc-x"}, {"version", 1}}},
                                    {"issue_summary", {{"count", 1}, {"must_handle_count", 1},
                                                       {"by_rule", {{"MM-T01", 1}}},
                                                       {"id_digest", std::string(64, 'a')}}},
                                    {"issues", sp::Json::array()},
                                    {"must_handle_ids", sp::Json::array({"i-1"})}};
        std::vector<MetaState::RawWrite> vWrites;
        (void)workflow::appendTaskState(*fixture.m_pMeta, jsTask, vWrites,
                                        /*bClearStaleFailure=*/false);
        check(fixture.m_pMeta->applyBatch(vWrites), "审核上限：旧命令重放落盘");
        const sp::Json jsFlowOld = workflow::read(*fixture.m_pMeta, strFlowKey);
        check(jsFlowOld.value("error_code", "") == "quality_issues_exceed_review_limit" &&
                  jsFlowOld.value("quality_issue_set_not_retryable", false),
              "审核上限：旧命令重放不改写历史记录（got " + jsFlowOld.dump() + "）");
    }
    // 2c) 旧解释版本（v1）recheck：保留原记录形状，不清旧失败事实。
    {
        fixture.put(strFlowKey,
            {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
             {"state", "NEEDS_CONFIRMATION"}, {"revision", 8}, {"round", 1},
             {"attempt", 1}, {"generation", 1}, {"task_id", strTaskId},
             {"error_code", "quality_issues_exceed_review_limit"},
             {"error", "需人工处理的问题超过审核上限"},
             {"quality_issue_set_not_retryable", true},
             {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
             {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
             {"quality_report_schema_version", "2"},
             {"submission_id", "submission-limit"}});
        // 原检查任务必须已终态，否则 recheck 在预检处就被拒（与解释版本无关）。
        fixture.put(keyConversion(strTaskId),
            {{"task_id", strTaskId}, {"project_id", kProject},
             {"source_package_id", strPackage}, {"state", "FAILED"},
             {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                             {"workflow_round", uint64_t{1}}}}});
        sp::Json jsCmd = fixture.commandNew(
            "recheck", "recheck-v1",
            sp::Json{{"package_id", strPackage}, {"episode_index", 0},
                     {"expected_revision", 8}, {"round", 1}, {"reason", "复检"}});
        jsCmd.erase("quality_interpretation_version");  // 旧日志：无解释版本字段
        (void)fixture.apply(jsCmd);
        const sp::Json jsFlowV1Recheck = workflow::read(*fixture.m_pMeta, strFlowKey);
        // 旧命令要么被既有规则拒绝、要么按旧形状落盘；两种都必须保留旧字段。
        check(jsFlowV1Recheck.value("quality_issue_set_not_retryable", false) &&
                  jsFlowV1Recheck.value("error_code", "") ==
                      "quality_issues_exceed_review_limit",
              "审核上限：旧解释版本 recheck 不清旧失败事实（got " +
                  jsFlowV1Recheck.dump() + "）");
    }
    // 3) 不可重试时对外动作里不得出现 retry/restore。
    {
        fixture.put(strFlowKey,
            {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
             {"state", "NEEDS_CONFIRMATION"}, {"revision", 7}, {"round", 1},
             {"attempt", 1}, {"task_id", strTaskId},
             {"quality_issue_set_not_retryable", true}});
        fixture.put(workflow::key(kProject, strPackage, 1),
            {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 1},
             {"state", "NEEDS_CONFIRMATION"}, {"revision", 1}, {"round", 1},
             {"attempt", 1}, {"task_id", strTaskId}});
        const sp::Json jsNonRetry = fixture.apply(
            fixture.commandNew("get", "get-limit", sp::Json{{"package_id", strPackage},
                                                            {"episode_index", 0}}));
        const sp::Json jsActions = jsNonRetry.value("actions", sp::Json::array());
        bool bHasRetry = false;
        for (const sp::Json &jsAction : jsActions)
            if (jsAction.is_string() &&
                (jsAction.get<std::string>() == "retry" ||
                 jsAction.get<std::string>() == "restore"))
                bHasRetry = true;
        check(!bHasRetry, "审核上限：不可重试流转不暴露 retry/restore（got " +
                              jsActions.dump() + "）");
    }
}

// >5000 不可合并的真实链路：sealed QC 产物 → 真实 completeConversion → NEEDS_CONFIRMATION
// → get 动作拒绝 → retry/restore 409 → recheck 换代 → 新结果与新失败都能再 retry。
//
// 全流程走生产入口：报告由 verifyWorkflowQc 自己核验并抛 QcReviewLimitError，
// 不走 appendTaskState 手工喂入，避免“手调状态机冒充生产链”。
void testReviewLimitRealChain(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "review-limit-real");
    DistributedEngine engine(workflowConfig(pathRoot / "review-limit-real"),
                             manualMetricsComponentsForTest());
    check(engine.start(), "超限真实链路：引擎启动");
    waitEngineLeader(engine, "超限真实链路");
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->putProject(kProject, sp::dumpJson({{"project_id", kProject},
                                                    {"project_name", "workflow"}})),
          "超限真实链路：项目就绪");
    // 写操作（retry/restore/recheck）在 engine_workflow.cpp:1148 处被 workflow::enabled 门控；
    // 读路径（get）不受门控。夹具必须显式启用标注质检流程，否则链路在第 3 步前就 409。
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::kFeature,
                            sp::dumpJson({{"enabled", true}})),
          "超限真实链路：启用标注质检流程");
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    auto [strUser, strSession] =
        seedAdminAndSession(engine, "limit-real-admin", "limit-real-admin", i64Now,
                            i64Now + 3600000);
    seedPublishedPackage(engine, kProject, "limit-src", "dev", "task");
    // 被封存的 QC 产物：5001 条需处理问题、窗口互不相邻（无法再合并）。
    auto fnSeedFile = [&](const std::string &strPath, const std::string &strBody) {
        const std::string strSha = sp::sha256Hex(strBody);
        const std::string strBlobId = sp::sha256Hex(strPath + "#" + strSha).substr(0, 32);
        ChunkRecord chunk;
        chunk.m_strChunkId = strSha;
        chunk.m_u64Length = strBody.size();
        chunk.m_strSha256 = strSha;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_u64Generation = 1;
        chunk.m_eState = ChunkState::kCommitted;
        chunk.m_i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
        ObjectRecord object;
        object.m_strObjectId = strBlobId;
        object.m_strTenant = kProject;
        object.m_u64Size = strBody.size();
        object.m_u32ChunkCount = 1;
        object.m_u64Version = 1;
        object.m_strSha256 = strSha;
        object.m_vChunks = {{0, strSha, strBody.size()}};
        object.i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutObject(object));
        const fs::path pathChunk = chunkStoreForTest(engine)->chunkPath(strSha);
        fs::create_directories(pathChunk.parent_path());
        writeFileBytesForTest(pathChunk.string(), strBody);
        return sp::Json{{"path", strPath}, {"blob_id", strBlobId}, {"role", "auxiliary"},
                        {"size", strBody.size()}, {"sha256", strSha}};
    };
    // 5001 条、间隔 10 秒：任何相邻窗口都超出 1 秒合并阈值，即使按合并规则也不可归并，
    // 审核项数仍是 5001（本报告不声明 issues_merged，服务端直接按 5001 条计数）。
    // 必须带 stream：schema=2 报告要求结构化定位字段，缺了会在"问题格式非法"处被拒。
    sp::Json jsIssues = sp::Json::array();
    for (int n = 0; n < 5001; ++n) {
        const uint64_t u64Start = static_cast<uint64_t>(n) * 10'000'000ULL;
        jsIssues.push_back({{"rule", "MM-T01"}, {"severity", "P1"},
                            {"reason", "超限问题" + std::to_string(n)},
                            {"stream", "arm/left"}, {"must_handle", true},
                            {"window_us", sp::Json::array({u64Start, u64Start + 1000ULL})}});
    }
    // 按契约 §3 的分片形状生成：目录按集号 6 位定宽、每片 ≤300 条、索引与分片同目录
    // （loadChunkedIssues 强校验 path 前缀）；20 片 × 300 = 6000 ≥ 5001。
    constexpr int kPartItems = 300;
    constexpr int kDetailCount = 5001;
    sp::Json vParts = sp::Json::array();
    std::vector<std::pair<std::string, std::string>> vIssueFiles;
    for (int nPart = 0; nPart * kPartItems < kDetailCount; ++nPart) {
        const int nBegin = nPart * kPartItems;
        const int nCount = std::min(kPartItems, kDetailCount - nBegin);
        sp::Json jsSlice = sp::Json::array();
        for (int n = nBegin; n < nBegin + nCount; ++n)
            jsSlice.push_back(jsIssues[static_cast<size_t>(n)]);
        char szPath[64];
        std::snprintf(szPath, sizeof(szPath), "qc/issues/%06d/part-%03d.json", 0, nPart);
        const std::string strPath = szPath;
        const std::string strBody = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"part_index", nPart},
             {"issues", jsSlice}});
        vIssueFiles.emplace_back(strPath, strBody);
        vParts.push_back({{"path", strPath}, {"sha256", sp::sha256Hex(strBody)},
                          {"size", strBody.size()}, {"count", nCount}});
    }
    const std::string strIndexPath = "qc/issues/000000/index.json";
    const std::string strIndex = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"count", kDetailCount},
         {"parts", vParts}});
    const sp::Json jsRef = {{"path", strIndexPath},
                            {"sha256", sp::sha256Hex(strIndex)},
                            {"size", strIndex.size()}, {"count", kDetailCount},
                            {"parts", vParts}};
    // report 由 mmReportFixture 派生：identity/inputs/configuration/coverage/evidence_index
    // 等 schema=2 必需项一次性齐全，只按本夹具的冻结值逐项对齐，避免手工拼出半形态报告
    // 在校验早期就被拒（那样就到不了审核上限判定）。
    const std::string strReportTaskId = "task-limit-real";
    const std::string strReportSubmissionId = "submission-limit";
    const std::string strReportAnnotationDigest = "ann-limit";
    const std::string strReportConfigId = "config-a";
    const std::string strReportRuleVersion = "rules_v1";
    const std::string strReportExtractorVersion = "fx_v1.3";
    sp::Json jsReport = mmReportFixture();
    jsReport["identity"] = {{"project_id", kProject}, {"package_id", "limit-src"},
                            {"episode_index", 0}, {"submission_id", strReportSubmissionId},
                            {"round", 1}, {"generation", 1}, {"attempt", 1},
                            {"task_id", strReportTaskId}};
    jsReport["inputs"] = {{"raw", {{"version", 1}, {"digest", "raw-digest"}}},
                          {"derived", {{"version", 1}, {"digest", "derived-digest"}}},
                          {"annotation", {{"version", 1},
                                          {"digest", strReportAnnotationDigest}}}};
    jsReport["configuration"]["config_id"] = strReportConfigId;
    jsReport["configuration"]["config_digest"] = "digest-a";
    jsReport["configuration"]["qc_rule_version"] = strReportRuleVersion;
    jsReport["configuration"]["extractor_version"] = strReportExtractorVersion;
    jsReport["execution"]["converter_version"] = "conv_v1";
    jsReport["decision"] = "REVIEW";
    // 非合并报告：issues 必须留空数组——未标 issues_merged 时非空内联会被判
    // "issues_ref 与内联 issues 互斥"（workflow.cpp:1596-1599）而整份拒收。
    // 审核依据由服务端从分片拼接而来（engine_workflow.cpp:454-455），M 按拼接后的
    // 5001 条计算，不涉及任何合并投影。
    jsReport["issues"] = sp::Json::array();
    jsReport["issues_ref"] = jsRef;
    const std::string strReport = sp::dumpJson(jsReport);
    // verifyWorkflowQc 先读包内 qc/index.json 再读单集报告（engine_workflow.cpp:394-395）；
    // 缺少索引会在进入问题集核验前就抛“检查产物缺少报告文件”。索引与报告版本必须配对
    // （validateQcSchemaPair），这里同为 schema=2。
    // 索引来源摘要必须等于**实际种入**的源版本 manifest_digest（engine_workflow.cpp:474-475
    // 逐字比对，不符先抛"报告来源版本摘要不符"，根本走不到审核上限判定）。源包由
    // seedPublishedPackage 经由 publishedVersionJson 种入，摘要固定为 "digest-" + 包名。
    // 不手抄摘要：直接读种入后的真实源版本 manifest_digest，避免夹具与种入值漂移。
    const auto optLimitSource =
        pMeta->getPackageVersion("limit-src", 1);
    const std::string strLimitSourceDigest =
        optLimitSource.has_value()
            ? sp::parseJsonStrict(*optLimitSource, "limit source").value("manifest_digest", "")
            : std::string();
    check(!strLimitSourceDigest.empty(), "超限真实链路：读到源版本 manifest_digest");
    const std::string strQcIndex = sp::dumpJson(
        {{"schema_version", 2}, {"episode_index", 0},
         {"source", {{"package_id", "limit-src"}, {"version", 1},
                     {"manifest_digest", strLimitSourceDigest}}},
         {"episodes", sp::Json::array({{{"episode_index", 0},
                                        {"annotation_digest", "ann-limit"},
                                        {"decision", "REVIEW"}}})}});
    sp::Json vEntries = sp::Json::array();
    vEntries.push_back(fnSeedFile("qc/index.json", strQcIndex));
    vEntries.push_back(fnSeedFile("qc/episodes/000000.json", strReport));
    vEntries.push_back(fnSeedFile(strIndexPath, strIndex));
    for (const auto &[strPartPath, strPartBody] : vIssueFiles)
        vEntries.push_back(fnSeedFile(strPartPath, strPartBody));
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta("qc-limit", pkgMetaJson(kProject, "qc-limit", 1)));
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(
                    "qc-limit", 1,
                    sp::dumpJson({{"package_id", "qc-limit"}, {"version", 1},
                        {"state", "PUBLISHED"}, {"manifest_digest", sp::sha256Hex(strReport)},
                        // 结果包的 source 必须逐字等于任务冻结的源（engine_workflow.cpp:376），
                        // 摘要取同一份真实源版本值，不能自造。
                        {"source", {{"package_id", "limit-src"}, {"version", 1},
                                    {"manifest_digest", strLimitSourceDigest}}},
                        {"created_at", "2026-05-28T00:00:00Z"},
                        {"published_at", "2026-05-28T00:00:00Z"},
                        {"manifest", {{"metadata", {{"tags", {{"source_task", "task-limit-real"},
                                                              {"converted_by",
                                                               "lerobot-event-qc@conv_v1"}}}}},
                                      {"entries", vEntries}}}})));
    // 真实质检任务：completeConversion 会调用 verifyWorkflowQc 并命中审核上限。
    // 流转按任务的 source_package_id 定位（workflow.cpp:340 用 source_package_id 组键），
    // 不是结果包：夹具的流转行、get/recheck 入参都必须用同一个包名，否则 completeConversion
    // 会写到另一个键上，流转永远停在 QC_RUNNING。
    const std::string strPackage = "limit-src";
    (void)applyCommandForTest(
        engine,
        cmd::encodePutConversion(
            "task-limit-real",
            // attempts 显式写 0：生产领取会把 attempts 从 0 写成 1（engine_package.cpp:1284），
            // 缺省后夹具与真实历史形状分叉，recheck 新任务的 attempts 断言也就不再可比。
            sp::dumpJson({{"task_id", "task-limit-real"}, {"project_id", kProject},
                          {"state", "RUNNING"}, {"worker_id", "worker-limit"},
                          {"attempts", 0},
                          {"source_package_id", "limit-src"}, {"source_version", 1},
                          {"converter", "lerobot-event-qc"},
                          {"quality_generation", 1}, {"quality_attempt", 1},
                          {"quality_config_id", "config-a"},
                          {"quality_config_digest", "digest-a"},
                          {"quality_report_schema_version", "2"},
                          // 生产冻结形状（workflow.cpp:304-315）。取值与本夹具报告逐项一致：
                          // schema="2"、规则 "rules_v1"、提取器 "fx_v1.3"，任务未冻结
                          // config_contract_version → "0"。
                          {"required_capabilities",
                           {{"converter", "lerobot-event-qc"},
                            {"modes",
                             sp::Json::array({workflow::kQualityModeAnnotatedMultimodalV1})},
                            {"report_schema_versions", sp::Json::array({"2"})},
                            {"qc_rule_versions", sp::Json::array({"rules_v1"})},
                            {"extractor_versions", sp::Json::array({"fx_v1.3"})},
                            {"config_contract_versions", sp::Json::array({"0"})}}},
                          {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                                          {"workflow_round", uint64_t{1}},
                                          {"annotation_digest", "ann-limit"},
                                          {"submission_id", "submission-limit"}}}})));
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, strPackage, 0),
                            sp::dumpJson({{"project_id", kProject},
                                          {"package_id", strPackage}, {"episode_index", 0},
                                          {"state", "QC_RUNNING"}, {"revision", 1},
                                          {"round", 1}, {"attempt", 1}, {"generation", 1},
                                          {"task_id", "task-limit-real"},
                                          {"quality_mode",
                                           workflow::kQualityModeAnnotatedMultimodalV1},
                                          {"quality_config_id", "config-a"},
                                          {"quality_config_digest", "digest-a"},
                                          {"quality_report_schema_version", "2"},
                                          {"submission_id", "submission-limit"}})),
          "超限真实链路：流转落盘");
    // 1) 真实完成回报：报告核验命中 5001 > 5000，任务 FAILED + 专用错误码。
    const EngineResult resComplete = engine.completeConversion(
        kProject, "task-limit-real", "worker-limit", "qc-limit", 1, "conv_v1");
    // 审核上限是业务结论而非 HTTP 错误：接口按层返回 200，但任务必须落 FAILED 并带精确
    // error_code；这里只断言接口契约，不把 200 当作“结算成功”。
    check(resComplete.m_nStatus == 200,
          "超限真实链路：接口按层返回 200（got " +
              std::to_string(resComplete.m_nStatus) + "）");
    {
        const auto optDone = pMeta->getConversion("task-limit-real");
        const sp::Json jsDone = optDone.has_value() ? sp::parseJsonStrict(*optDone, "done")
                                                    : sp::Json::object();
        check(jsDone.value("state", std::string()) == "FAILED",
              "超限真实链路：任务落 FAILED（got " + jsDone.dump().substr(0, 300) + "）");
        check(jsDone.value("error_code", std::string()) == "quality_issues_exceed_review_limit",
              "超限真实链路：任务带精确 error_code（got " + jsDone.dump().substr(0, 300) + "）");
    }
    const sp::Json jsFlow = workflow::read(*pMeta, workflow::key(kProject, strPackage, 0));
    check(jsFlow.value("state", "") == "NEEDS_CONFIRMATION" &&
              jsFlow.value("error_code", "") == "quality_issues_exceed_review_limit" &&
              jsFlow.value("quality_issue_set_not_retryable", false),
          "超限真实链路：进入待人工确认并标记不可重试（got " + jsFlow.dump() + "）");
    // 2) get 的动作列表不得出现 retry/restore。
    auto fnGet = [&] {
        return engine.workflowRequest(kProject, strUser, strSession, "get",
                                      sp::Json{{"package_id", strPackage},
                                               {"episode_index", 0}},
                                      "get-limit-real-" + std::to_string(i64Now));
    };
    const EngineResult resGet = fnGet();
    if (resGet.m_nStatus != 200 || !resGet.m_jsBody.is_object()) {
        check(false, "超限真实链路：get 未返回有效流转（got " + resGet.m_jsBody.dump() + "）");
        return;
    }
    const sp::Json jsActions = resGet.m_jsBody.value("actions", sp::Json::array());
    bool bHasRetryAction = false;
    for (const sp::Json &jsAction : jsActions)
        if (jsAction.is_string() && (jsAction.get<std::string>() == "retry" ||
                                     jsAction.get<std::string>() == "restore"))
            bHasRetryAction = true;
    check(!bHasRetryAction, "超限真实链路：动作列表不含 retry/restore（got " +
                                jsActions.dump() + "）");
    // 3) retry 与 restore 都返回 409 quality_issue_set_not_retryable。
    // expected_revision 必须取**当前流转修订号**：写死 1 时，一旦修订号变化，CAS 会先以
    // workflow_conflict 挡住，断言也随之偏离——那条 409 证明不了“问题集不可重试”。
    const EngineResult resRetry = engine.workflowRequest(
        kProject, strUser, strSession, "retry",
        sp::Json{{"package_id", strPackage}, {"episode_index", 0},
                 {"expected_revision", jsFlow.value("revision", 0)}, {"round", 1},
                 {"reason", "重试"}},
        "retry-limit-real");
    check(resRetry.m_nStatus == 409 &&
              resRetry.m_jsBody.value("error", sp::Json::object()).value("code", "") ==
                  "quality_issue_set_not_retryable",
          "超限真实链路：retry 返回 409 不可重试（got " +
              std::to_string(resRetry.m_nStatus) + " " + resRetry.m_jsBody.dump() + "）");
    const EngineResult resRestore = engine.workflowRequest(
        kProject, strUser, strSession, "restore",
        sp::Json{{"package_id", strPackage}, {"episode_index", 0},
                 {"expected_revision", jsFlow.value("revision", 0)}, {"round", 1},
                 {"reason", "恢复"}},
        "restore-limit-real");
    check(resRestore.m_nStatus == 409 &&
              resRestore.m_jsBody.value("error", sp::Json::object()).value("code", "") ==
                  "quality_issue_set_not_retryable",
          "超限真实链路：restore 同样 409（got " + resRestore.m_jsBody.dump() + "）");
    // 4) recheck 换代：新代次成功落盘后旧失败事实被清掉，retry 重新可用。
    const sp::Json jsFlowNow = workflow::read(*pMeta, workflow::key(kProject, strPackage, 0));
    // 该流转没有 qc_ref：请求里不能带 null（validWorkflowInput 拒绝存在的非对象 qc_ref），
    // 只有流转确实带对象 qc_ref 时才把它带上。
    sp::Json jsRecheckInput = {{"package_id", strPackage}, {"episode_index", 0},
                               {"expected_revision", jsFlowNow.value("revision", 0)},
                               {"round", 1}, {"reason", "换配置复检"}};
    const sp::Json jsFlowQcRef = jsFlowNow.value("qc_ref", sp::Json());
    if (jsFlowQcRef.is_object()) {
        jsRecheckInput["qc_ref"] = jsFlowQcRef;
    }
    const EngineResult resRecheck = engine.workflowRequest(
        kProject, strUser, strSession, "recheck", jsRecheckInput, "recheck-limit-real");
    check(resRecheck.m_nStatus == 200 && resRecheck.m_jsBody.is_object(),
          "超限真实链路：recheck 创建新代次（got " +
              std::to_string(resRecheck.m_nStatus) + " " + resRecheck.m_jsBody.dump() + "）");
    if (resRecheck.m_nStatus != 200 || !resRecheck.m_jsBody.is_object()) return;
    const sp::Json jsFlowRecheck =
        workflow::read(*pMeta, workflow::key(kProject, strPackage, 0));
    check(jsFlowRecheck.value("state", "") == "QC_QUEUED" &&
              jsFlowRecheck.value("generation", 0ULL) == 2ULL,
          "超限真实链路：recheck 换代并重新排队（got " + jsFlowRecheck.dump() + "）");
    // 4b) 换代那一刻旧失败事实就必须消失：等到新结果落盘才清的话，新代次一旦普通失败
    //     仍会被旧标记永久拦住。断言 recheck 刚返回的流转已无三个字段。
    check(!jsFlowRecheck.contains("error") && !jsFlowRecheck.contains("error_code") &&
              !jsFlowRecheck.contains("quality_issue_set_not_retryable"),
          "超限真实链路：recheck 同批次已清旧失败事实（got " + jsFlowRecheck.dump() + "）");
    // 5) 新代次经真实领取入口进入 RUNNING，再以真实普通失败结束。
    //
    // - recheck 建立的新任务 worker_id 为空且 QUEUED，直接 failConversion 必然被归属校验
    //   拒绝；必须先用能力匹配的 claimConversion 领取，让状态机自己写入持有者。
    // - 不手工改 worker_id/state：那会掩盖“归属校验是否真的生效”。
    const std::string strNewTaskId = jsFlowRecheck.value("task_id", std::string());
    const bool bNewTask = !strNewTaskId.empty() && strNewTaskId != strReportTaskId;
    check(bNewTask, "超限真实链路：复检生成新 task_id");
    if (!bNewTask) return;
    const sp::Json jsOldTask = workflow::read(*pMeta, keyConversion(strReportTaskId));
    check(jsOldTask.value("state", "") == "FAILED" &&
              jsOldTask.value("error_code", "") == "quality_issues_exceed_review_limit",
          "超限真实链路：复检保留旧任务超限结论");
    // Worker 声明独立写死，不从任务记录反推：抄自 required_capabilities 的夹具只能证明
    // 自己和自己一致。键名按 Worker 侧形状写复数 converters（engine_internal.h:160-162 只读
    // 这个键），取值与生产冻结要求逐项对应（workflow.cpp:304-315）。
    const auto fnWorkerCapabilities = [](const std::string &strConverterVersion) {
        return sp::Json{
            {"converters",
             sp::Json::array({{{"name", "lerobot-event-qc"}, {"version", strConverterVersion}}})},
            {"modes", sp::Json::array({workflow::kQualityModeAnnotatedMultimodalV1})},
            {"report_schema_versions", sp::Json::array({"2"})},
            {"qc_rule_versions", sp::Json::array({"rules_v1"})},
            {"extractor_versions", sp::Json::array({"fx_v1.3"})},
            {"config_contract_versions", sp::Json::array({"0"})}};
    };
    // （a）不匹配的 Worker 先领：其余能力全对，只把 converters 换成相似名。任务必须原样留在
    // QUEUED、attempts 不消耗、不写领取幂等记录，接口按约定回 204。
    sp::Json jsWrongConverter = fnWorkerCapabilities("conv_v1");
    jsWrongConverter["converters"] = sp::Json::array({{{"name", "lerobot-event-qc-v2"}}});
    const EngineResult resClaimWrong = engine.claimConversion(kProject, "worker-limit-wrong",
                                                              jsWrongConverter);
    check(resClaimWrong.m_nStatus == 204,
          "超限真实链路：converter 名不匹配的 Worker 领不到（got " +
              std::to_string(resClaimWrong.m_nStatus) + " " + resClaimWrong.m_jsBody.dump() + "）");
    const sp::Json jsTaskUnclaimed = workflow::read(*pMeta, keyConversion(strNewTaskId));
    check(jsTaskUnclaimed.value("state", "") == "QUEUED" &&
              jsTaskUnclaimed.value("worker_id", "").empty() &&
              jsTaskUnclaimed.value("attempts", -1) == 0 &&
              !jsTaskUnclaimed.contains("error_code"),
          "超限真实链路：不匹配的领取不改任务（got " + jsTaskUnclaimed.dump() + "）");
    // （b）匹配的 Worker：声明要真的独立于任务记录 —— 任务里既没有 converters 键，也没写
    // converter 的 version，声明仍能覆盖，才算"Worker 自己声明了能力"。
    const sp::Json jsRequiredStored =
        workflow::read(*pMeta, keyConversion(strNewTaskId))
            .value("required_capabilities", sp::Json::object());
    check(jsRequiredStored.value("converter", "") == "lerobot-event-qc" &&
              !jsRequiredStored.contains("converters"),
          "超限真实链路：任务冻结的是单数 converter 形状（got " + jsRequiredStored.dump() + "）");
    // 新代次任务不得继承上一代的精确失败码：recheck 从 jsOldTask 复制任务记录，旧代次的
    // 专用 error_code（quality_issues_exceed_review_limit）若留在新任务里，会在新代次普通
    // 失败时被 apply 读成同一专用结论，流转回到 NEEDS_CONFIRMATION 并拒绝 retry。
    // 这里在新代次失败之前先钉住"任务记录里没有继承的 error_code"。
    const sp::Json jsNewTaskSeeded = workflow::read(*pMeta, keyConversion(strNewTaskId));
    check(!jsNewTaskSeeded.contains("error_code"),
          "超限真实链路：新代次任务不继承旧 error_code（got " + jsNewTaskSeeded.dump() + "）");
    const EngineResult resClaim =
        engine.claimConversion(kProject, "worker-limit", fnWorkerCapabilities("conv_v1"));
    check(resClaim.m_nStatus == 200,
          "超限真实链路：新代次任务被真实领取（got " +
              std::to_string(resClaim.m_nStatus) + " " + resClaim.m_jsBody.dump() + "）");
    // 领取回来的是 recheck 新建的那一代，不是被替换掉的旧任务。
    // 健壮性：正文若非对象或缺 task_id，这里要报 check 而不是在 value() 上中断进程。
    const bool bClaimBodyObject = resClaim.m_jsBody.is_object();
    const sp::Json jsClaimTaskId = bClaimBodyObject ? resClaim.m_jsBody.value("task_id", sp::Json())
                                                    : sp::Json();
    const std::string strClaimTaskId =
        jsClaimTaskId.is_string() ? jsClaimTaskId.get<std::string>() : std::string();
    const bool bClaimMatches =
        bClaimBodyObject && jsClaimTaskId.is_string() && strClaimTaskId == strNewTaskId &&
        strClaimTaskId != "task-limit-real";
    check(bClaimMatches,
          "超限真实链路：领取回的是新代次 task_id（got " + resClaim.m_jsBody.dump() + "）");
    if (!bClaimMatches) return;

    const sp::Json jsClaimedTask = workflow::read(*pMeta, keyConversion(strNewTaskId));
    const bool bOwnsClaim = jsClaimedTask.value("state", "") == "RUNNING" &&
                           jsClaimedTask.value("worker_id", "") == "worker-limit";
    check(bOwnsClaim, "超限真实链路：状态机写入持有者（got " + jsClaimedTask.dump() + "）");
    check(!jsClaimedTask.contains("error_code"), "超限真实链路：领取后的任务无旧错误码");
    if (!bOwnsClaim) return;

    const EngineResult resFail = engine.failConversion(kProject, strNewTaskId, "worker-limit",
                                                       "worker crashed");
    check(resFail.m_nStatus == 200,
          "超限真实链路：新代次普通失败回报成功（got " +
              std::to_string(resFail.m_nStatus) + " " + resFail.m_jsBody.dump() + "）");
    if (resFail.m_nStatus != 200 || !resFail.m_jsBody.is_object()) return;
    const sp::Json jsFailedTask = workflow::read(*pMeta, keyConversion(strNewTaskId));
    check(jsFailedTask.value("state", "") == "FAILED" && !jsFailedTask.contains("error_code"),
          "超限真实链路：新任务持久化普通失败且无旧错误码");
    const sp::Json jsFlowFailed = workflow::read(*pMeta, workflow::key(kProject, strPackage, 0));
    check(jsFlowFailed.value("state", "") == "QC_FAILED" &&
              !jsFlowFailed.contains("quality_issue_set_not_retryable") &&
              !jsFlowFailed.contains("error_code"),
          "超限真实链路：新代次普通失败不带旧不可重试标记（got " + jsFlowFailed.dump() + "）");
    const EngineResult resRetry2 = engine.workflowRequest(
        kProject, strUser, strSession, "retry",
        sp::Json{{"package_id", strPackage}, {"episode_index", 0},
                 {"expected_revision", jsFlowFailed.value("revision", 0)},
                 {"round", 1}, {"reason", "重试新代次"}},
        "retry-limit-real-2");
    check(resRetry2.m_nStatus == 200,
          "超限真实链路：新代次失败后可重试（got " +
              std::to_string(resRetry2.m_nStatus) + " " + resRetry2.m_jsBody.dump() + "）");
}

// 质检成功落盘的失败事实清理：clear_stale_failure 只在 SUCCEEDED 时同批清
// flow/task 的 error、error_code 与不可重试标记；FAILED/心跳/旧命令必须保留。
// 走真实 transition_conversion apply（engine_gc_chunk.cpp:1155 起），不手调 appendTaskState。
void testQualitySuccessClearsStaleFailureFields(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "success-clear-stale");
    WorkflowFixture fixture(pathRoot / "success-clear-stale");
    seedPublishedPackage(fixture.m_engine, kProject, "clear-result", "dev", "task");
    const std::string strStaleError = "上一代检查失败";
    const std::string strStaleCode = "quality_issues_exceed_review_limit";
    auto fnSeedRunning = [&](const std::string &strPackage, const std::string &strTask) {
        fixture.put(workflow::key(kProject, strPackage, 0),
                    {{"project_id", kProject}, {"package_id", strPackage},
                     {"episode_index", 0}, {"state", "QC_RUNNING"},
                     {"revision", 3}, {"round", 1}, {"attempt", 1},
                     {"generation", 1}, {"task_id", strTask},
                     {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
                     {"quality_config_id", "config-clear"},
                     {"quality_config_digest", "digest-clear"},
                     {"quality_report_schema_version", "2"},
                     {"submission_id", "submission-clear"},
                     {"error", strStaleError}, {"error_code", strStaleCode},
                     {"quality_issue_set_not_retryable", true}});
        fixture.put(keyConversion(strTask),
                    {{"task_id", strTask}, {"project_id", kProject},
                     {"source_package_id", strPackage}, {"state", "RUNNING"},
                     {"worker_id", "worker-clear"}, {"attempts", 1},
                     {"lease_expires_ms", kNow + 1000},
                     {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                                     {"workflow_round", uint64_t{1}}}},
                     {"error", strStaleError}, {"error_code", strStaleCode},
                     {"quality_issue_set_not_retryable", true}});
    };
    auto fnSuccessTask = [&](const std::string &strTask) {
        sp::Json jsNext = workflow::read(*fixture.m_pMeta, keyConversion(strTask));
        jsNext["state"] = "SUCCEEDED";
        jsNext["progress"] = 100;
        jsNext["result_package_id"] = "clear-result";
        jsNext["result_version"] = uint64_t{1};
        jsNext["completed_at"] = "2026-05-28T00:10:00Z";
        jsNext["quality_result"] = {
            {"decision", "PASS"},
            {"qc_ref", {{"package_id", "clear-result"}, {"version", uint64_t{1}},
                        {"report_sha256", "report-clear"}}}};
        return jsNext;
    };
    auto fnApply = [&](const std::string &strTask, const sp::Json &jsNext,
                       bool bClearStaleFailure) {
        const std::string strCmd = cmd::encodeTransitionConversion(
            kProject, strTask, sp::dumpJson(jsNext), false, -1, std::string(), -1,
            bClearStaleFailure);
        return fixture.apply(sp::parseJsonStrict(strCmd, "transition command"));
    };

    // 1) 新语义：SUCCEEDED + clear_stale_failure=true，流转同批清掉三个字段；
    //    task 只按文档成功完成契约断言状态/结果，不额外要求清理 task 旧字段。
    {
        const std::string strPackage = "clear-success";
        const std::string strTask = "task-clear-success";
        fnSeedRunning(strPackage, strTask);
        // 同批失败：状态机未提交时，流转与任务都必须保持写入前的完整现场。
        const sp::Json jsFlowBeforeFailure =
            workflow::read(*fixture.m_pMeta, workflow::key(kProject, strPackage, 0));
        const sp::Json jsTaskBeforeFailure =
            workflow::read(*fixture.m_pMeta, keyConversion(strTask));
        fixture.m_pMeta->failNextBatchForTest();
        const sp::Json jsStorageFailed = fnApply(strTask, fnSuccessTask(strTask), true);
        check(jsStorageFailed.value("storage_failure", false),
              "成功清理：同批落盘失败不冒充成功（got " +
                  jsStorageFailed.dump().substr(0, 300) + "）");
        const sp::Json jsFlowAfterFailure =
            workflow::read(*fixture.m_pMeta, workflow::key(kProject, strPackage, 0));
        const sp::Json jsTaskAfterFailure =
            workflow::read(*fixture.m_pMeta, keyConversion(strTask));
        check(jsFlowAfterFailure == jsFlowBeforeFailure,
              "成功清理：同批失败后流转完整现场必须逐字节不变");
        check(jsTaskAfterFailure == jsTaskBeforeFailure,
              "成功清理：同批失败后任务完整现场必须逐字节不变");
        check(jsFlowAfterFailure.value("error", "") == strStaleError &&
                  jsFlowAfterFailure.value("error_code", "") == strStaleCode &&
                  jsFlowAfterFailure.value("quality_issue_set_not_retryable", false),
              "成功清理：同批失败前不得清流转旧事实");

        const sp::Json jsApplied = fnApply(strTask, fnSuccessTask(strTask), true);
        check(jsApplied.value("ok", false), "成功清理：transition 成功（got " +
                                                jsApplied.dump().substr(0, 400) + "）");
        const sp::Json jsTask = workflow::read(*fixture.m_pMeta, keyConversion(strTask));
        check(jsTask.value("state", "") == "SUCCEEDED" &&
                  jsTask.value("result_package_id", "") == "clear-result" &&
                  jsTask.value("result_version", 0ULL) == 1ULL,
              "成功清理：task 成功并带结果（got " + jsTask.dump().substr(0, 500) + "）");
        const sp::Json jsFlow =
            workflow::read(*fixture.m_pMeta, workflow::key(kProject, strPackage, 0));
        check(jsFlow.value("state", "") == "AWAITING_REVIEW" &&
                  !jsFlow.contains("error") && !jsFlow.contains("error_code") &&
                  !jsFlow.contains("quality_issue_set_not_retryable"),
              "成功清理：flow 同批清掉旧 error/error_code/不可重试标记（got " +
                  jsFlow.dump().substr(0, 500) + "）");
    }
    // 2) 旧命令/无清理字段的成功：流转历史形状保持不变。
    {
        const std::string strPackage = "clear-noflag";
        const std::string strTask = "task-clear-noflag";
        fnSeedRunning(strPackage, strTask);
        const sp::Json jsApplied = fnApply(strTask, fnSuccessTask(strTask), false);
        check(jsApplied.value("ok", false), "成功不清：transition 成功");
        const sp::Json jsFlow =
            workflow::read(*fixture.m_pMeta, workflow::key(kProject, strPackage, 0));
        check(jsFlow.value("error", "") == strStaleError &&
                  jsFlow.value("error_code", "") == strStaleCode &&
                  jsFlow.value("quality_issue_set_not_retryable", false),
              "成功不清：flow 保留旧失败事实（got " + jsFlow.dump().substr(0, 500) + "）");
    }
    // 3) FAILED 即使带 clear_stale_failure=true 也不得清旧失败事实。
    {
        const std::string strPackage = "clear-failed";
        const std::string strTask = "task-clear-failed";
        fnSeedRunning(strPackage, strTask);
        sp::Json jsNext = workflow::read(*fixture.m_pMeta, keyConversion(strTask));
        jsNext["state"] = "FAILED";
        jsNext["error"] = "worker failed";
        const sp::Json jsApplied = fnApply(strTask, jsNext, true);
        check(jsApplied.value("ok", false), "失败保留：transition 成功");
        const sp::Json jsFlow =
            workflow::read(*fixture.m_pMeta, workflow::key(kProject, strPackage, 0));
        check(jsFlow.value("state", "") == "NEEDS_CONFIRMATION" &&
                  jsFlow.value("error_code", "") == strStaleCode &&
                  jsFlow.value("quality_issue_set_not_retryable", false),
              "失败保留：flow 保留不可重试投影（got " + jsFlow.dump().substr(0, 500) + "）");
    }
    // 4) RUNNING/心跳（非终态）带 clear 字段也不得提前清失败事实。
    {
        const std::string strPackage = "clear-running";
        const std::string strTask = "task-clear-running";
        fnSeedRunning(strPackage, strTask);
        sp::Json jsNext = workflow::read(*fixture.m_pMeta, keyConversion(strTask));
        jsNext["state"] = "RUNNING";
        jsNext["progress"] = 50;
        const sp::Json jsApplied = fnApply(strTask, jsNext, true);
        check(jsApplied.value("ok", false), "非终态保留：heartbeat transition 成功");
        const sp::Json jsFlow =
            workflow::read(*fixture.m_pMeta, workflow::key(kProject, strPackage, 0));
        check(jsFlow.value("error_code", "") == strStaleCode &&
                  jsFlow.value("quality_issue_set_not_retryable", false),
              "非终态保留：flow 不清旧失败事实（got " + jsFlow.dump().substr(0, 500) + "）");
    }
}

// 同一 apply 路径覆盖新标记、旧命令、畸形字段与并发取消裁决。
void testExceedReviewLimitCodeCarry(const fs::path &pathRoot) {
    WorkflowFixture fixture(pathRoot / "review-limit-code");
    check(sp::parseJsonStrict(
              applyCommandForTest(fixture.m_engine, cmd::encodeEnableConversionCancelResolution(true)),
              "启用取消裁决").value("ok", false),
          "超限错误码矩阵：启用取消裁决");

    constexpr char kLimitCode[] = "quality_issues_exceed_review_limit";
    struct Case {
        const char *szName;
        sp::Json jsFlag;
        const char *szCode;
        bool bCancel;
        bool bCarry;
    };
    const Case vCases[] = {
        {"verified", true, kLimitCode, false, true},
        {"legacy", nullptr, kLimitCode, false, false},
        {"string", "true", kLimitCode, false, false},
        {"number", 1, kLimitCode, false, false},
        {"other-code", true, "other_error", false, false},
        {"canceled", true, kLimitCode, true, false},
    };
    for (const auto &entry : vCases) {
        const std::string strId = entry.szName;
        const std::string strFlowKey = workflow::key(kProject, strId, 0);
        fixture.put(strFlowKey, {{"project_id", kProject}, {"package_id", strId},
                                 {"episode_index", 0}, {"state", "QC_RUNNING"},
                                 {"round", 1}, {"revision", 1}, {"task_id", strId}});
        fixture.put(keyConversion(strId),
                    {{"task_id", strId}, {"project_id", kProject}, {"source_package_id", strId},
                     {"state", "RUNNING"}, {"worker_id", "worker-limit"},
                     {"cancel_requested", entry.bCancel},
                     {"parameters", {{"workflow_round", 1}, {"episodes", sp::Json::array({0})}}}});

        const sp::Json jsNext = {{"state", "FAILED"}, {"worker_id", "worker-limit"},
                                 {"error", "审核问题超限"}, {"error_code", entry.szCode}};
        sp::Json jsCommand = sp::parseJsonStrict(
            cmd::encodeTransitionConversion(kProject, strId, sp::dumpJson(jsNext)),
            "转换流转命令");
        if (!entry.jsFlag.is_null()) {
            jsCommand["quality_issue_set_exceeded_review_limit"] = entry.jsFlag;
        }
        const sp::Json jsResult = fixture.apply(jsCommand);
        check(jsResult.value("ok", false), strId + "：转换流转 apply 成功 " + jsResult.dump());
        const sp::Json jsTask = workflow::read(*fixture.m_pMeta, keyConversion(strId));
        const sp::Json jsFlow = workflow::read(*fixture.m_pMeta, strFlowKey);
        check(jsTask.value("state", "") == (entry.bCancel ? "CANCELED" : "FAILED"),
              strId + "：实际任务终态");
        check(jsFlow.value("state", "") == (entry.bCarry ? "NEEDS_CONFIRMATION" : "QC_FAILED") &&
                  jsFlow.value("revision", 0) == 2,
              strId + "：实际流转终态及修订号");
        check(jsTask.value("error_code", sp::Json()) == (entry.bCarry ? sp::Json(kLimitCode) : sp::Json()) &&
                  jsTask.contains("error_code") == entry.bCarry,
              strId + "：任务只持久化经核验的超限码");
        check(jsFlow.value("error_code", sp::Json()) == (entry.bCarry ? sp::Json(kLimitCode) : sp::Json()) &&
                  jsFlow.contains("error_code") == entry.bCarry &&
                  jsFlow.value("quality_issue_set_not_retryable", false) == entry.bCarry,
              strId + "：流转只投影经核验的超限码与重试阻断");
        if (entry.bCancel) {
            check(jsTask.contains("error") && jsTask["error"].is_null(), "取消终态清理失败原因");
        }
    }
}

// converter 三方一致（完成回报参数 / 结果包 converted_by 标签 / 报告 execution）。
//
// 三腿缺任一都必须在新版拒绝：第三腿只能取本次完成回报的值，任务记录里的旧值不得替代。
void testConverterThreeWay(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "converter-three-way");
    fs::remove_all(pathRoot / "leader-201");
    WorkflowFixture fixture(pathRoot / "converter-three-way");
    const auto fnSeedFile = [&](const std::string &strPath, const std::string &strBody) {
        const std::string strSha = sp::sha256Hex(strBody);
        const std::string strBlobId = sp::sha256Hex(strPath + "#" + strSha).substr(0, 32);
        ChunkRecord chunk;
        chunk.m_strChunkId = strSha;
        chunk.m_u64Length = strBody.size();
        chunk.m_strSha256 = strSha;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_u64Generation = 1;
        chunk.m_eState = ChunkState::kCommitted;
        chunk.m_i64CreatedAtMs = kNow;
        (void)applyCommandForTest(fixture.m_engine, cmd::encodePutChunk(chunk));
        ObjectRecord object;
        object.m_strObjectId = strBlobId;
        object.m_strTenant = kProject;
        object.m_u64Size = strBody.size();
        object.m_u32ChunkCount = 1;
        object.m_eState = ObjectState::kCommitted;
        object.m_u64Version = 1;
        object.i64CreatedAtMs = kNow;
        object.m_strSha256 = strSha;
        object.m_vChunks = {ChunkRef{0, strSha, strBody.size()}};
        (void)applyCommandForTest(fixture.m_engine, cmd::encodePutObject(object));
        // 元数据对象还要有真实块文件才能被 readBlobFromMetadata 读回：只写记录不留正文，
        // 服务端读取会失败并报“检查报告无法读取或过大”。
        const fs::path pathChunk = chunkStoreForTest(fixture.m_engine)->chunkPath(strSha);
        fs::create_directories(pathChunk.parent_path());
        writeFileBytesForTest(pathChunk.string(), strBody);
        return sp::Json{{"path", strPath}, {"blob_id", strBlobId}, {"role", "report"},
                        {"size", strBody.size()}, {"sha256", strSha}};
    };
    // 报告克隆：按需改写 schema 与 execution.converter_version（缺省则删掉该键）。
    const auto fnReportWith = [](uint64_t u64Schema, bool bHasExecutionConverter,
                                 const std::string &strConverter) {
        sp::Json jsReport = mmReportFixture();
        // 基准报告身份对齐本用例的任务冻结值（workflow.cpp:1728-1736）：identity 八字段
        // 逐项与任务比对，只有身份一致，后续三路 converter_version 见证才可能被单独命中。
        jsReport["identity"] = sp::Json{{"project_id", kProject},
                                        {"package_id", "src-pkg"},
                                        {"episode_index", 0},
                                        {"submission_id", "submission-conv"},
                                        {"round", 1},
                                        {"generation", 1},
                                        {"attempt", 1},
                                        {"task_id", "task-conv"}};
        jsReport["inputs"] = sp::Json{{"raw", {{"version", 3}, {"digest", "raw-digest"}}},
                                      {"derived", {{"version", 3}, {"digest", "derived-digest"}}},
                                      {"annotation", {{"version", 5}, {"digest", "annotation-digest"}}}};
        jsReport["decision"] = "REVIEW";
        jsReport["issues"] = sp::Json::array(
            {{{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", "x"}, {"stream", "arm/left"}}});
        jsReport["schema_version"] = u64Schema;
        // schema=1 走旧校验链，要求报告顶层自带集号与标注摘要
        // （engine_workflow.cpp:478-481 与任务参数逐项比对）；schema=2 由 identity 承载。
        if (u64Schema == 1) {
            jsReport["episode_index"] = 0;
            jsReport["annotation_digest"] = "annotation-digest";
        }
        if (bHasExecutionConverter) {
            jsReport["execution"]["converter_version"] = strConverter;
        } else {
            jsReport["execution"].erase("converter_version");
        }
        return jsReport;
    };
    const auto fnSeed = [&](uint64_t u64Version, const sp::Json &jsReport,
                            const std::string &strConvertedBy) {
        // 索引格式版本必须与报告配对（validateQcSchemaPair，workflow.cpp:756-764）：
        // mmReportFixture 是 schema=2，索引也必须写 2，写 1 会先被配对校验拒收。
        sp::Json jsIndex = sp::parseJsonStrict(
            sp::dumpJson({{"schema_version", jsReport.value("schema_version", uint64_t{1})},
                          {"episode_index", 0},
                          {"source", {{"package_id", "src-pkg"}, {"version", 3},
                                      {"manifest_digest", "digest-src"}}},
                          {"episodes", sp::Json::array(
                               {{{"episode_index", 0},
                                 {"annotation_digest", "annotation-digest"},
                                 {"decision", jsReport.value("decision", "")}}})},
                          // schema=1 的旧校验链还会核对全局配置字段（engine_workflow.cpp:492-504）：
                          // 规则/提取器/模板/profile 逐项等于任务冻结值，且有效配置里必须有
                          // 非空模板。任务冻结侧在下方 jsTask 同步给出同一组取值。
                          {"qc_rule_version", "rules_v1"},
                          {"ontology_version", "event_v2.0"},
                          {"extractor_version", "extractor_v1"},
                          {"template_versions",
                           sp::Json::object({{"pick_place_single_arm", "tpl_v1"}})},
                          {"robot_profile_version", "robot02_v3"},
                          {"binding_digest", sp::sha256Hex("{}")},
                          {"effective_config", {{"config_version", "quality_workflow_defaults_v1"},
                                                {"bindings", sp::Json::array()},
                                                {"template", {{"template", "pick_place_single_arm"},
                                                              {"template_version", "tpl_v1"}}},
                                                {"robot_profile",
                                                 {{"robot_profile_version", "robot02_v3"}}}}}}),
            "index");
        std::vector<sp::Json> vEntries;
        vEntries.push_back(fnSeedFile("qc/index.json", sp::dumpJson(jsIndex)));
        vEntries.push_back(fnSeedFile("qc/episodes/000000.json", sp::dumpJson(jsReport)));
        sp::Json jsEntries = sp::Json::array();
        for (const sp::Json &jsEntry : vEntries) jsEntries.push_back(jsEntry);
        const sp::Json jsManifest = {
            {"metadata", {{"tags", {{"source_task", "task-conv"},
                                    {"converted_by", strConvertedBy}}}}},
            {"entries", jsEntries}};
        (void)applyCommandForTest(
            fixture.m_engine,
            cmd::encodePutPackageVersion(
                "qc-package", u64Version,
                sp::dumpJson({{"package_id", "qc-package"}, {"version", u64Version},
                              {"state", "PUBLISHED"},
                              {"manifest_digest", "digest-" + std::to_string(u64Version)},
                              {"source", {{"package_id", "src-pkg"}, {"version", 3},
                                          {"manifest_digest", "digest-src"}}},
                              {"created_at", "2026-05-28T00:00:00Z"},
                              {"published_at", "2026-05-28T00:00:00Z"},
                              {"manifest", jsManifest}})));
    };
    // 任务必须冻结 schema=2 的身份与模式才能核验 mmReportFixture（workflow.cpp:1716-1740
    // 与 engine_workflow.cpp:67-80）：八个 identity 字段逐项与任务冻结值比对，缺一项即拒收。
    // 来源包仍保持 src-pkg@3：结果包 version.source 必须与任务的 source 完全一致
    // （engine_workflow.cpp:375-376），只改 source_package_id 会让来源校验先失败。
    const sp::Json jsTask = {
        {"task_id", "task-conv"}, {"project_id", kProject}, {"state", "RUNNING"},
        {"worker_id", "worker-conv"},
        {"source_package_id", "src-pkg"}, {"source_version", 3},
        {"converter", "lerobot-event-qc"},
        {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
        {"quality_report_schema_version", "2"},
        {"quality_generation", 1}, {"quality_attempt", 1},
        // schema=1 旧兼容用例会逐项比对这组全局配置冻结值（engine_workflow.cpp:493-496），
        // 与 fnSeed 索引里的同名取值保持一致。
        {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                        {"workflow_round", uint64_t{1}},
                        {"annotation_digest", "annotation-digest"},
                        {"submission_id", "submission-conv"},
                        {"qc_rule_version", "rules_v1"},
                        {"ontology_version", "event_v2.0"},
                        {"extractor_version", "extractor_v1"},
                        {"robot_profile_version", "robot02_v3"},
                        {"template_versions",
                         sp::Json::object({{"pick_place_single_arm", "tpl_v1"}})},
                        {"qc_config_version", "quality_workflow_defaults_v1"},
                        {"bindings", sp::Json::array()}}},
        // 任务记录里残留上一次结算的旧值：它不得代替本次完成回报。
        {"converter_version", "stale-from-previous-settlement"}};
    const auto fnVerify = [&](uint64_t u64Version, const std::string &strReported) {
        return verifyWorkflowQcForTest(fixture.m_engine, jsTask, "qc-package", u64Version,
                                       strReported);
    };
    const auto fnExpectThrow = [&](uint64_t u64Version, const std::string &strReported,
                                   const std::string &strNeedle, const std::string &strWhat) {
        bool bThrew = false;
        std::string strMessage;
        try {
            (void)fnVerify(u64Version, strReported);
        } catch (const std::exception &errorConv) {
            bThrew = true;
            strMessage = errorConv.what();
        }
        check(bThrew && strMessage.find(strNeedle) != std::string::npos,
              "converter 三方：" + strWhat + "（got " + strMessage + "）");
    };
    // 索引与任务都以 src-pkg@3 为来源，verifyWorkflowQc 会用
    // getPackageVersion(source_package_id, source_version) 核对 manifest_digest
    // （engine_workflow.cpp:474-475）；来源包未落盘时一律报“报告来源版本摘要不符”。
    (void)applyCommandForTest(
        fixture.m_engine,
        cmd::encodePutPackageMeta("src-pkg", pkgMetaJson(kProject, "src-pkg", 3)));
    // completeConversion 的预检还要求结果包主记录存在；只有版本记录不够。
    (void)applyCommandForTest(
        fixture.m_engine,
        cmd::encodePutPackageMeta("qc-package", pkgMetaJson(kProject, "qc-package", 9)));
    (void)applyCommandForTest(
        fixture.m_engine,
        cmd::encodePutPackageVersion(
            "src-pkg", 3,
            sp::dumpJson({{"package_id", "src-pkg"}, {"version", 3}, {"state", "PUBLISHED"},
                          {"manifest_digest", "digest-src"},
                          {"created_at", "2026-05-28T00:00:00Z"},
                          {"published_at", "2026-05-28T00:00:00Z"},
                          {"manifest", {{"metadata", {{"tags", {{"source_task", "task-conv"}}}}},
                                        {"entries", sp::Json::array()}}}})));
    // 1) 三腿一致：通过，且 qc_ref 记录标签版本。
    fnSeed(1, fnReportWith(2, true, "conv_v1"), "lerobot-event-qc@conv_v1");
    bool bOk = false;
    std::string strOkMessage;
    try {
        const sp::Json jsResult = fnVerify(1, "conv_v1");
        bOk = jsResult.value("qc_ref", sp::Json::object())
                     .value("converter_version", "") == "conv_v1";
    } catch (const std::exception &errorOk) {
        strOkMessage = errorOk.what();
    }
    check(bOk, "converter 三方：三腿一致通过并写入 qc_ref（got " + strOkMessage + "）");
    // 2) 新版回报缺版本：拒绝（任务记录里的旧值不得顶替）。
    fnSeed(2, fnReportWith(2, true, "conv_v1"), "lerobot-event-qc@conv_v1");
    fnExpectThrow(2, "", "完成回报缺少 converter_version",
                  "新版回报缺版本拒绝（旧持久化值不替代）");
    // 3) 新版报告缺 execution.converter_version：拒绝。
    fnSeed(3, fnReportWith(2, false, ""), "lerobot-event-qc@conv_v1");
    fnExpectThrow(3, "conv_v1", "缺少 execution.converter_version", "新版报告缺版本拒绝");
    // 4) 新版标签缺版本（无 @）：拒绝。
    // 标签必须先用合法前缀通过来源校验（engine_workflow.cpp:379 要求以
    // "lerobot-event-qc@" 开头），否则命中的是“不是本任务的质检产物”而不是本用例要
    // 验证的“有 @ 但版本为空”。
    fnSeed(4, fnReportWith(2, true, "conv_v1"), "lerobot-event-qc@");
    fnExpectThrow(4, "conv_v1", "缺少 converted_by 转换器版本", "标签缺版本拒绝");
    // 5) 逐腿不符：回报与报告不一致。
    fnSeed(5, fnReportWith(2, true, "conv_v1"), "lerobot-event-qc@conv_v1");
    fnExpectThrow(5, "conv_v2", "完成回报的 converter 版本与报告不一致", "回报腿不符拒绝");
    // 6) 逐腿不符：标签与报告不一致。
    fnSeed(6, fnReportWith(2, true, "conv_v1"), "lerobot-event-qc@conv_v2");
    fnExpectThrow(6, "conv_v1", "检查报告与结果包的 converter 版本不一致", "标签腿不符拒绝");
    // 7) 旧报告（schema=1）保留兼容：三腿都有且一致时通过。
    fnSeed(7, fnReportWith(1, true, "conv_v1"), "lerobot-event-qc@conv_v1");
    bool bLegacyOk = false;
    std::string strLegacyError;
    try {
        const sp::Json jsLegacyResult = fnVerify(7, "conv_v1");
        bLegacyOk = jsLegacyResult.value("qc_ref", sp::Json::object())
                        .value("converter_version", "") == "conv_v1";
    } catch (const std::exception &errorLegacy) {
        bLegacyOk = false;
        strLegacyError = errorLegacy.what();
    }

    check(bLegacyOk, "converter 三方：schema=1 一致时保持旧兼容并写入 qc_ref（got " +
                         strLegacyError + "）");
    // completeConversion 走真实提交路径，需要运行中的 Leader；先把 8/9 版本种入
    // 同一现场，再关闭直投夹具、启动同根引擎继续。
    fnSeed(8, fnReportWith(1, false, ""), "lerobot-event-qc@conv_v1");
    fnSeed(9, fnReportWith(1, true, "conv_v1"), "lerobot-event-qc@conv_v2");
    fixture.m_pMeta->close();
    DistributedEngine engine(workflowConfig(pathRoot / "converter-three-way"),
                             manualMetricsComponentsForTest());
    check(engine.start(), "converter 三方：complete 引擎启动");
    waitEngineLeader(engine, "converter 三方 complete");
    MetaState *pMeta = metaStateForTest(engine);
    const auto fnPutRunningTaskEngine = [&] {
        const sp::Json jsPut = sp::parseJsonStrict(
            applyCommandForTest(
                engine, cmd::encodePutConversion("task-conv", sp::dumpJson(jsTask))),
            "put running task");
        check(jsPut.value("ok", false), "converter 三方：重置 RUNNING 任务");
    };
    // 8) 真实 completeConversion：旧 schema=1 缺报告 execution.converter_version。
    //    历史接收路径保留，但 qc_ref 必须省略未经核对的 converter_version。
    fnPutRunningTaskEngine();
    const EngineResult resMissingLeg = engine.completeConversion(
        kProject, "task-conv", "worker-conv", "qc-package", 8, "conv_v1");
    const sp::Json jsMissingTask =
        workflow::read(*pMeta, keyConversion("task-conv"));
    const sp::Json jsMissingQcRef =
        jsMissingTask.value("quality_result", sp::Json::object())
            .value("qc_ref", sp::Json::object());
    check(resMissingLeg.m_nStatus == 200 &&
              jsMissingTask.value("state", "") == "SUCCEEDED" &&
              jsMissingQcRef.value("package_id", "") == "qc-package" &&
              jsMissingQcRef.value("version", uint64_t{0}) == 8 &&
              !jsMissingQcRef.contains("converter_version"),
          "converter 三方：complete 缺腿仍接收且 qc_ref 省略版本（got " +
              jsMissingTask.dump().substr(0, 600) + "）");
    // 9) 真实 completeConversion：旧 schema=1 三腿都有但标签与报告不一致。
    //    任务保留核验失败原因，不产生 quality_result。
    fnPutRunningTaskEngine();
    const EngineResult resLegacyMismatch = engine.completeConversion(
        kProject, "task-conv", "worker-conv", "qc-package", 9, "conv_v1");
    const sp::Json jsMismatchTask =
        workflow::read(*pMeta, keyConversion("task-conv"));
    check(resLegacyMismatch.m_nStatus == 200 &&
              jsMismatchTask.value("state", "") == "FAILED" &&
              jsMismatchTask.value("error", "").find("检查结果的 converter 版本不一致") !=
                  std::string::npos &&
              !jsMismatchTask.contains("quality_result"),
          "converter 三方：complete 三腿不等拒绝（got " +
              jsMismatchTask.dump().substr(0, 600) + "）");
    engine.stop();
}

// 问题分块接收：verifyWorkflowQc 读分片、拼接、生成 issue_id 并写 qc_ref。
void testChunkedIssuesAcceptance(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "chunked-acceptance");
    WorkflowFixture fixture(pathRoot / "chunked-acceptance");
    const auto fnSeedFile = [&](const std::string &strPath, const std::string &strBody) {
        const std::string strSha = sp::sha256Hex(strBody);
        const std::string strBlobId = sp::sha256Hex(strPath + "#" + strSha).substr(0, 32);
        ChunkRecord chunk;
        chunk.m_strChunkId = strSha;
        chunk.m_u64Length = strBody.size();
        chunk.m_strSha256 = strSha;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_u64Generation = 1;
        chunk.m_eState = ChunkState::kCommitted;
        chunk.m_i64CreatedAtMs = kNow;
        (void)applyCommandForTest(fixture.m_engine, cmd::encodePutChunk(chunk));
        ObjectRecord object;
        object.m_strObjectId = strBlobId;
        object.m_strTenant = kProject;
        object.m_u64Size = strBody.size();
        object.m_u32ChunkCount = 1;
        object.m_u64Version = 1;
        object.m_strSha256 = strSha;
        object.m_vChunks = {{0, strSha, strBody.size()}};
        object.i64CreatedAtMs = kNow;
        (void)applyCommandForTest(fixture.m_engine, cmd::encodePutObject(object));
        const fs::path pathChunk = chunkStoreForTest(fixture.m_engine)->chunkPath(strSha);
        fs::create_directories(pathChunk.parent_path());
        writeFileBytesForTest(pathChunk.string(), strBody);
        return sp::Json{{"path", strPath}, {"role", "auxiliary"}, {"blob_id", strBlobId}};
    };
    (void)applyCommandForTest(
        fixture.m_engine,
        cmd::encodePutPackageMeta("src-pkg", pkgMetaJson(kProject, "src-pkg", 3)));
    (void)applyCommandForTest(
        fixture.m_engine,
        cmd::encodePutPackageVersion(
            "src-pkg", 3,
            sp::dumpJson({{"package_id", "src-pkg"}, {"version", 3}, {"state", "PUBLISHED"},
                          {"manifest_digest", "digest-src"},
                          {"created_at", "2026-05-28T00:00:00Z"},
                          {"manifest", {{"metadata", sp::Json::object()},
                                        {"entries", sp::Json::array()}}}})));
    (void)applyCommandForTest(
        fixture.m_engine,
        cmd::encodePutPackageMeta("qc-package", pkgMetaJson(kProject, "qc-package", 4)));
    const auto fnIndex = [](const std::string &strDecision,
                            bool bWithEffectiveConfig = true) {
        sp::Json jsIndex = {
            {"schema_version", 2},
            {"source", {{"package_id", "src-pkg"}, {"version", 3},
                        {"manifest_digest", "digest-src"}}},
            {"qc_rule_version", "rules_v1"}, {"ontology_version", "event_v2.0"},
            {"extractor_version", "extractor_v1"},
            {"binding_digest", sp::sha256Hex("{}")},
            {"template_versions", {{"pick_place_single_arm", "tpl_v1"}}},
            {"robot_profile_version", "robot02_v3"},
            {"episodes", sp::Json::array({{{"episode_index", 0},
                                           {"annotation_digest", "annotation-digest"},
                                           {"decision", strDecision}}})}};
        // schema=2 不依赖旧全局配置：索引可没有 effective_config。
        if (bWithEffectiveConfig) {
            jsIndex["effective_config"] = {
                {"config_version", "quality_workflow_defaults_v1"},
                {"bindings", sp::Json::array()},
                {"template", {{"template", "pick_place_single_arm"},
                              {"template_version", "tpl_v1"}}},
                {"robot_profile", {{"robot_profile_version", "robot02_v3"}}}};
        }
        return jsIndex;
    };
    const auto fnReport = [](const std::string &strDecision, const sp::Json &jsIssues,
                             const sp::Json &jsIssuesRef) {
        sp::Json js = mmReportFixture();
        js["identity"]["package_id"] = "src-pkg";
        js["decision"] = strDecision;
        js["issues"] = jsIssues;
        if (strDecision == "PASS") {
            for (sp::Json &jsItem : js["coverage"]) {
                if (jsItem.value("execution", "") == "not_applicable") continue;
                jsItem["execution"] = "completed";
                jsItem["result"] = "clear";
            }
        }
        if (!jsIssuesRef.is_null()) js["issues_ref"] = jsIssuesRef;
        return js;
    };
    const auto fnSeedVersion = [&](uint64_t u64Version, const sp::Json &jsReport,
                                   const std::vector<std::pair<std::string, std::string>>
                                       &vExtra,
                                   bool bWithEffectiveConfig = true) {
        sp::Json vEntries = sp::Json::array();
        vEntries.push_back(fnSeedFile(
            "qc/index.json",
            sp::dumpJson(fnIndex(jsReport.value("decision", ""), bWithEffectiveConfig))));
        vEntries.push_back(fnSeedFile("qc/episodes/000000.json", sp::dumpJson(jsReport)));
        for (const auto &[strPath, strBody] : vExtra)
            vEntries.push_back(fnSeedFile(strPath, strBody));
        const sp::Json jsManifest = {
            {"metadata", {{"tags", {{"source_task", "task-1"},
                                    {"converted_by", "lerobot-event-qc@converter-v1"}}}}},
            {"entries", vEntries}};
        (void)applyCommandForTest(
            fixture.m_engine,
            cmd::encodePutPackageVersion(
                "qc-package", u64Version,
                sp::dumpJson({{"package_id", "qc-package"}, {"version", u64Version},
                              {"state", "PUBLISHED"},
                              {"manifest_digest", "digest-" + std::to_string(u64Version)},
                              {"source", {{"package_id", "src-pkg"}, {"version", 3},
                                          {"manifest_digest", "digest-src"}}},
                              {"created_at", "2026-05-28T00:00:00Z"},
                              {"published_at", "2026-05-28T00:00:00Z"},
                              {"manifest", jsManifest}})));
        return sp::sha256Hex(sp::dumpJson(jsReport));
    };
    const sp::Json jsTask = {
        {"task_id", "task-1"}, {"project_id", kProject}, {"state", "SUCCEEDED"},
        {"source_package_id", "src-pkg"}, {"source_version", 3},
        {"converter", "lerobot-event-qc"},
        {"parameters", {{"bindings", sp::Json::array()},
                        {"qc_config_version", "quality_workflow_defaults_v1"},
                        {"robot_profile_version", "robot02_v3"},
                        {"template_versions", {{"pick_place_single_arm", "tpl_v1"}}},
                        {"episodes", sp::Json::array({uint64_t{0}})},
                        {"workflow_round", uint64_t{1}},
                        {"annotation_digest", "annotation-digest"},
                        {"submission_id", "submission-1"},
                        {"qc_rule_version", "rules_v1"},
                        {"extractor_version", "extractor_v1"},
                        {"ontology_version", "event_v2.0"}}},
        {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
        {"quality_config_id", "config-id"},
        {"quality_config_digest", "config-digest"},
        {"quality_report_schema_version", "2"},
        {"quality_generation", 1}, {"quality_attempt", 1},
        {"required_capabilities",
         {{"qc_rule_versions", sp::Json::array({"rules_v1"})},
          {"extractor_versions", sp::Json::array({"extractor_v1"})}}}};
    auto fnIssue = [](const std::string &strReason) {
        return sp::Json{{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", strReason},
                        {"stream", "arm/left"}};
    };
    const auto fnBuildChunks = [&](const std::string &strPart1Issues, uint64_t u64Count,
                                   std::vector<std::pair<std::string, std::string>> &vExtra) {
        const std::string strPart1 = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 0},
             {"issues", sp::parseJsonStrict(strPart1Issues, "part1")}});
        const std::string strIndex = sp::dumpJson(
            {{"schema_version", 1}, {"episode_index", 0}, {"count", u64Count},
             {"parts", sp::Json::array(
                  {{{"path", "qc/issues/0/part-000.json"},
                    {"sha256", sp::sha256Hex(strPart1)}, {"size", strPart1.size()},
                    {"count", u64Count}}})}});
        vExtra.emplace_back("qc/issues/0/index.json", strIndex);
        vExtra.emplace_back("qc/issues/0/part-000.json", strPart1);
        return sp::Json{{"path", "qc/issues/0/index.json"},
                        {"sha256", sp::sha256Hex(strIndex)}, {"size", strIndex.size()},
                        {"count", u64Count},
                        {"parts", sp::Json::array(
                             {{{"path", "qc/issues/0/part-000.json"},
                               {"sha256", sp::sha256Hex(strPart1)},
                               {"size", strPart1.size()}, {"count", u64Count}}})}};
    };
    // v1：合法分块（REVIEW，3 条）。
    std::vector<std::pair<std::string, std::string>> vExtra1;
    const sp::Json jsRef1 = fnBuildChunks(
        sp::dumpJson(sp::Json::array({fnIssue("问题0"), fnIssue("问题1"), fnIssue("问题2")})),
        3, vExtra1);
    const std::string strReportSha1 =
        fnSeedVersion(1, fnReport("REVIEW", sp::Json::array(), jsRef1), vExtra1);
    sp::Json jsResult;
    try {
        // schema=2 必须显式传本次回报的真实值：留空会被第三腿缺失规则拒收。
        jsResult = verifyWorkflowQcForTest(fixture.m_engine, jsTask, "qc-package", 1,
                                           "converter-v1");
    } catch (const std::exception &errorValid) {
        check(false, std::string("分块接收：合法报告不应抛出（") + errorValid.what() + "）");
    }
    if (!jsResult.is_object()) jsResult = sp::Json::object();
    const sp::Json jsIssues = jsResult.value("issues", sp::Json::array());
    check(jsIssues.size() == 3, "分块接收：flow issues 为拼接后的完整列表");
    check(jsIssues[0].value("issue_id", "") ==
              sp::sha256Hex(strReportSha1 + "/MM-T01||arm/left|/0").substr(0, 24) &&
              jsIssues[2].value("issue_id", "") ==
                  sp::sha256Hex(strReportSha1 + "/MM-T01||arm/left|/2").substr(0, 24),
          "分块接收：issue_id 绑定报告摘要与规则/事件/流/窗口定位");
    check(jsResult.value("decision", "") == "REVIEW" &&
              jsResult.value("qc_ref", sp::Json::object())
                      .value("issues_ref", sp::Json::object())
                      .value("path", "") == "qc/issues/0/index.json",
          "分块接收：结论保持且 qc_ref 记录 issues_ref");

    // v5：schema=2 与旧全局配置解耦——全局 qc_config_version/模板为空、索引无
    // effective_config 时，合法报告仍应通过。
    std::vector<std::pair<std::string, std::string>> vExtra5;
    const sp::Json jsRef5 = fnBuildChunks(
        sp::dumpJson(sp::Json::array({fnIssue("问题0")})), 1, vExtra5);
    (void)fnSeedVersion(5, fnReport("REVIEW", sp::Json::array(), jsRef5), vExtra5, false);
    sp::Json jsTaskNoLegacy = jsTask;
    jsTaskNoLegacy["parameters"]["qc_config_version"] = "";
    jsTaskNoLegacy["parameters"]["template_versions"] = sp::Json::object();
    bool bNoLegacyOk = true;
    std::string strNoLegacyMessage;
    try {
        const sp::Json jsNoLegacy =
            verifyWorkflowQcForTest(fixture.m_engine, jsTaskNoLegacy, "qc-package", 5,
                                    "converter-v1");
        bNoLegacyOk = jsNoLegacy.value("issues", sp::Json::array()).size() == 1;
    } catch (const std::exception &errorLegacy) {
        bNoLegacyOk = false;
        strNoLegacyMessage = errorLegacy.what();
    }
    check(bNoLegacyOk,
          "分块接收：schema=2 不依赖旧全局配置/模板（got " + strNoLegacyMessage + "）");

    auto fnExpectThrow = [&](uint64_t u64Version, const std::string &strNeedle,
                             const std::string &strWhat) {
        bool bThrew = false;
        std::string strMessage;
        try {
            (void)verifyWorkflowQcForTest(fixture.m_engine, jsTask, "qc-package", u64Version,
                                          "converter-v1");
        } catch (const std::exception &errorReport) {
            bThrew = true;
            strMessage = errorReport.what();
        }
        check(bThrew && strMessage.find(strNeedle) != std::string::npos,
              "分块接收：" + strWhat + "（got " + strMessage + "）");
    };
    // v2：内联 issues 与 issues_ref 同时存在。
    std::vector<std::pair<std::string, std::string>> vExtra2;
    const sp::Json jsRef2 =
        fnBuildChunks(sp::dumpJson(sp::Json::array({fnIssue("问题0")})), 1, vExtra2);
    (void)fnSeedVersion(2, fnReport("REVIEW", sp::Json::array({fnIssue("内联")}), jsRef2),
                        vExtra2);
    fnExpectThrow(2, "互斥", "内联与分块同时存在拒绝");
    // v3：REJECT + count=0。
    std::vector<std::pair<std::string, std::string>> vExtra3;
    const std::string strEmptyIndex3 = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"count", 0},
         {"parts", sp::Json::array()}});
    vExtra3.emplace_back("qc/issues/0/index.json", strEmptyIndex3);
    const sp::Json jsRef3 = {{"path", "qc/issues/0/index.json"},
                             {"sha256", sp::sha256Hex(strEmptyIndex3)},
                             {"size", strEmptyIndex3.size()}, {"count", 0},
                             {"parts", sp::Json::array()}};
    (void)fnSeedVersion(3, fnReport("REJECT", sp::Json::array(), jsRef3), vExtra3);
    fnExpectThrow(3, "不一致", "REJECT + count=0 拒绝（结论与事实不一致）");
    // v4：PASS 带阻塞问题。
    std::vector<std::pair<std::string, std::string>> vExtra4;
    const sp::Json jsRef4 =
        fnBuildChunks(sp::dumpJson(sp::Json::array({fnIssue("阻塞")})), 1, vExtra4);
    (void)fnSeedVersion(4, fnReport("PASS", sp::Json::array(), jsRef4), vExtra4);
    fnExpectThrow(4, "PASS", "PASS 带阻塞问题拒绝");
}

// 问题分页跨分片：按 parts 顺序拼接后分页，total 为完整问题数。
void testChunkedIssuesPaging(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "chunked-paging");
    DistributedEngine engine(workflowConfig(pathRoot / "chunked-paging"),
                             manualMetricsComponentsForTest());
    check(engine.start(), "分块分页：引擎启动");
    waitEngineLeader(engine, "分块分页");
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->putProject(kProject, sp::dumpJson({{"project_id", kProject},
                                                    {"project_name", "workflow"}})),
          "分块分页：项目就绪");
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    auto [strUser, strSession] =
        seedAdminAndSession(engine, "chunk-admin", "chunk-admin", i64Now, i64Now + 3600000);
    const auto fnSeedFile = [&](const std::string &strPath, const std::string &strBody) {
        const std::string strSha = sp::sha256Hex(strBody);
        const std::string strBlobId = sp::sha256Hex(strPath + "#" + strSha).substr(0, 32);
        ChunkRecord chunk;
        chunk.m_strChunkId = strSha;
        chunk.m_u64Length = strBody.size();
        chunk.m_strSha256 = strSha;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_u64Generation = 1;
        chunk.m_eState = ChunkState::kCommitted;
        chunk.m_i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
        ObjectRecord object;
        object.m_strObjectId = strBlobId;
        object.m_strTenant = kProject;
        object.m_u64Size = strBody.size();
        object.m_u32ChunkCount = 1;
        object.m_u64Version = 1;
        object.m_strSha256 = strSha;
        object.m_vChunks = {{0, strSha, strBody.size()}};
        object.i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutObject(object));
        const fs::path pathChunk = chunkStoreForTest(engine)->chunkPath(strSha);
        fs::create_directories(pathChunk.parent_path());
        writeFileBytesForTest(pathChunk.string(), strBody);
        return sp::Json{{"path", strPath}, {"role", "auxiliary"}, {"blob_id", strBlobId}};
    };
    auto fnIssue = [](const std::string &strReason) {
        return sp::Json{{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", strReason}};
    };
    sp::Json jsIssue1 = fnIssue("问题1");
    jsIssue1["must_handle"] = false;
    sp::Json jsIssue2 = fnIssue("问题2");
    jsIssue2["rule"] = "MM-T02";
    sp::Json jsIssue3 = fnIssue("问题3");
    jsIssue3["rule"] = "R01";
    sp::Json jsIssue4 = fnIssue("问题4");
    jsIssue4["rule"] = "R01";
    const sp::Json jsIssues1 = sp::Json::array({fnIssue("问题0"), jsIssue1, jsIssue2});
    const sp::Json jsIssues2 = sp::Json::array({jsIssue3, jsIssue4});
    const std::string strPart1 = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 0},
         {"issues", jsIssues1}});
    const std::string strPart2 = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 1},
         {"issues", jsIssues2}});
    const sp::Json jsParts = sp::Json::array(
        {{{"path", "qc/issues/0/part-000.json"}, {"sha256", sp::sha256Hex(strPart1)},
          {"size", strPart1.size()}, {"count", 3}},
         {{"path", "qc/issues/0/part-001.json"}, {"sha256", sp::sha256Hex(strPart2)},
          {"size", strPart2.size()}, {"count", 2}}});
    const std::string strIndex = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"count", 5}, {"parts", jsParts}});
    const sp::Json jsRef = {{"path", "qc/issues/0/index.json"},
                            {"sha256", sp::sha256Hex(strIndex)}, {"size", strIndex.size()},
                            {"count", 5}, {"parts", jsParts}};
    const sp::Json jsReport = {{"schema_version", 2},
                               {"identity", {{"episode_index", 0}}},
                               {"issues", sp::Json::array()}, {"issues_ref", jsRef}};
    sp::Json vEntries = sp::Json::array();
    vEntries.push_back(fnSeedFile("qc/issues/0/index.json", strIndex));
    vEntries.push_back(fnSeedFile("qc/issues/0/part-000.json", strPart1));
    vEntries.push_back(fnSeedFile("qc/issues/0/part-001.json", strPart2));
    const std::string strReportBody = sp::dumpJson(jsReport);
    const std::string strReportSha = sp::sha256Hex(strReportBody);
    const std::string strReportBlob = sp::sha256Hex("qc-issues/report").substr(0, 32);
    // 报告本身也要是可读的已提交对象（分页先读报告再读分片）。
    {
        ChunkRecord chunk;
        chunk.m_strChunkId = strReportSha;
        chunk.m_u64Length = strReportBody.size();
        chunk.m_strSha256 = strReportSha;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_u64Generation = 1;
        chunk.m_eState = ChunkState::kCommitted;
        chunk.m_i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
        ObjectRecord object;
        object.m_strObjectId = strReportBlob;
        object.m_strTenant = kProject;
        object.m_u64Size = strReportBody.size();
        object.m_u32ChunkCount = 1;
        object.m_u64Version = 1;
        object.m_strSha256 = strReportSha;
        object.m_vChunks = {{0, strReportSha, strReportBody.size()}};
        object.i64CreatedAtMs = i64Now;
        (void)applyCommandForTest(engine, cmd::encodePutObject(object));
        const fs::path pathChunk = chunkStoreForTest(engine)->chunkPath(strReportSha);
        fs::create_directories(pathChunk.parent_path());
        writeFileBytesForTest(pathChunk.string(), strReportBody);
    }
    vEntries.push_back(sp::Json{{"path", "qc/episodes/000000.json"}, {"role", "auxiliary"},
                                {"blob_id", strReportBlob}});
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta("qc-issues", pkgMetaJson(kProject, "qc-issues", 1)));
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(
                    "qc-issues", 1,
                    sp::dumpJson({{"package_id", "qc-issues"}, {"version", 1},
                                  {"state", "PUBLISHED"},
                                  {"manifest_digest", "digest-issues"},
                                  {"created_at", "2026-05-28T00:00:00Z"},
                                  {"published_at", "2026-05-28T00:00:00Z"},
                                  {"manifest", {{"metadata", sp::Json::object()},
                                                {"entries", vEntries}}}})));
    const sp::Json jsQcRef = {{"package_id", "qc-issues"}, {"version", 1},
                              {"report_sha256", strReportSha},
                              {"report_blob_id", strReportBlob}, {"task_id", "task-issues"},
                              {"episode_index", 0}};
    const sp::Json jsFlow = {{"project_id", kProject}, {"package_id", "qc-issues"},
                             {"episode_index", 0}, {"state", "AWAITING_REVIEW"},
                             {"round", 1}, {"revision", 1}, {"task_id", "task-issues"},
                             {"qc_ref", jsQcRef}};
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, "qc-issues", 0),
                            sp::dumpJson(jsFlow)),
          "分块分页：流转落盘");
    auto fnRequest = [&](const std::string &strCursor, int nLimit,
                         const sp::Json &jsFilters = sp::Json::object()) {
        sp::Json jsInput = {{"package_id", "qc-issues"}, {"episode_index", 0},
                            {"qc_ref", sp::Json{{"report_sha256", strReportSha}}},
                            {"limit", nLimit}};
        if (!strCursor.empty()) jsInput["cursor"] = strCursor;
        for (auto iter = jsFilters.begin(); iter != jsFilters.end(); ++iter)
            jsInput[iter.key()] = iter.value();
        return engine.workflowRequest(kProject, strUser, strSession, "issues", jsInput, "");
    };
    const EngineResult resPage1 = fnRequest("", 2);
    check(resPage1.m_nStatus == 200 &&
              resPage1.m_jsBody.value("total", uint64_t{0}) == 5 &&
              resPage1.m_jsBody.value("items", sp::Json::array()).size() == 2 &&
              resPage1.m_jsBody.value("items", sp::Json::array())[0].value("reason", "") ==
                  "问题0",
          "分块分页：首页 total=5、顺序与报告一致（实际 " +
              std::to_string(resPage1.m_nStatus) + " " + resPage1.m_jsBody.dump() + "）");
    const std::string strNext1 = resPage1.m_jsBody.value("next_cursor", "");
    const EngineResult resPage2 = fnRequest(strNext1, 2);
    check(resPage2.m_nStatus == 200 &&
              resPage2.m_jsBody.value("items", sp::Json::array())[0].value("reason", "") ==
                  "问题2" &&
              resPage2.m_jsBody.value("items", sp::Json::array())[1].value("reason", "") ==
                  "问题3",
          "分块分页：续页跨分片且顺序保持");
    const std::string strNext2 = resPage2.m_jsBody.value("next_cursor", "");
    const EngineResult resPage3 = fnRequest(strNext2, 2);
    check(resPage3.m_nStatus == 200 &&
              resPage3.m_jsBody.value("items", sp::Json::array()).size() == 1 &&
              resPage3.m_jsBody.value("items", sp::Json::array())[0].value("reason", "") ==
                  "问题4" &&
              resPage3.m_jsBody["next_cursor"].is_null(),
          "分块分页：末页只剩 1 条且 next_cursor 为 null");
    check(fnRequest(workflow::encodeIssuesCursor(std::string(64, 'd'), 0), 2)
                  .m_jsBody["error"].value("code", "") == "qc_stale",
          "分块分页：跨报告游标仍 409 qc_stale");
    // 过滤：只看未批量处置的问题 / 指定规则；total 为过滤后条数。
    const EngineResult resMust = fnRequest("", 50, {{"must_handle", "1"}});
    check(resMust.m_nStatus == 200 &&
              resMust.m_jsBody.value("total", uint64_t{0}) == 4 &&
              resMust.m_jsBody.value("items", sp::Json::array()).size() == 4,
          "分块分页：must_handle=1 过滤掉已批量处置问题");
    const EngineResult resRule = fnRequest("", 50, {{"rule", "MM-T02"}});
    check(resRule.m_nStatus == 200 &&
              resRule.m_jsBody.value("total", uint64_t{0}) == 1 &&
              resRule.m_jsBody.value("items", sp::Json::array())[0].value("reason", "") ==
                  "问题2",
          "分块分页：rule 过滤按规则计数");
    const EngineResult resBoth = fnRequest("", 50, {{"must_handle", "1"}, {"rule", "R01"}});
    check(resBoth.m_nStatus == 200 &&
              resBoth.m_jsBody.value("total", uint64_t{0}) == 2,
          "分块分页：must_handle 与 rule 组合过滤");
    check(fnRequest("", 10, {{"must_handle", "yes"}})
                  .m_jsBody["error"].value("code", "") == "invalid_request",
          "分块分页：must_handle 取值非法返回 400");
    engine.stop();
}

// 审核页过滤在真实接口上的跨页行为：must_handle / rule 先过滤再分页。
//
// - total 是**过滤后**的条数（P），不是报告问题总数。
// - issue_id 绑定**报告内原始序号**：第 n 条被保留的问题即便落在第二、三页、即便前面
//   被过滤掉若干条，ID 也必须与 issueIdFor(已核验报告摘要, 该条正文, 原始序号) 一致；
//   若回落到过滤后位置或页内位置，翻页后同一条问题就会换 ID，与流转里的 must_handle_ids 对不上。
// - 报告正文自带的 report_sha256 是伪造值：分页与 ID 必须用**已核验 blob 摘要**，
//   否则客户端拿正文摘要去校验游标/ID 时会全部对不上。
void testIssuesFilteredPaging(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "issues-filter-paging");
    DistributedEngine engine(workflowConfig(pathRoot / "issues-filter-paging"),
                             manualMetricsComponentsForTest());
    check(engine.start(), "过滤分页：引擎启动");
    waitEngineLeader(engine, "过滤分页");
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->putProject(kProject, sp::dumpJson({{"project_id", kProject},
                                                    {"project_name", "workflow"}})),
          "过滤分页：项目就绪");
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    auto [strUser, strSession] =
        seedAdminAndSession(engine, "filter-admin", "filter-admin", i64Now, i64Now + 3600000);
    // 报告正文里写入一个"看起来很真"的摘要：接口必须无视它，改用 blob 的实际 SHA。
    const std::string strForgedSha =
        sp::sha256Hex("正文自带的伪造摘要不参与 issue_id");
    check(strForgedSha.size() == 64, "过滤分页：伪造摘要形状合法");
    // 8 条问题，按报告原始序号 0..7 排列：
    //   序号 0：MM-T01 must_handle 缺省（视为需处理）
    //   序号 1：R01     must_handle=false（已批量处置，must_handle=1 时过滤掉）
    //   序号 2：R01     must_handle 缺省
    //   序号 3：R01     must_handle=true
    //   序号 4：MM-T02  must_handle=false
    //   序号 5：R01     must_handle=false
    //   序号 6：R01     must_handle 缺省
    //   序号 7：MM-T02  must_handle=true，且正文自带伪造 issue_id 与伪造摘要
    auto fnIssue = [](const std::string &strRule, const std::string &strReason) {
        return sp::Json{{"rule", strRule}, {"severity", "P1"}, {"reason", strReason},
                        {"stream", "arm/left"},
                        {"window_us", sp::Json::array({uint64_t{0}, uint64_t{1000}})}};
    };
    sp::Json jsIssues = sp::Json::array();
    for (int n = 0; n < 8; ++n) {
        const std::string strRule = (n == 0 || n == 4 || n == 7) ? "MM-T01" : "R01";
        sp::Json jsItem = fnIssue(n == 4 ? "MM-T02" : strRule,
                                  "过滤问题" + std::to_string(n));
        if (n == 1 || n == 4 || n == 5) jsItem["must_handle"] = false;
        if (n == 3 || n == 7) jsItem["must_handle"] = true;
        if (n == 7) {
            jsItem["issue_id"] = "forged-issue-id";
            jsItem["report_sha256"] = strForgedSha;
        }
        jsIssues.push_back(jsItem);
    }
    const sp::Json jsIssuesSnapshot = jsIssues;
    const std::string strPackage = "qc-filter";
    const sp::Json jsReport = {{"schema_version", 1}, {"episode_index", 0},
                               {"annotation_digest", "ann-filter"}, {"decision", "REVIEW"},
                               {"report_sha256", strForgedSha}, {"issues", jsIssues}};
    const std::string strBody = sp::dumpJson(jsReport);
    // 真相：写入 chunk store 的那份正文的 SHA。
    const std::string strRealSha = sp::sha256Hex(strBody);
    check(strRealSha != strForgedSha, "过滤分页：正文伪造摘要与实际正文摘要不同");
    const std::string strBlobId = sp::sha256Hex(strPackage + "/blob").substr(0, 32);
    ChunkRecord chunk;
    chunk.m_strChunkId = strRealSha;
    chunk.m_u64Length = strBody.size();
    chunk.m_strSha256 = strRealSha;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_u64Generation = 1;
    chunk.m_eState = ChunkState::kCommitted;
    chunk.m_i64CreatedAtMs = i64Now;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
    ObjectRecord object;
    object.m_strObjectId = strBlobId;
    object.m_strTenant = kProject;
    object.m_u64Size = strBody.size();
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_strSha256 = strRealSha;
    object.m_vChunks = {{0, strRealSha, strBody.size()}};
    object.i64CreatedAtMs = i64Now;
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    const fs::path pathChunk = chunkStoreForTest(engine)->chunkPath(strRealSha);
    fs::create_directories(pathChunk.parent_path());
    writeFileBytesForTest(pathChunk.string(), strBody);
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta(strPackage, pkgMetaJson(kProject, strPackage, 1)));
    const sp::Json jsEntry = {{"path", "qc/episodes/000000.json"}, {"role", "auxiliary"},
                              {"blob_id", strBlobId}, {"size", strBody.size()},
                              {"sha256", strRealSha}};
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(
                    strPackage, 1,
                    sp::dumpJson({{"package_id", strPackage}, {"version", 1},
                                  {"state", "PUBLISHED"}, {"manifest_digest", strRealSha},
                                  {"created_at", "2026-05-28T00:00:00Z"},
                                  {"published_at", "2026-05-28T00:00:00Z"},
                                  {"manifest", {{"metadata", sp::Json::object()},
                                                {"entries", sp::Json::array({jsEntry})}}}})));
    // 流转 qc_ref 用真实摘要；请求侧写伪造摘要，验证它被摘要核验挡住（见下方 stale 断言）。
    const sp::Json jsQcRef = {{"package_id", strPackage}, {"version", 1},
                              {"report_sha256", strRealSha}, {"report_blob_id", strBlobId},
                              {"task_id", "task-filter"}, {"episode_index", 0}};
    const sp::Json jsFlow = {{"project_id", kProject}, {"package_id", strPackage},
                             {"episode_index", 0}, {"state", "AWAITING_REVIEW"},
                             {"round", 1}, {"revision", 1}, {"task_id", "task-filter"},
                             {"qc_ref", jsQcRef}};
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, strPackage, 0),
                            sp::dumpJson(jsFlow)),
          "过滤分页：流转落盘");
    auto fnRequest = [&](const std::string &strCursor, int nLimit, const sp::Json &jsFilters) {
        sp::Json jsInput = {{"package_id", strPackage}, {"episode_index", 0},
                            {"qc_ref", sp::Json{{"report_sha256", strRealSha}}},
                            {"limit", nLimit}};
        if (!strCursor.empty()) jsInput["cursor"] = strCursor;
        for (auto iter = jsFilters.begin(); iter != jsFilters.end(); ++iter)
            jsInput[iter.key()] = iter.value();
        return engine.workflowRequest(kProject, strUser, strSession, "issues", jsInput, "");
    };
    // 期望条目：正文取自报告原数组，issue_id 必须用**真实摘要 + 原始序号**重算；
    // 正文自带的 issue_id 与 report_sha256 不进入条目（issue_id 被覆盖，摘要不在条目里）。
    auto fnExpect = [&](std::vector<size_t> vOrdinals, size_t nPosition) {
        const size_t nOrdinal = vOrdinals[nPosition];
        sp::Json jsItem = jsIssuesSnapshot[nOrdinal];
        jsItem.erase("issue_id");
        jsItem.erase("report_sha256");
        jsItem["issue_id"] = workflow::issueIdFor(strRealSha, jsIssuesSnapshot[nOrdinal],
                                                  static_cast<uint64_t>(nOrdinal));
        return jsItem;
    };
    // must_handle=1：过滤掉序号 1/4/5，保留 0,2,3,6,7 → P=5。
    const std::vector<size_t> vMust = {0, 2, 3, 6, 7};
    // rule=R01：只保留规则为 R01 的 1,2,3,5,6 → P=5。
    const std::vector<size_t> vRule = {1, 2, 3, 5, 6};
    struct FilterCase {
        std::string strLabel;
        sp::Json jsFilters;
        std::vector<size_t> vOrdinals;
    };
    const std::vector<FilterCase> vCases = {
        {"must_handle=1", sp::Json{{"must_handle", "1"}}, vMust},
        {"rule=R01", sp::Json{{"rule", "R01"}}, vRule},
        {"must_handle=1 + rule=R01", sp::Json{{"must_handle", "1"}, {"rule", "R01"}},
         {2, 3, 6}},
    };
    for (const FilterCase &filterCase : vCases) {
        // 每页 2 条，逐页走完：total 始终是过滤后的 P，条目与原始序号一一对应。
        const uint64_t u64Total = filterCase.vOrdinals.size();
        std::string strCursor;
        size_t nSeen = 0;
        bool bCaseOk = true;
        std::string strCaseDetail;
        for (int nPage = 0; nPage < 4 && bCaseOk; ++nPage) {
            const EngineResult resPage = fnRequest(strCursor, 2, filterCase.jsFilters);
            if (resPage.m_nStatus != 200) {
                bCaseOk = false;
                strCaseDetail = "第" + std::to_string(nPage + 1) + "页状态 " +
                                std::to_string(resPage.m_nStatus) + " " +
                                resPage.m_jsBody.dump();
                break;
            }
            if (resPage.m_jsBody.value("total", uint64_t{0}) != u64Total) {
                bCaseOk = false;
                strCaseDetail = "第" + std::to_string(nPage + 1) + "页 total 不是过滤后条数（got " +
                                std::to_string(resPage.m_jsBody.value("total", uint64_t{0})) +
                                "，期望 " + std::to_string(u64Total) + "）";
                break;
            }
            const sp::Json jsItems = resPage.m_jsBody.value("items", sp::Json::array());
            const size_t nExpectCount = std::min<size_t>(2, u64Total - nSeen);
            if (jsItems.size() != nExpectCount) {
                bCaseOk = false;
                strCaseDetail = "第" + std::to_string(nPage + 1) + "页条数 " +
                                std::to_string(jsItems.size()) + "，期望 " +
                                std::to_string(nExpectCount);
                break;
            }
            sp::Json jsWant = sp::Json::array();
            for (size_t n = 0; n < nExpectCount; ++n)
                jsWant.push_back(fnExpect(filterCase.vOrdinals, nSeen + n));
            if (jsItems != jsWant) {
                bCaseOk = false;
                strCaseDetail = "第" + std::to_string(nPage + 1) +
                                "页条目或 issue_id 与原始序号不符（got " + jsItems.dump() +
                                "，期望 " + jsWant.dump() + "）";
                break;
            }
            nSeen += nExpectCount;
            const sp::Json jsNext = resPage.m_jsBody.value("next_cursor", sp::Json());
            if (nSeen == u64Total) {
                if (!jsNext.is_null()) {
                    bCaseOk = false;
                    strCaseDetail = "末页 next_cursor 不为 null";
                }
                break;
            }
            if (!jsNext.is_string() || jsNext.get<std::string>().empty()) {
                bCaseOk = false;
                strCaseDetail = "非末页缺少 next_cursor";
                break;
            }
            strCursor = jsNext.get<std::string>();
            // 游标必须绑定已核验的真实摘要，而不是正文里的伪造摘要。
            const workflow::IssuesCursor cursor =
                workflow::decodeIssuesCursor(strCursor, strRealSha);
            if (cursor.m_eStatus != workflow::IssuesCursorStatus::kOk) {
                bCaseOk = false;
                strCaseDetail = "游标未绑定真实报告摘要";
            }
        }
        check(bCaseOk && nSeen == u64Total,
              "过滤分页：" + filterCase.strLabel + " 跨 " +
                  std::to_string((u64Total + 1) / 2) + " 页 total=" + std::to_string(u64Total) +
                  " 且 issue_id 取原始序号（" + strCaseDetail + "）");
    }
    // 游标只携带报告摘要和偏移。同一报告切换规则时，服务端按当前筛选解释旧偏移。
    const EngineResult resUnfiltered = fnRequest("", 2, sp::Json::object());
    const std::string strOffsetTwo = workflow::encodeIssuesCursor(strRealSha, 2);
    check(resUnfiltered.m_nStatus == 200 &&
              resUnfiltered.m_jsBody.value("next_cursor", sp::Json()) == strOffsetTwo,
          "过滤分页：真实首屏游标使用报告摘要和偏移");
    const EngineResult resChanged = fnRequest(strOffsetTwo, 1, {{"rule", "R01"}});
    check(resChanged.m_nStatus == 200 &&
              resChanged.m_jsBody.value("items", sp::Json()) ==
                  sp::Json::array({fnExpect(vRule, 2)}) &&
              resChanged.m_jsBody.value("total", 0) == 5,
          "过滤分页：切换规则后相同报告游标沿用偏移");
    const EngineResult resOutOfRange = fnRequest(
        workflow::encodeIssuesCursor(strRealSha, 4), 1,
        {{"must_handle", "1"}, {"rule", "R01"}});
    check(resOutOfRange.m_nStatus == 400 &&
              resOutOfRange.m_jsBody.value("error", sp::Json::object()).value("code", "") ==
                  "invalid_request",
          "过滤分页：旧偏移超出筛选后的 total 返回 400");

    // 伪造摘要的请求必须先被挡住：正文里的 report_sha256 既不能充当身份，也不能当游标绑定。
    {
        const EngineResult resForged = fnRequest("", 2, sp::Json::object());
        check(resForged.m_nStatus == 200, "过滤分页：无过滤时 200（实际 " +
                                              std::to_string(resForged.m_nStatus) + "）");
        sp::Json jsInput = {{"package_id", strPackage}, {"episode_index", 0},
                            {"qc_ref", sp::Json{{"report_sha256", strForgedSha}}},
                            {"limit", 2}};
        const EngineResult resForgedRef =
            engine.workflowRequest(kProject, strUser, strSession, "issues", jsInput, "");
        check(resForgedRef.m_nStatus == 409 &&
                  resForgedRef.m_jsBody["error"].value("code", "") == "qc_stale",
              "过滤分页：请求带正文伪造摘要返回 409 qc_stale（got " +
                  std::to_string(resForgedRef.m_nStatus) + " " + resForgedRef.m_jsBody.dump() +
                  "）");
        // 未过滤时原始序号就是位置：序号 7 的伪造 issue_id 必须被重算覆盖。
        const EngineResult resAll = fnRequest("", 100, sp::Json::object());
        const sp::Json jsAll = resAll.m_jsBody.value("items", sp::Json::array());
        check(resAll.m_nStatus == 200 && jsAll.size() == 8 &&
                  jsAll[7].value("issue_id", "") ==
                      workflow::issueIdFor(strRealSha, jsIssuesSnapshot[7], uint64_t{7}) &&
                  jsAll[7].value("issue_id", "") != "forged-issue-id",
              "过滤分页：正文伪造的 issue_id 按实际 blob 摘要重算（got " +
                  resAll.m_jsBody.dump().substr(0, 400) + "）");
    }
    engine.stop();
}

// 问题集合投影（§7.4）：摘要、需处理子集、200/5000 上限与稳定 id_digest。
void testIssueSummaryProjection() {
    auto fnIssue = [](int nIndex, bool bMustHandle) {
        return sp::Json{{"rule", nIndex % 3 == 0 ? "MM-T01" : "R01"},
                        {"severity", "P1"}, {"reason", "问题" + std::to_string(nIndex)},
                        {"stream", "arm/left"},
                        {"issue_id", "i-" + std::to_string(nIndex)},
                        {"must_handle", bMustHandle}};
    };
    // 400 条中只有 2 条需处理。
    sp::Json jsIssues = sp::Json::array();
    for (int n = 0; n < 400; ++n) jsIssues.push_back(fnIssue(n, n < 2));
    const workflow::MmIssueDigest digest = workflow::summarizeMmIssues(jsIssues);
    check(digest.m_strError.empty() && digest.m_jsSummary.value("count", 0) == 400 &&
              digest.m_jsSummary.value("must_handle_count", 0) == 2,
          "问题投影：统计总数与需处理数");
    check(digest.m_jsMustHandleIssues.size() == 2 && digest.m_jsMustHandleIds.size() == 2 &&
              !digest.m_bTruncated,
          "问题投影：需处理子集与 ID 全量保存");
    check(digest.m_jsSummary.value("id_digest", std::string()).size() == 64,
          "问题投影：id_digest 为 64 位十六进制");
    const sp::Json jsByRule = digest.m_jsSummary.value("by_rule", sp::Json::object());
    check(jsByRule.value("MM-T01", 0) + jsByRule.value("R01", 0) == 400,
          "问题投影：按规则计数覆盖全部问题");
    // 同一集合换顺序、换 must_handle 不影响 id_digest。
    sp::Json jsReordered = sp::Json::array();
    for (int n = 399; n >= 0; --n) jsReordered.push_back(fnIssue(n, n >= 100));
    check(workflow::summarizeMmIssues(jsReordered)
                  .m_jsSummary.value("id_digest", std::string()) ==
              digest.m_jsSummary.value("id_digest", std::string()),
          "问题投影：id_digest 与顺序/must_handle 无关");
    // 300 条需处理：只存 200 对象，ID 全量，truncated。
    sp::Json jsMany = sp::Json::array();
    for (int n = 0; n < 300; ++n) jsMany.push_back(fnIssue(n, true));
    const workflow::MmIssueDigest digestMany = workflow::summarizeMmIssues(jsMany);
    check(digestMany.m_jsMustHandleIssues.size() == 200 &&
              digestMany.m_jsMustHandleIds.size() == 300 && digestMany.m_bTruncated,
          "问题投影：超过 200 条只存对象子集并标记 truncated");
    // 缺省 must_handle 视为需处理。
    const workflow::MmIssueDigest digestDefault = workflow::summarizeMmIssues(sp::Json::array(
        {{{"rule", "R01"}, {"severity", "P1"}, {"reason", "x"}, {"stream", "arm/left"},
          {"issue_id", "i-0"}}}));
    check(digestDefault.m_jsSummary.value("must_handle_count", 0) == 1,
          "问题投影：must_handle 缺省视为需处理");
    // 超过 5000 条需处理：报错而不是截断。
    sp::Json jsTooMany = sp::Json::array();
    for (int n = 0; n < 5001; ++n) jsTooMany.push_back(fnIssue(n, true));
    check(!workflow::summarizeMmIssues(jsTooMany).m_strError.empty(),
          "问题投影：超过 5000 条需处理拒绝");
}

// schema=2 问题结构化字段：stream/camera/arm/measure/threshold/evidence_ids/attribution。
void testIssueStructuredFields() {
    auto fnReport = [](const sp::Json &jsIssue) {
        sp::Json js = mmReportFixture();
        js["issues"] = sp::Json::array({jsIssue});
        return js;
    };
    const auto fnValid = [](const sp::Json &jsReport) {
        return workflow::validateMmReport(jsReport, mmReportExpectation());
    };
    const sp::Json jsValidIssue = {
        {"rule", "R01"}, {"severity", "P1"}, {"reason", "速度超限"},
        {"stream", "arm/left"}, {"camera", "top"}, {"arm", "left"},
        {"measure", {{"value", 1.5}, {"unit", "rad/s"}}},
        {"threshold", {{"value", 1.0}, {"unit", "rad/s"}}},
        {"evidence_ids", sp::Json::array({"e-1"})}, {"attribution", "raw"}};
    const std::string strValid = fnValid(fnReport(jsValidIssue));
    check(strValid.empty(), "问题字段：合法结构化问题通过（原因 " + strValid + "）");
    auto fnReject = [&](const sp::Json &jsIssue, const std::string &strWhat) {
        check(!fnValid(fnReport(jsIssue)).empty(), "问题字段：" + strWhat + " 拒绝");
    };
    fnReject({{"rule", "R01"}, {"severity", "P1"}, {"reason", "x"}}, "缺 stream");
    sp::Json jsBad = jsValidIssue;
    jsBad["camera"] = "wrist";
    fnReject(jsBad, "camera 不对应覆盖角色");
    jsBad = jsValidIssue;
    jsBad["arm"] = "middle";
    fnReject(jsBad, "arm 枚举非法");
    jsBad = jsValidIssue;
    jsBad["measure"] = "1.5";
    fnReject(jsBad, "measure 非对象");
    jsBad = jsValidIssue;
    jsBad["measure"]["unit"] = "";
    fnReject(jsBad, "measure.unit 为空");
    jsBad = jsValidIssue;
    jsBad["threshold"]["value"] = true;
    fnReject(jsBad, "threshold.value 为布尔");
    jsBad = jsValidIssue;
    jsBad["measure"]["value"] = nullptr;
    check(fnValid(fnReport(jsBad)).empty(), "问题字段：measure.value=null 允许");
    jsBad = jsValidIssue;
    jsBad["evidence_ids"] = "e-1";
    fnReject(jsBad, "evidence_ids 非数组");
    jsBad = jsValidIssue;
    jsBad["evidence_ids"] = sp::Json::array({1});
    fnReject(jsBad, "evidence_ids 元素非字符串");
    jsBad = jsValidIssue;
    jsBad["attribution"] = "other";
    fnReject(jsBad, "attribution 枚举非法");
    jsBad = jsValidIssue;
    jsBad["attribution"] = "unknown";
    check(fnValid(fnReport(jsBad)).empty(), "问题字段：attribution=unknown 通过");
}

// 复检换配置：目标配置冻结、代次推进、旧限制/证据归档、old→new 记录。
void testRecheckConfigChange(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "recheck-config-change");
    WorkflowFixture fixture(pathRoot / "recheck-config-change");
    const std::string strPackage = "recheck-config-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    const std::string strOldTaskId = "recheck-old-task";
    const sp::Json jsQcRef = {{"package_id", "qc-package"}, {"version", 1},
        {"report_sha256", "report-old"}, {"quality_generation", 1},
        {"quality_report_schema_version", "2"}};
    const sp::Json jsNewConfig = contractV1Config();
    const std::string strNewDigest = workflow::projectConfigDigest(jsNewConfig);
    const std::string strNewId = strNewDigest.substr(0, 32);
    auto fnSeed = [&] {
        fixture.put(strFlowKey,
            {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
             {"state", "AWAITING_REVIEW"}, {"revision", 7}, {"round", 1}, {"attempt", 1},
             {"generation", 1}, {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
             {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
             {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
             {"submission_id", "submission-recheck-config"}, {"annotation_digest", "ann"},
             {"task_id", strOldTaskId}, {"qc_ref", jsQcRef},
             {"machine_decision", "REVIEW"}, {"issues", sp::Json::array()},
             {"limitations", sp::Json::array({{{"issue_id", "old-limit"}}})},
             {"training_evidence", {{"outcome", "success"}}},
             {"review", {{"decision", "ACCEPT"}, {"review_id", "old-review"}}}});
        fixture.put(keyConversion(strOldTaskId),
            {{"task_id", strOldTaskId}, {"project_id", kProject},
             {"source_package_id", strPackage}, {"source_version", 1},
             {"converter", "lerobot-event-qc"}, {"state", "SUCCEEDED"},
             {"quality_generation", 1}, {"quality_attempt", 1},
             {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
             {"quality_report_schema_version", "2"},
             {"required_capabilities", {{"converter", "lerobot-event-qc"}}},
             {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                             {"workflow_round", uint64_t{1}},
                             {"quality_config", contractV1Config()}}}});
    };
    auto fnRun = [&](const std::string &strKey, const sp::Json &jsOverrides,
                     bool bWithTarget) {
        sp::Json jsInput = {{"package_id", strPackage}, {"episode_index", 0},
            {"expected_revision", 7}, {"qc_ref", jsQcRef},
            {"reason", "更换规则版本后显式复检"}};
        for (auto iter = jsOverrides.begin(); iter != jsOverrides.end(); ++iter)
            jsInput[iter.key()] = iter.value();
        sp::Json jsCommand = fixture.commandNew("recheck", strKey, jsInput);
        jsCommand["quality_interpretation_version"] = uint64_t{2};
        if (bWithTarget) {
            jsCommand["target_quality_config"] = jsNewConfig;
            jsCommand["target_quality_config_id"] = strNewId;
            jsCommand["target_quality_config_digest"] = strNewDigest;
            jsCommand["target_report_schema_version"] = "2";
            jsCommand["target_required_capabilities"] = {
                {"converter", "lerobot-event-qc"},
                {"modes", sp::Json::array({workflow::kQualityModeAnnotatedMultimodalV1})},
                {"report_schema_versions", sp::Json::array({"2"})},
                {"qc_rule_versions", sp::Json::array({"rules_v1"})},
                {"extractor_versions", sp::Json::array({"extractor_v1"})},
                {"config_contract_versions", sp::Json::array({"1"})}};
        }
        return fixture.apply(jsCommand);
    };
    fnSeed();
    // 目标正文与命令摘要不符：拒绝。
    {
        sp::Json jsCommand = fixture.commandNew(
            "recheck", "recheck-bad-digest",
            {{"package_id", strPackage}, {"episode_index", 0}, {"expected_revision", 7},
             {"qc_ref", jsQcRef}, {"config_id", strNewId}, {"config_digest", strNewDigest},
             {"reason", "换配置"}});
        jsCommand["quality_interpretation_version"] = uint64_t{2};
        jsCommand["target_quality_config"] = jsNewConfig;
        jsCommand["target_quality_config_id"] = strNewId;
        jsCommand["target_quality_config_digest"] = std::string(64, 'a');
        const sp::Json jsBad = fixture.apply(jsCommand);
        check(jsBad.value("code", "") == "invalid_state",
              "复检换配置：摘要不符拒绝（got " + jsBad.dump() + "）");
    }
    // 合法换配置。
    const sp::Json jsResult =
        fnRun("recheck-config-ok", {{"config_id", strNewId}, {"config_digest", strNewDigest}},
              true);
    check(jsResult.value("ok", false),
          "复检换配置：合法请求成功（" + jsResult.dump() + "）");
    const sp::Json jsFlow = workflow::read(*fixture.m_pMeta, strFlowKey);
    check(jsFlow.value("quality_config_id", "") == strNewId &&
              jsFlow.value("quality_config_digest", "") == strNewDigest &&
              jsFlow.value("generation", 0ULL) == 2ULL &&
              jsFlow.value("attempt", 0) == 1 && jsFlow.value("revision", 0ULL) == 8ULL,
          "复检换配置：流转更新配置身份与代次");
    check(!jsFlow.contains("qc_ref") && !jsFlow.contains("issues") &&
              !jsFlow.contains("limitations") && !jsFlow.contains("training_evidence") &&
              !jsFlow.contains("review"),
          "复检换配置：当前轮报告/问题/确认与旧依据清空");
    check(jsFlow.value("previous_limitations", sp::Json::array()).size() == 1 &&
              jsFlow.value("previous_training_evidence", sp::Json::object())
                      .value("outcome", "") == "success" &&
              jsFlow.value("previous_review", sp::Json::object()).value("review_id", "") ==
                  "old-review",
          "复检换配置：旧限制/训练证据/审核归档为历史");
    const sp::Json jsAction = jsFlow.value("last_action", sp::Json::object());
    const sp::Json jsChange = jsAction.value("config_change", sp::Json::object());
    check(jsAction.value("operation", "") == "recheck" &&
              jsChange.value("old_config_id", "") == "config-a" &&
              jsChange.value("old_config_digest", "") == "digest-a" &&
              jsChange.value("new_config_id", "") == strNewId &&
              jsChange.value("new_config_digest", "") == strNewDigest,
          "复检换配置：动作历史记录 old→new（got " + jsAction.dump() + "）");
    const std::string strNewTaskId = jsFlow.value("task_id", "");
    const auto optNewTask = fixture.m_pMeta->getConversion(strNewTaskId);
    check(optNewTask.has_value(), "复检换配置：新任务已入队");
    const sp::Json jsTask = sp::parseJsonStrict(optNewTask.value_or("{}"), "task");
    const sp::Json jsTaskParams = jsTask.value("parameters", sp::Json::object());
    check(jsTask.value("quality_config_id", "") == strNewId &&
              jsTask.value("quality_config_digest", "") == strNewDigest &&
              jsTask.value("quality_generation", 0ULL) == 2ULL &&
              jsTask.value("quality_attempt", 0ULL) == 1 &&
              jsTaskParams.value("quality_config", sp::Json::object()) == jsNewConfig &&
              jsTask.value("required_capabilities", sp::Json::object())
                      .value("qc_rule_versions", sp::Json::array()) ==
                  sp::Json::array({"rules_v1"}) &&
              jsTask.value("required_capabilities", sp::Json::object())
                      .value("config_contract_versions", sp::Json::array()) ==
                  sp::Json::array({"1"}),
          "复检换配置：新任务重冻结配置正文与能力要求（got " + jsTask.dump() + "）");
    // 同配置复检保持旧行为（只带当前 config_id）。
    fnSeed();
    const sp::Json jsSame = fnRun("recheck-same", {{"config_id", "config-a"}}, false);
    check(jsSame.value("ok", false), "复检换配置：同配置复检保持可用");
    check(workflow::read(*fixture.m_pMeta, strFlowKey).value("quality_config_id", "") ==
              "config-a",
          "复检换配置：同配置复检不改变配置");
}

// 流转只存摘要与需处理子集：审核逐条 + 按规则批量处置。
void testIssueSummaryFlow(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "issue-summary-flow");
    WorkflowFixture fixture(pathRoot / "issue-summary-flow");
    const std::string strPackage = "issue-summary-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    const std::string strTaskId = "task-issue-summary";
    const std::string strLeaseToken = "issue-summary-lease";
    const sp::Json jsSummaryPreview = {
        {"count", 400}, {"must_handle_count", 2},
        {"by_rule", {{"MM-T01", 2}, {"R01", 1}}}, {"id_digest", std::string(64, 'a')}};
    const sp::Json jsQcRef = {{"package_id", "qc-package"}, {"version", 1},
        {"report_sha256", "report-summary"}, {"quality_generation", 1},
        {"quality_report_schema_version", "2"}, {"issue_summary", jsSummaryPreview}};
    auto fnIssue = [](const std::string &strId, const std::string &strRule) {
        return sp::Json{{"issue_id", strId}, {"rule", strRule}, {"severity", "P1"},
                        {"reason", "问题" + strId}, {"stream", "arm/left"}};
    };
    const sp::Json jsMustIssues = sp::Json::array({fnIssue("i-1", "MM-T01"),
                                                   fnIssue("i-2", "R01")});
    const sp::Json jsSummary = jsSummaryPreview;
    fixture.put(strFlowKey,
        {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
         {"state", "QC_RUNNING"}, {"revision", 4}, {"round", 1}, {"attempt", 1},
         {"generation", 1}, {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
         {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
         {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
         {"submission_id", "submission-summary"}, {"annotation_digest", "ann-summary"},
         {"task_id", strTaskId}, {"submitted_episode", sp::Json::object()}});
    fixture.put(keyConversion(strTaskId),
                {{"task_id", strTaskId}, {"project_id", kProject},
                 {"source_package_id", strPackage}, {"state", "SUCCEEDED"},
                 {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                                 {"workflow_round", uint64_t{1}}}},
                 {"quality_result", {{"decision", "REVIEW"}, {"issues", jsMustIssues},
                                     {"issue_summary", jsSummary},
                                     {"must_handle_ids", sp::Json::array({"i-1", "i-2"})},
                                     {"issues_truncated", false}, {"qc_ref", jsQcRef}}}});
    {
        const auto optTask = fixture.m_pMeta->getConversion(strTaskId);
        check(optTask.has_value(), "流转投影：任务记录存在");
        std::vector<MetaState::RawWrite> vWrites;
        workflow::appendTaskState(*fixture.m_pMeta,
                                  sp::parseJsonStrict(optTask.value_or("{}"), "task"),
                                  vWrites);
        check(fixture.m_pMeta->applyBatch(vWrites), "流转投影：质量结果落盘");
    }
    const sp::Json jsFlow = workflow::read(*fixture.m_pMeta, strFlowKey);
    check(jsFlow.value("state", "") == "AWAITING_REVIEW" &&
              jsFlow.value("issue_summary", sp::Json::object()) == jsSummary &&
              jsFlow.value("must_handle_issues", sp::Json::array()).size() == 2 &&
              jsFlow.value("must_handle_ids", sp::Json::array()).size() == 2 &&
              !jsFlow.value("issues_truncated", true) && !jsFlow.contains("issues"),
          "流转投影：只写摘要与需处理子集，不写完整问题（got " + jsFlow.dump() + "）");
    check(jsFlow.dump().size() < 4096, "流转投影：流转体积不随问题总数增长");
    check(jsFlow.value("qc_ref", sp::Json::object())
                  .value("issue_summary", sp::Json::object()) == jsSummary,
          "流转投影：qc_ref 带问题摘要");
    const int64_t i64Revision = jsFlow.value("revision", 1);
    const auto fnSeedLease = [&] {
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = kProject;
        episode.m_strPackageId = strPackage;
        episode.m_u64EpisodeIndex = 0;
        episode.m_u64PublishedVersion = 1;
        episode.m_strLeaseUserId = fixture.m_strUser;
        episode.m_strLeasePurpose = "review";
        episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
        episode.i64LeaseExpiresMs = kNow + 60000;
        (void)fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
            keyAnnotationEpisode(kProject, strPackage, 0), encodeAnnotationEpisode(episode));
    };
    fnSeedLease();
    auto fnReview = [&](const sp::Json &jsResolutions, const sp::Json &jsRuleResolutions,
                        const std::string &strKey) {
        sp::Json jsInput = {{"package_id", strPackage}, {"episode_index", 0},
            {"expected_revision", i64Revision}, {"round", 1}, {"generation", 1},
            {"qc_ref", jsQcRef}, {"lease_token", strLeaseToken},
            {"decision", "ACCEPT"}, {"reason", "复核通过"},
            {"event_confirmations", sp::Json::array()}};
        if (!jsResolutions.is_null()) jsInput["issue_resolutions"] = jsResolutions;
        if (!jsRuleResolutions.is_null()) jsInput["rule_resolutions"] = jsRuleResolutions;
        sp::Json jsCommand = fixture.commandNew("review", strKey, jsInput);
        jsCommand["quality_interpretation_version"] = uint64_t{2};
        jsCommand["review_evidence_set_known"] = true;
        return fixture.apply(jsCommand);
    };
    const auto fnResolutionFor = [](const std::string &strId) {
        return sp::Json{{"issue_id", strId}, {"status", "verified"},
                        {"reason", "已对照画面核实"}};
    };
    const sp::Json jsRulesOk = sp::Json::array(
        {{{"rule", "MM-T01"}, {"status", "verified"}, {"reason", "已核实"}},
         {{"rule", "R01"}, {"status", "false_positive"}, {"reason", "误报"}}});
    const sp::Json jsReviewOk =
        fnReview(sp::Json::array({fnResolutionFor("i-1"), fnResolutionFor("i-2")}),
                 jsRulesOk, "summary-review-ok");
    check(jsReviewOk.value("ok", false),
          "流转投影：逐条 + 按规则批量处置通过（got " + jsReviewOk.dump() + "）");
    check(workflow::read(*fixture.m_pMeta, strFlowKey).value("state", "") == "APPROVED",
          "流转投影：审核通过写入 APPROVED");
    auto fnReseed = [&] {
        fixture.put(strFlowKey,
            {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
             {"state", "AWAITING_REVIEW"}, {"revision", i64Revision}, {"round", 1},
             {"attempt", 1}, {"generation", 1},
             {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
             {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
             {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
             {"submission_id", "submission-summary"}, {"annotation_digest", "ann-summary"},
             {"task_id", strTaskId}, {"qc_ref", jsQcRef}, {"machine_decision", "REVIEW"},
             {"issue_summary", jsSummary}, {"must_handle_issues", jsMustIssues},
             {"must_handle_ids", sp::Json::array({"i-1", "i-2"})},
             {"issues_truncated", false}, {"coverage", sp::Json::array()},
             {"training_blockers", sp::Json::array()},
             {"submitted_episode", sp::Json::object()}});
        fnSeedLease();
    };
    auto fnExpectFail = [&](const sp::Json &jsResolutions, const sp::Json &jsRules,
                            const std::string &strKey, const std::string &strWhat) {
        fnReseed();
        const sp::Json jsResult = fnReview(jsResolutions, jsRules, strKey);
        check(!jsResult.value("ok", true) && jsResult.value("code", "") == "invalid_request",
              "流转投影：" + strWhat + "（got " + jsResult.dump() + "）");
    };
    fnExpectFail(sp::Json::array({fnResolutionFor("i-1")}), jsRulesOk,
                 "summary-review-missing-issue", "缺少某条需处理问题拒绝");
    fnExpectFail(sp::Json::array({fnResolutionFor("i-1"), fnResolutionFor("i-2"),
                                  fnResolutionFor("i-3")}),
                 jsRulesOk, "summary-review-extra-issue", "多余的逐条确认拒绝");
    fnExpectFail(sp::Json::array({fnResolutionFor("i-1"), fnResolutionFor("i-2")}),
                 sp::Json::array({{{"rule", "MM-T01"}, {"status", "verified"},
                                   {"reason", "已核实"}}}),
                 "summary-review-missing-rule", "缺少某条规则批量确认拒绝");
    fnExpectFail(sp::Json::array({fnResolutionFor("i-1"), fnResolutionFor("i-2")}),
                 sp::Json::array({{{"rule", "MM-T01"}, {"status", "verified"},
                                   {"reason", "已核实"}},
                                  {{"rule", "R01"}, {"status", "verified"},
                                   {"reason", "已核实"}},
                                  {{"rule", "R09"}, {"status", "verified"},
                                   {"reason", "多余"}}}),
                 "summary-review-extra-rule", "多余规则确认拒绝");
    fnExpectFail(sp::Json::array({fnResolutionFor("i-1"), fnResolutionFor("i-2")}),
                 sp::Json::array({{{"rule", "MM-T01"}, {"status", "accepted_limitation"},
                                   {"reason", "x"}},
                                  {{"rule", "R01"}, {"status", "verified"},
                                   {"reason", "已核实"}}}),
                 "summary-review-batch-status", "批量状态非法拒绝");
    // 截断场景：未内联的需处理 ID 不能评估可接受限制。
    {
        fnReseed();
        sp::Json jsIds = sp::Json::array();
        for (int n = 0; n < 300; ++n) jsIds.push_back("i-" + std::to_string(n));
        sp::Json jsFlowNow = workflow::read(*fixture.m_pMeta, strFlowKey);
        jsFlowNow["must_handle_issues"] =
            sp::Json::array({fnIssue("i-0", "MM-T01"), fnIssue("i-1", "R01")});
        jsFlowNow["must_handle_ids"] = jsIds;
        jsFlowNow["issues_truncated"] = true;
        jsFlowNow["issue_summary"] = {{"count", 300}, {"must_handle_count", 300},
                                      {"by_rule", {{"MM-T01", 1}, {"R01", 1}}},
                                      {"id_digest", std::string(64, 'b')}};
        fixture.put(strFlowKey, jsFlowNow);
        sp::Json jsResolutions = sp::Json::array(
            {{{"issue_id", "i-0"}, {"status", "accepted_limitation"},
              {"reason", "该问题未内联"}}});
        for (int n = 1; n < 300; ++n)
            jsResolutions.push_back(fnResolutionFor("i-" + std::to_string(n)));
        const sp::Json jsRules = sp::Json::array(
            {{{"rule", "MM-T01"}, {"status", "verified"}, {"reason", "已核实"}},
             {{"rule", "R01"}, {"status", "verified"}, {"reason", "已核实"}}});
        const sp::Json jsResult = fnReview(jsResolutions, jsRules, "summary-review-truncated");
        check(jsResult.value("code", "") == "invalid_request",
              "流转投影：截断时未内联问题不能评估可接受限制（got " +
                  jsResult.dump() + "）");
    }
}

// 解释版本隔离：缺失字段的旧命令必须按旧语义重放。
void testInterpretationVersionCompat(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "interpretation-compat");
    WorkflowFixture fixture(pathRoot / "interpretation-compat");
    const std::string strPackage = "interpretation-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    auto fnSeedRetry = [&](const std::string &strTaskId) {
        fixture.put(strFlowKey,
            {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
             {"state", "QC_FAILED"}, {"revision", 5}, {"round", 1}, {"attempt", 1},
             {"submission_id", "submission-version"}, {"task_id", strTaskId},
             {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
             {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
             {"quality_report_schema_version", "2"}, {"generation", 3}});
        fixture.put(keyConversion(strTaskId),
            {{"task_id", strTaskId}, {"project_id", kProject},
             {"source_package_id", strPackage}, {"state", "FAILED"},
             {"quality_generation", 3}, {"quality_attempt", 1},
             {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                             {"workflow_round", uint64_t{1}}}}});
    };
    auto fnRetryInput = [&] {
        return sp::Json{{"package_id", strPackage}, {"episode_index", 0},
                        {"expected_revision", 5}, {"round", 1}, {"reason", "重试"}};
    };
    // 旧命令（无解释版本）：旧任务 ID 公式，不写新代次字段。
    fnSeedRetry("task-v1");
    sp::Json jsV1Command = fixture.commandNew("retry", "retry-v1", fnRetryInput());
    jsV1Command.erase("quality_interpretation_version");
    const sp::Json jsV1 = fixture.apply(jsV1Command);
    check(jsV1.value("ok", false), "解释版本：旧命令 retry 成功（" + jsV1.dump() + "）");
    const sp::Json jsFlowV1 = workflow::read(*fixture.m_pMeta, strFlowKey);
    check(jsFlowV1.value("task_id", "") ==
              sp::sha256Hex("submission-version/qc/2").substr(0, 32),
          "解释版本：旧命令 retry 用旧任务 ID 公式（got " +
              jsFlowV1.value("task_id", "") + "）");
    // 新命令：代次公式 + quality_generation/attempt。
    fnSeedRetry("task-v2");
    sp::Json jsV2Command = fixture.commandNew("retry", "retry-v2", fnRetryInput());
    jsV2Command["quality_interpretation_version"] = uint64_t{2};
    check(fixture.apply(jsV2Command).value("ok", false), "解释版本：新命令 retry 成功");
    const sp::Json jsFlowV2 = workflow::read(*fixture.m_pMeta, strFlowKey);
    const std::string strV2TaskId = sp::sha256Hex("submission-version/qc/3/2").substr(0, 32);
    check(jsFlowV2.value("task_id", "") == strV2TaskId &&
              workflow::read(*fixture.m_pMeta, keyConversion(strV2TaskId))
                      .value("quality_generation", 0ULL) == 3ULL &&
              workflow::read(*fixture.m_pMeta, keyConversion(strV2TaskId))
                      .value("quality_attempt", 0ULL) == 2ULL,
          "解释版本：新命令写代次与尝试");
    // 解释版本只有非负整数 1/2 合法：字符串、布尔、null、负数与浮点必须确定性拒绝，
    // 不能在 apply 内抛异常（抛异常会中断整条日志重放而不是拒绝这一条命令）。
    {
        struct BadVersion {
            const char *m_szName;
            sp::Json m_jsValue;
        };
        const BadVersion vBad[] = {
            {"string", sp::Json("2")},
            {"bool", sp::Json(true)},
            {"null", sp::Json()},
            {"negative", sp::Json(-1)},
            {"float", sp::Json(2.0)},
            {"too_big", sp::Json(uint64_t{3})},
        };
        for (const BadVersion &bad : vBad) {
            fnSeedRetry("task-bad");  // 每条前重置流转，避免上一条的成功改写影响判定
            sp::Json jsCommand = fixture.commandNew("retry", "retry-bad", fnRetryInput());
            jsCommand["quality_interpretation_version"] = bad.m_jsValue;
            const sp::Json jsResult = fixture.apply(jsCommand);
            check(jsResult.value("code", "") == "invalid_request" &&
                      !jsResult.value("ok", true),
                  std::string("解释版本：") + bad.m_szName +
                      " 确定性拒绝（got " + jsResult.dump() + "）");
            // 拒绝不得落盘：流转仍是 seed 时的失败状态与旧任务 ID。
            const sp::Json jsFlowAfter = workflow::read(*fixture.m_pMeta, strFlowKey);
            check(jsFlowAfter.value("task_id", "") == "task-bad" &&
                      jsFlowAfter.value("state", "") == "QC_FAILED",
                  std::string("解释版本：") + bad.m_szName + " 拒绝后流转不变");
        }
    }
    // 旧命令 ACCEPT：不执行“只能确认”的新语义。
    const std::string strLeaseToken = "interpretation-lease";
    const sp::Json jsQcRef = {{"package_id", "qc-package"}, {"version", 1},
        {"report_sha256", "report-v"}, {"quality_report_schema_version", "2"}};
    auto fnSeedReview = [&] {
        fixture.put(strFlowKey,
            {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
             {"state", "AWAITING_REVIEW"}, {"revision", 9}, {"round", 1}, {"attempt", 1},
             {"generation", 3}, {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
             {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
             {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
             {"submission_id", "submission-version"}, {"annotation_digest", "ann-v"},
             {"task_id", "task-v2"}, {"qc_ref", jsQcRef},
             {"machine_decision", "REVIEW"},
             {"issues", sp::Json::array({{{"issue_id", "i-1"}, {"rule", "R22"},
                                          {"severity", "P2"}, {"reason", "x"}}})},
             {"submitted_episode", sp::Json::object()}});
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = kProject;
        episode.m_strPackageId = strPackage;
        episode.m_u64EpisodeIndex = 0;
        episode.m_u64PublishedVersion = 1;
        episode.m_strLeaseUserId = fixture.m_strUser;
        episode.m_strLeasePurpose = "review";
        episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
        episode.i64LeaseExpiresMs = kNow + 60000;
        (void)fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
            keyAnnotationEpisode(kProject, strPackage, 0), encodeAnnotationEpisode(episode));
    };
    auto fnReviewInput = [&](const std::string &strSemantic) {
        return sp::Json{{"package_id", strPackage}, {"episode_index", 0},
            {"expected_revision", 9}, {"round", 1}, {"generation", 3},
            {"qc_ref", jsQcRef}, {"lease_token", strLeaseToken},
            {"decision", "ACCEPT"}, {"reason", "复核通过"},
            {"issue_resolutions",
             sp::Json::array({{{"issue_id", "i-1"}, {"status", "verified"},
                               {"reason", "已核实"}}})},
            {"event_confirmations",
             sp::Json::array({{{"event_id", "e-1"}, {"semantic_status", strSemantic},
                               {"start_status", "rejected"}, {"end_status", "confirmed"},
                               {"arm_status", "confirmed"},
                               {"evidence_ids", sp::Json::array()}, {"reason", "对不齐"}}})}};
    };
    fnSeedReview();
    sp::Json jsOldCommand = fixture.commandNew("review", "review-old", fnReviewInput("rejected"));
    jsOldCommand.erase("quality_interpretation_version");
    const sp::Json jsOldAccept = fixture.apply(jsOldCommand);
    check(jsOldAccept.value("ok", false),
          "解释版本：旧命令 ACCEPT 允许旧语义状态（got " + jsOldAccept.dump() + "）");
    fnSeedReview();
    sp::Json jsNewCommand =
        fixture.commandNew("review", "review-new", fnReviewInput("rejected"));
    jsNewCommand["quality_interpretation_version"] = uint64_t{2};
    const sp::Json jsNewAccept = fixture.apply(jsNewCommand);
    check(jsNewAccept.value("code", "") == "invalid_request" &&
              jsNewAccept.value("message", "").find("RETURN_FOR_EDIT") != std::string::npos,
          "解释版本：新命令 ACCEPT 拒绝旧语义状态（got " + jsNewAccept.dump() + "）");
}

// >5000 需处理问题：不可重试，流转进入待确认；上限内行为不变。
void testIssueLimitNotRetryable(const fs::path &pathRoot) {
    auto fnIssue = [](int nIndex) {
        return sp::Json{{"rule", "R01"}, {"severity", "P1"}, {"reason", "x"},
                        {"stream", "arm/left"}, {"issue_id", "i-" + std::to_string(nIndex)},
                        {"must_handle", true}};
    };
    sp::Json jsTooMany = sp::Json::array();
    for (int n = 0; n < 5001; ++n) jsTooMany.push_back(fnIssue(n));
    const workflow::MmIssueDigest digest = workflow::summarizeMmIssues(jsTooMany);
    check(digest.m_bExceedsReviewLimit && digest.m_u64MustHandleCount == 5001,
          "审核上限：5001 条需处理问题标记超限");
    // apply 投影：FAILED + 专用错误码 → NEEDS_CONFIRMATION + 不可重试标记。
    fs::remove_all(pathRoot / "issue-limit");
    WorkflowFixture fixture(pathRoot / "issue-limit");
    const std::string strPackage = "issue-limit-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    fixture.put(strFlowKey, {{"project_id", kProject}, {"package_id", strPackage},
                             {"episode_index", 0}, {"state", "QC_RUNNING"},
                             {"revision", 4}, {"round", 1},
                             {"task_id", "task-limit"}});
    fixture.put(keyConversion("task-limit"),
                {{"task_id", "task-limit"}, {"project_id", kProject},
                 {"source_package_id", strPackage}, {"state", "FAILED"},
                 {"error_code", "quality_issues_exceed_review_limit"},
                 {"error", "需人工处理的问题超过审核上限"},
                 {"parameters", {{"workflow_round", 1},
                                 {"episodes", sp::Json::array({uint64_t{0}})}}}});
    {
        const auto optTask = fixture.m_pMeta->getConversion("task-limit");
        std::vector<MetaState::RawWrite> vWrites;
        workflow::appendTaskState(*fixture.m_pMeta,
                                  sp::parseJsonStrict(optTask.value_or("{}"), "task"), vWrites);
        check(fixture.m_pMeta->applyBatch(vWrites), "审核上限：状态投影落盘");
    }
    const sp::Json jsFlow = workflow::read(*fixture.m_pMeta, strFlowKey);
    check(jsFlow.value("state", "") == "NEEDS_CONFIRMATION" &&
              jsFlow.value("error_code", "") == "quality_issues_exceed_review_limit" &&
              jsFlow.value("quality_issue_set_not_retryable", false),
          "审核上限：进入待人工确认并标记不可重试（got " + jsFlow.dump() + "）");
    auto fnInput = [&] {
        return sp::Json{{"package_id", strPackage}, {"episode_index", 0},
                        {"expected_revision", 5}, {"round", 1}, {"reason", "重试"}};
    };
    const sp::Json jsRetry = fixture.apply(fixture.commandNew("retry", "retry-limit", fnInput()));
    check(jsRetry.value("code", "") == "quality_issue_set_not_retryable",
          "审核上限：retry 返回不可重试错误码（got " + jsRetry.dump() + "）");
    const sp::Json jsRestore =
        fixture.apply(fixture.commandNew("restore", "restore-limit", fnInput()));
    check(jsRestore.value("code", "") == "quality_issue_set_not_retryable",
          "审核上限：restore 同样返回不可重试错误码");
}

// 超限标记的最小 apply 级回归：标记为 JSON 布尔 true 时把精确错误码复制进任务记录，
// 标记缺省时旧形状逐字节不变；取消裁决优先于该复制。
void testIssueLimitMarkerCopiesTaskCode(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "issue-limit-marker");
    DistributedEngine engine(workflowConfig(pathRoot / "issue-limit-marker"),
                             manualMetricsComponentsForTest());
    if (!engine.start()) {
        check(false, "超限标记：引擎启动");
        return;
    }
    waitEngineLeader(engine, "超限标记");
    MetaState *pMeta = metaStateForTest(engine);
    const std::string strPackage = "marker-package";
    const std::string strTaskId = "task-marker";
    const int64_t i64NowMs = 1780000000000;
    // 取消裁决只看转换任务记录上的 cancel_requested；这里显式启用该能力并当场复核。
    const sp::Json jsEnable =
        applied(applyCommandForTest(engine, cmd::encodeEnableConversionCancelResolution(true)));
    check(jsEnable.value("ok", false) &&
              jsEnable.value("response", sp::Json::object()).value("enabled", false),
          "超限标记：启用取消裁决 apply 成功（got " + jsEnable.dump() + "）");
    check(engine.conversionCancelResolutionEnabled(),
          "超限标记：conversionCancelResolutionEnabled() 确认已启用");
    auto fnTaskJson = [&](const std::string &strState) {
        return sp::Json{{"task_id", strTaskId}, {"project_id", kProject},
                        {"source_package_id", strPackage}, {"state", strState},
                        {"worker_id", "worker-marker"},
                        {"error_code", "quality_issues_exceed_review_limit"},
                        {"error", "需人工处理的问题超过审核上限"},
                        {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                                        {"workflow_round", uint64_t{1}}}}};
    };
    // 取消请求必须落在**转换任务记录**上（keyConversion），不是流转记录。
    auto fnSeed = [&](bool bCancelRequested) {
        sp::Json jsTask = {{"task_id", strTaskId},
                           {"project_id", kProject},
                           {"source_package_id", strPackage},
                           {"state", "RUNNING"},
                           {"worker_id", "worker-marker"},
                           {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                                           {"workflow_round", uint64_t{1}}}}};
        if (bCancelRequested) jsTask["cancel_requested"] = true;
        check(pMeta->putGeneric(MetaState::cfMeta(), keyConversion(strTaskId),
                                sp::dumpJson(jsTask)),
              "超限标记：写入任务前置记录");
        check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, strPackage, 0),
                                sp::dumpJson({{"project_id", kProject},
                                              {"package_id", strPackage},
                                              {"episode_index", 0},
                                              {"state", "QC_RUNNING"},
                                              {"revision", 3}, {"round", 1},
                                              {"task_id", strTaskId}})),
              "超限标记：写入流转前置记录");
    };
    // 1) 标记 true：任务记录得到精确 error_code，流转按既有投影进入待确认 + 不可重试。
    {
        fnSeed(false);
        const sp::Json jsApplied = applied(applyCommandForTest(
            engine, cmd::encodeTransitionConversion(kProject, strTaskId,
                                                    sp::dumpJson(fnTaskJson("FAILED")),
                                                    false, -1, std::string(), i64NowMs,
                                                    false, true)));
        check(jsApplied.value("ok", false) == true, "超限标记：true 命令成功 apply");
        const auto optTask = pMeta->getConversion(strTaskId);
        const sp::Json jsTask = optTask.has_value() ? sp::parseJsonStrict(*optTask, "task")
                                                    : sp::Json::object();
        check(jsTask.value("state", std::string()) == "FAILED" &&
                  jsTask.value("error_code", std::string()) ==
                      "quality_issues_exceed_review_limit",
              "超限标记：true 时任务记录复制精确错误码（got " + jsTask.dump() + "）");
        const sp::Json jsFlow = workflow::read(*pMeta, workflow::key(kProject, strPackage, 0));
        check(jsFlow.value("state", "") == "NEEDS_CONFIRMATION" &&
                  jsFlow.value("quality_issue_set_not_retryable", false),
              "超限标记：流转按既有投影进入待确认（got " + jsFlow.dump() + "）");
    }
    // 2) 标记缺省（旧命令）：任务记录不带 error_code，流转保持旧形状（QC_FAILED、无标记）。
    {
        fnSeed(false);
        const sp::Json jsApplied = applied(applyCommandForTest(
            engine, cmd::encodeTransitionConversion(kProject, strTaskId,
                                                    sp::dumpJson(fnTaskJson("FAILED")),
                                                    false, -1, std::string(), i64NowMs,
                                                    false, false)));
        check(jsApplied.value("ok", false) == true, "超限标记：缺省标记命令成功 apply");
        const auto optTask = pMeta->getConversion(strTaskId);
        const sp::Json jsTask = optTask.has_value() ? sp::parseJsonStrict(*optTask, "task")
                                                    : sp::Json::object();
        check(jsTask.value("state", std::string()) == "FAILED" &&
                  !jsTask.contains("error_code"),
              "超限标记：缺省时不复制错误码（got " + jsTask.dump() + "）");
        const sp::Json jsFlow = workflow::read(*pMeta, workflow::key(kProject, strPackage, 0));
        check(jsFlow.value("state", "") == "QC_FAILED" &&
                  !jsFlow.contains("error_code") &&
                  !jsFlow.value("quality_issue_set_not_retryable", false),
              "超限标记：缺省时流转保持旧形状 QC_FAILED 且无错误码/标记（got " +
                  jsFlow.dump() + "）");
    }
    // 3) 任务记录已请求取消：取消裁决优先，任务落 CANCELED，不复制超限错误码；
    //    流转走既有旧路径得到 QC_FAILED（含 error 但无 error_code），不带不可重试标记。
    {
        fnSeed(true);
        const sp::Json jsApplied = applied(applyCommandForTest(
            engine, cmd::encodeTransitionConversion(kProject, strTaskId,
                                                    sp::dumpJson(fnTaskJson("FAILED")),
                                                    false, -1, std::string(), i64NowMs,
                                                    false, true)));
        check(jsApplied.value("ok", false) == true, "超限标记：取消场景命令成功 apply");
        const auto optTask = pMeta->getConversion(strTaskId);
        const sp::Json jsTask = optTask.has_value() ? sp::parseJsonStrict(*optTask, "task")
                                                    : sp::Json::object();
        check(jsTask.value("state", std::string()) == "CANCELED" &&
                  !jsTask.contains("error_code"),
              "超限标记：取消优先且不复制错误码（got " + jsTask.dump() + "）");
        const sp::Json jsFlow = workflow::read(*pMeta, workflow::key(kProject, strPackage, 0));
        check(jsFlow.value("state", "") == "QC_FAILED" &&
                  !jsFlow.contains("error_code") &&
                  !jsFlow.value("quality_issue_set_not_retryable", false),
              "超限标记：取消时流转按旧路径为 QC_FAILED 且无超限标记（got " +
                  jsFlow.dump() + "）");
    }
    engine.stop();
}

// 指标只在 Leader 计数：复检首次提交 +1，幂等重放不重复。
void testLeaderMetricCounting(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "leader-metrics");
    DistributedEngine engine(workflowConfig(pathRoot / "leader-metrics"),
                             manualMetricsComponentsForTest());
    check(engine.start(), "指标：引擎启动");
    waitEngineLeader(engine, "指标");
    MetaState *pMeta = metaStateForTest(engine);
    const std::string strPackage = "leader-metric-package";
    sp::Json jsFlow = {{"project_id", kProject}, {"package_id", strPackage},
        {"episode_index", 0}, {"state", "AWAITING_REVIEW"}, {"revision", 7},
        {"round", 1}, {"attempt", 1}, {"submission_id", "submission-metric"},
        {"annotation_digest", "ann-metric"}, {"task_id", "task-metric"},
        {"qc_ref", {{"package_id", "qc-package"}, {"version", 1},
                    {"report_sha256", "report-metric"}}},
        {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
        {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
        {"quality_report_schema_version", "2"}, {"generation", 1},
        {"machine_decision", "REVIEW"}};
    check(pMeta->putProject(kProject, sp::dumpJson({{"project_id", kProject},
                                                    {"project_name", "workflow"}})),
          "指标：项目");
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::kFeature,
                            sp::dumpJson({{"enabled", true}})), "指标：启用");
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, strPackage, 0),
                            sp::dumpJson(jsFlow)), "指标：流转");
    check(pMeta->putGeneric(MetaState::cfMeta(), keyConversion("task-metric"),
                            sp::dumpJson({{"task_id", "task-metric"},
                                          {"project_id", kProject},
                                          {"source_package_id", strPackage},
                                          {"state", "SUCCEEDED"},
                                          {"quality_generation", 1},
                                          {"quality_attempt", 1},
                                          {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                                                          {"workflow_round", uint64_t{1}}}}})),
          "指标：任务");
    const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    const std::string strUser = "metric-admin";
    const auto pairSession =
        seedAdminAndSession(engine, strUser, strUser, i64NowMs, i64NowMs + 3600000);
    const std::string strSession = pairSession.second;
    check(pairSession.first == strUser && !strSession.empty(), "指标：管理员会话");
    const sp::Json jsInput = {{"package_id", strPackage}, {"episode_index", 0},
        {"expected_revision", 7}, {"qc_ref", jsFlow["qc_ref"]}, {"reason", "重新检查"}};
    const int64_t i64Before = metricCounter("sp_quality_recheck_total");
    const EngineResult resFirst = engine.workflowRequest(
        kProject, strUser, strSession, "recheck", jsInput, "metric-recheck-1");
    // 标记只在外层 envelope（Leader 内部消费后丢弃），业务正文不得带它：带进正文会进入
    // 幂等记录，重放时被当成又一次新建复检而重复计数。
    check(resFirst.m_nStatus == 200 && !resFirst.m_jsBody.contains("recheck_created"),
          "指标：业务正文不含 recheck_created（got " + resFirst.m_jsBody.dump() + "）");
    check(metricCounter("sp_quality_recheck_total") == i64Before + 1,
          "指标：Leader 首次复检计一次");
    const EngineResult resReplay = engine.workflowRequest(
        kProject, strUser, strSession, "recheck", jsInput, "metric-recheck-1");
    check(resReplay.m_nStatus == 200 &&
              metricCounter("sp_quality_recheck_total") == i64Before + 1,
          "指标：幂等重放不重复计数");
    // 重放回放的业务正文与首次完全一致：envelope 标记不得渗进 response。
    check(resReplay.m_jsBody == resFirst.m_jsBody,
          "指标：重放业务正文与首次一致（不含任何执行标记）");
    // 并发同键：两条请求同步起跑并交错，只有一条真正创建复检，指标只加一次。
    //
    // 顺序重放只能证明“重放不计数”；这里用两个线程加起跑栅栏制造真实并发交错，
    // 覆盖“两条都在提交前看不到对方”的窗口。
    {
        const int64_t i64BeforeConcurrent = metricCounter("sp_quality_recheck_total");
        std::atomic<int> nReady{0};
        std::atomic<bool> bGo{false};
        EngineResult resThreadA;
        EngineResult resThreadB;
        // 并发用例必须从**有效流转**整体重建再起跑：前一条 recheck 已推进 revision 并改写了
        // qc_ref，直接复用 jsInput 会让两路先在乐观并发或 qc_stale 上失败，根本走不到
        // “同键并发只建一条复检”。这里把流转复位到与 jsFlow 相同的内容（含原始 qc_ref），
        // 使 expected_revision 与 qc_ref 同时与流转一致。
        check(pMeta->putGeneric(MetaState::cfMeta(),
                                workflow::key(kProject, strPackage, 0), sp::dumpJson(jsFlow)),
              "指标：并发前复位流转");
        sp::Json jsRaceInput = jsInput;
        jsRaceInput["expected_revision"] =
            workflow::read(*pMeta, workflow::key(kProject, strPackage, 0)).value("revision", 0);
        auto fnRace = [&](EngineResult &resOut) {
            nReady.fetch_add(1);
            while (!bGo.load()) std::this_thread::yield();
            resOut = engine.workflowRequest(kProject, strUser, strSession, "recheck",
                                            jsRaceInput, "metric-recheck-2");
        };
        std::thread threadA(fnRace, std::ref(resThreadA));
        std::thread threadB(fnRace, std::ref(resThreadB));
        while (nReady.load() < 2) std::this_thread::yield();
        bGo.store(true);
        threadA.join();
        threadB.join();
        const int64_t i64Delta =
            metricCounter("sp_quality_recheck_total") - i64BeforeConcurrent;
        check(resThreadA.m_nStatus == 200 && resThreadB.m_nStatus == 200 && i64Delta == 1,
              "指标：同键并发只有一条创建复检（counted " + std::to_string(i64Delta) +
                  ", A=" + std::to_string(resThreadA.m_nStatus) +
                  ", B=" + std::to_string(resThreadB.m_nStatus) + "）");
        // race 两路是**不同幂等键、不同次执行**，正文不能与前面的顺序用例全量比较：
        // 业务正文就是流转本身，每次 apply 都会写 updated_at 与 last_action.created_at
        // （engine_workflow.cpp:2387-2389），逐字节相等永远不成立。
        // 这里只断言两路正文彼此相同（同键同输入必须得到同一形态），且都不带执行标记：
        // 标记被 Leader 内层消费后丢弃，不应出现在任何一路的业务响应里。
        check(resThreadA.m_jsBody == resThreadB.m_jsBody &&
                  !resThreadA.m_jsBody.contains("recheck_created") &&
                  !resThreadB.m_jsBody.contains("recheck_created") &&
                  !resThreadA.m_jsBody.contains("first_execution") &&
                  !resThreadB.m_jsBody.contains("first_execution"),
              "指标：并发两路正文一致且不含执行标记（A=" +
                  resThreadA.m_jsBody.dump().substr(0, 200) +
                  ", B=" + resThreadB.m_jsBody.dump().substr(0, 200) + "）");
    }
    // Follower / 直 apply：同一命令直接投喂 apply 不计指标（只有 Leader 请求路径计数）。
    {
        const int64_t i64BeforeApply = metricCounter("sp_quality_recheck_total");
        // 用与 Leader 同一构造的命令形状直投 apply：Follower 重放走的就是这条。
        const sp::Json jsCmd = {{"op", "quality_workflow"}, {"cv", 9},
                                {"operation", "recheck"}, {"project_id", kProject},
                                {"actor_id", strUser}, {"session_digest", strSession},
                                {"input", jsInput}, {"now_ms", i64NowMs},
                                {"created_at", "2026-05-28T00:00:00Z"},
                                {"idempotency_tenant", kProject},
                                {"idempotency_key", "follower-replay-metric"},
                                {"idempotency_fingerprint", sp::sha256Hex(sp::dumpJson(jsInput))},
                                {"idempotency_status", 200},
                                {"idempotency_created_at_ms", i64NowMs},
                                {"quality_interpretation_version", uint64_t{2}}};
        // 前一条 race 已把流转推进到 revision 8 并清掉 qc_ref；沿用 jsInput 的
        // expected_revision=7 与旧 qc_ref 会让 apply 停在乐观并发/qc_stale 上。那样这条
        // 断言只能证明"失败也不加计"，证明不了"成功执行也不加计"。
        // 先把流转整体复位到 jsFlow（含原始 qc_ref、与 jsInput.expected_revision 一致），
        // 让直投的是一次**会成功**的 apply。
        check(pMeta->putGeneric(MetaState::cfMeta(),
                                workflow::key(kProject, strPackage, 0), sp::dumpJson(jsFlow)),
              "指标：直投前复位流转");
        const sp::Json jsAppliedDirect = applied(applyCommandForTest(engine, sp::dumpJson(jsCmd), 9001));
        check(jsAppliedDirect.value("ok", false) == true,
              "指标：直投 apply 真正执行成功（got " + jsAppliedDirect.dump().substr(0, 200) + "）");
        // 计数只在 Leader 请求路径发生；直投的 apply 结果里两个执行标记都在外层，
        // 业务正文（response）里都没有。
        check(jsAppliedDirect.value("first_execution", sp::Json()) == sp::Json(true) &&
                  jsAppliedDirect.value("recheck_created", sp::Json()) == sp::Json(true) &&
                  jsAppliedDirect.contains("response") &&
                  !jsAppliedDirect["response"].contains("first_execution") &&
                  !jsAppliedDirect["response"].contains("recheck_created"),
              "指标：直投外层带 first_execution/recheck_created，正文不带（got " +
                  jsAppliedDirect.dump().substr(0, 300) + "）");
        check(metricCounter("sp_quality_recheck_total") == i64BeforeApply,
              "指标：直投 apply 不计复检指标（got " +
                  std::to_string(metricCounter("sp_quality_recheck_total") -
                                 i64BeforeApply) + "）");
    }
    engine.stop();
}

// 迟到结果指标：apply 返回 late_result，Leader 完成回报路径计一次。
void testLateResultMetricLeader(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "late-metric");
    DistributedEngine engine(workflowConfig(pathRoot / "late-metric"),
                             manualMetricsComponentsForTest());
    check(engine.start(), "迟到指标：引擎启动");
    waitEngineLeader(engine, "迟到指标");
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->putProject(kProject, sp::dumpJson({{"project_id", kProject},
                                                    {"project_name", "workflow"}})),
          "迟到指标：项目");
    seedPublishedPackage(engine, kProject, "late-qc", "dev", "task");
    check(pMeta->putGeneric(MetaState::cfMeta(), keyConversion("late-task"),
                            sp::dumpJson({{"task_id", "late-task"},
                                          {"project_id", kProject},
                                          {"source_package_id", "late-source"},
                                          {"state", "RUNNING"},
                                          {"worker_id", "worker-late"},
                                          {"converter", "lerobot-event-qc"},
                                          {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                                                          {"workflow_round", uint64_t{1}}}}})),
          "迟到指标：任务");
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, "late-source", 0),
                            sp::dumpJson({{"project_id", kProject},
                                          {"package_id", "late-source"},
                                          {"episode_index", 0},
                                          {"state", "QC_RUNNING"},
                                          {"revision", 3}, {"round", 2},
                                          {"task_id", "new-task"}})),
          "迟到指标：更新的流转");
    const int64_t i64Before = metricCounter("sp_quality_late_result_total");
    const EngineResult res = engine.completeConversion(
        kProject, "late-task", "worker-late", "late-qc", 1, "conv");
    check(res.m_nStatus == 200, "迟到指标：完成回报提交成功（got " + res.m_jsBody.dump() + "）");
    check(metricCounter("sp_quality_late_result_total") == i64Before + 1,
          "迟到指标：Leader 完成回报路径计一次");
    // 迟到标记只在外层：HTTP 业务正文（即任务记录）里不得出现该键，否则会被写进
    // 幂等记录，重放时误判成又一次迟到结果。
    check(!res.m_jsBody.contains("late_result"),
          "迟到指标：业务正文不含 late_result（got " + res.m_jsBody.dump() + "）");
    const EngineResult resAgain = engine.completeConversion(
        kProject, "late-task", "worker-late", "late-qc", 1, "conv");
    check(resAgain.m_nStatus != 200 &&
              metricCounter("sp_quality_late_result_total") == i64Before + 1,
          "迟到指标：重复完成回报不计数");
    // 上面走的是 Leader 完成回报：核验抛错后任务以本地 FAILED 快照再提交一次 apply。
    // 真正**成功**的 apply 分支还没被钉住（appendTaskState 的迟到判定必须真的参与）：
    // 用直接投喂的 transition_conversion 走同一条 apply（不是 test-only mock），结果记录
    // 指向晚于自己的新任务，apply 仍要写盘（不能整体拒绝），只在外层回 late_result。
    {
        check(pMeta->putGeneric(MetaState::cfMeta(), workflow::key(kProject, "late-source", 0),
                                sp::dumpJson({{"project_id", kProject},
                                              {"package_id", "late-source"},
                                              {"episode_index", 0},
                                              {"state", "QC_RUNNING"},
                                              {"revision", 4}, {"round", 2},
                                              {"task_id", "new-task"}})),
              "迟到指标：直投前复位流转到新一轮");
        const sp::Json jsFlowNewer =
            workflow::read(*pMeta, workflow::key(kProject, "late-source", 0));
        // 前一轮 completeConversion 已把 late-task 落成 FAILED；直接把 FAILED 报成 FAILED 会被
        // 状态机按"终态不允许该流转"挡住（invalid_state），根本走不到 appendTaskState 的迟到
        // 分支。这里另建一个**独立的运行中旧任务**（同 project/round/episode，但 task_id 不同），
        // 既不依赖前序用例的残留记录，也让 RUNNING→FAILED 通过校验后真正覆盖迟到分支。
        const std::string strDirectTaskId = "late-direct-task";
        sp::Json jsTaskJson = {
            {"task_id", strDirectTaskId}, {"project_id", kProject},
            {"source_package_id", "late-source"},
            {"state", "RUNNING"}, {"worker_id", "worker-late"},
            {"parameters", {{"episodes", sp::Json::array({uint64_t{0}})},
                            {"workflow_round", uint64_t{1}}}}};
        check(pMeta->putGeneric(MetaState::cfMeta(), keyConversion(strDirectTaskId),
                                sp::dumpJson(jsTaskJson)),
              "迟到指标：直投使用独立的运行中旧任务");
        jsTaskJson["state"] = "FAILED";
        jsTaskJson["error"] = "late failure";
        const int64_t i64BeforeDirect = metricCounter("sp_quality_late_result_total");
        // apply 不读时钟；这里给确定性时刻，和相邻用例一致，避免跨节点文本分叉。
        const int64_t i64NowMs = 1780000000000;
        const sp::Json jsAppliedLate = applied(applyCommandForTest(
            engine,
            cmd::encodeTransitionConversion(kProject, strDirectTaskId, sp::dumpJson(jsTaskJson),
                                            false, -1, std::string(), i64NowMs, false, false)));
        check(jsAppliedLate.value("ok", false) == true &&
                  jsAppliedLate.value("late_result", sp::Json()) == sp::Json(true),
              "迟到指标：成功 apply 在外层回 late_result（got " +
                  jsAppliedLate.dump().substr(0, 200) + "）");
        check(jsAppliedLate.contains("response") &&
                  !jsAppliedLate["response"].contains("late_result"),
              "迟到指标：成功 apply 的业务正文不含 late_result");
        // 更晚的任务/轮次不被旧结果覆盖：流转仍指向新任务，状态与 qc_ref 一字不改。
        check(workflow::read(*pMeta, workflow::key(kProject, "late-source", 0)) == jsFlowNewer,
              "迟到指标：成功 apply 不覆盖新一轮流转");
        check(metricCounter("sp_quality_late_result_total") == i64BeforeDirect,
              "迟到指标：直接投喂的 apply 不计迟到指标（got " +
                  std::to_string(metricCounter("sp_quality_late_result_total") -
                                 i64BeforeDirect) + "）");
    }
    engine.stop();
}

// 非内联需处理问题的限制事实：Leader 冻结、apply 只读事实。
void testReviewIssueFacts(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "review-issue-facts");
    WorkflowFixture fixture(pathRoot / "review-issue-facts");
    const std::string strPackage = "review-facts-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    const std::string strLeaseToken = "review-facts-lease";
    const sp::Json jsQcRef = {{"package_id", "qc-package"}, {"version", 1},
        {"report_sha256", "report-facts"}, {"quality_generation", 1},
        {"quality_report_schema_version", "2"}};
    check(fixture.m_pMeta->putPackageVersion("qc-package", 1,
              sp::dumpJson({{"package_id", "qc-package"}, {"version", 1},
                            {"state", "PUBLISHED"}, {"created_at", "2026-05-28T00:00:00Z"},
                            {"manifest", {{"metadata", sp::Json::object()},
                                          {"entries",
                                           sp::Json::array({{{"path", "qc/evidence.mp4"},
                                                             {"role", "auxiliary"},
                                                             {"blob_id", "blob-evidence"}}})}}}})),
          "问题事实：质检版本");
    ObjectRecord evidence;
    evidence.m_strObjectId = "blob-evidence";
    evidence.m_strTenant = kProject;
    evidence.m_u64Size = 10;
    evidence.m_u32ChunkCount = 1;
    evidence.m_u64Version = 1;
    evidence.m_eState = ObjectState::kCommitted;
    evidence.i64CreatedAtMs = kNow;
    evidence.m_strSha256 = "sha-evidence";
    evidence.m_vChunks = {ChunkRef{0, "chunk-evidence", 10}};
    check(fixture.m_pMeta->putObject(evidence), "问题事实：证据对象");
    const sp::Json jsInline = sp::Json::array(
        {{{"issue_id", "i-0"}, {"rule", "MM-T01"}, {"severity", "P1"},
          {"reason", "问题0"}, {"stream", "arm/left"}, {"acceptable_limitation", true}}});
    auto fnSeed = [&] {
        fixture.put(strFlowKey,
            {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
             {"state", "AWAITING_REVIEW"}, {"revision", 6}, {"round", 1}, {"attempt", 1},
             {"generation", 1}, {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
             {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
             {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
             {"submission_id", "submission-facts"}, {"annotation_digest", "ann-facts"},
             {"task_id", "task-facts"}, {"qc_ref", jsQcRef},
             {"machine_decision", "REVIEW"}, {"must_handle_issues", jsInline},
             {"must_handle_ids", sp::Json::array({"i-0", "i-1"})},
             {"issues_truncated", true},
             {"issue_summary", {{"count", 2}, {"must_handle_count", 2},
                                {"by_rule", {{"MM-T01", 1}, {"R01", 1}}},
                                {"id_digest", std::string(64, 'c')}}},
             {"submitted_episode", sp::Json::object()}});
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = kProject;
        episode.m_strPackageId = strPackage;
        episode.m_u64EpisodeIndex = 0;
        episode.m_u64PublishedVersion = 1;
        episode.m_strLeaseUserId = fixture.m_strUser;
        episode.m_strLeasePurpose = "review";
        episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
        episode.i64LeaseExpiresMs = kNow + 60000;
        (void)fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
            keyAnnotationEpisode(kProject, strPackage, 0), encodeAnnotationEpisode(episode));
    };
    auto fnInput = [&] {
        return sp::Json{{"package_id", strPackage}, {"episode_index", 0},
            {"expected_revision", 6}, {"round", 1}, {"generation", 1},
            {"qc_ref", jsQcRef}, {"lease_token", strLeaseToken},
            {"decision", "ACCEPT"}, {"reason", "复核通过"},
            {"issue_resolutions", sp::Json::array(
                {{{"issue_id", "i-0"}, {"status", "verified"}, {"reason", "已核实"}},
                 {{"issue_id", "i-1"}, {"status", "accepted_limitation"},
                  {"reason", "遮挡导致不可见"},
                  {"window_us", sp::Json::array({uint64_t{0}, uint64_t{100000}})},
                  {"confirmed_facts", sp::Json::array({"画面被机械臂遮挡"})},
                  {"unknown_facts", sp::Json::array({"目标是否移动"})},
                  {"training_impact", "none"},
                  {"evidence", sp::Json::array({{{"blob_id", "blob-evidence"}}})}}})},
            {"rule_resolutions", sp::Json::array(
                {{{"rule", "MM-T01"}, {"status", "verified"}, {"reason", "已核实"}},
                 {{"rule", "R01"}, {"status", "verified"}, {"reason", "已核实"}}})},
            {"event_confirmations", sp::Json::array()}};
    };
    auto fnReview = [&](const std::string &strKey, const sp::Json &jsFacts) {
        fnSeed();
        sp::Json jsCommand = fixture.commandNew("review", strKey, fnInput());
        jsCommand["quality_interpretation_version"] = uint64_t{2};
        jsCommand["review_evidence_set_known"] = true;
        if (!jsFacts.is_null()) jsCommand["review_issue_facts"] = jsFacts;
        return fixture.apply(jsCommand);
    };
    const sp::Json jsNoFacts = fnReview("facts-missing", sp::Json());
    check(jsNoFacts.value("code", "") == "invalid_request" &&
              jsNoFacts.value("message", "").find("问题事实") != std::string::npos,
          "问题事实：缺少冻结事实拒绝（got " + jsNoFacts.dump() + "）");
    const sp::Json jsFactNotAllowed = fnReview(
        "facts-not-allowed",
        sp::Json::array({{{"issue_id", "i-1"}, {"rule", "R01"}, {"category", "quality"},
                          {"hard_reject", false}, {"acceptable_limitation", false}}}));
    check(jsFactNotAllowed.value("code", "") == "invalid_request",
          "问题事实：报告未标记可接受限制拒绝");
    const sp::Json jsFactHard = fnReview(
        "facts-hard",
        sp::Json::array({{{"issue_id", "i-1"}, {"rule", "R15"}, {"category", "hard_reject"},
                          {"hard_reject", true}, {"acceptable_limitation", true}}}));
    check(jsFactHard.value("code", "") == "invalid_request",
          "问题事实：硬拒绝事实不能作为限制");
    const sp::Json jsFactsOk = fnReview(
        "facts-ok",
        sp::Json::array({{{"issue_id", "i-1"}, {"rule", "R01"}, {"category", "quality"},
                          {"hard_reject", false}, {"acceptable_limitation", true}}}));
    check(jsFactsOk.value("ok", false),
          "问题事实：合法事实 + 证据通过（got " + jsFactsOk.dump() + "）");
}

void testMergedProjectionRecompute() {
    auto fnDetail = [](int64_t i64Start, int64_t i64End, const std::string &strReason) {
        sp::Json jsItem = {{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", strReason},
                           {"stream", "arm/left"},
                           {"window_us", sp::Json::array({i64Start, i64End})}};
        return jsItem;
    };
    auto fnMerge = [](const sp::Json &jsDetails) {
        // 按 Worker 口径构造期望内联：调用方给的 details 已可直接合并为一条。
        const int64_t i64Start = jsDetails[0]["window_us"][0].get<int64_t>();
        int64_t i64End = 0;
        for (const sp::Json &jsItem : jsDetails)
            i64End = std::max(i64End, jsItem["window_us"][1].get<int64_t>());
        sp::Json jsMerged = jsDetails[0];
        jsMerged["window_us"] = sp::Json::array({i64Start, i64End});
        jsMerged["merged_count"] = jsDetails.size();
        jsMerged["reason"] = jsDetails[0]["reason"].get<std::string>() + "（共 " +
                             std::to_string(jsDetails.size()) + " 处）";
        return jsMerged;
    };
    // 1) 连通判定用 running max：长窗口包住后续短窗口，不能被拆成两组。
    {
        const sp::Json jsDetails = sp::Json::array(
            {fnDetail(0, 10000000, "长窗口"), fnDetail(100, 200, "被包含"),
             fnDetail(500, 600, "被包含2")});
        const sp::Json jsReport = {{"issues_merged", true},
                                   {"issues", sp::Json::array({fnMerge(jsDetails)})}};
        const workflow::MmMergedCoverage coverage =
            workflow::validateMergedIssueProjection(jsReport, jsDetails);
        check(coverage.m_strError.empty() && coverage.m_u64GroupCount == 1 &&
                  coverage.m_u64MergedMemberCount == 3,
              "合并复算：running max 连通（got " + coverage.m_strError + "）");
    }
    // 2) 分组键不得因分隔符碰撞：rule="a|b" 与 rule="a"+severity="b" 是两组。
    {
        auto fnWith = [](const std::string &strRule, const std::string &strSeverity) {
            sp::Json jsItem = {{"rule", strRule}, {"severity", strSeverity}, {"reason", "r"},
                               {"stream", "arm/left"},
                               {"window_us", sp::Json::array({0, 1000})}};
            return jsItem;
        };
        const sp::Json jsDetails =
            sp::Json::array({fnWith("a|b", "P1"), fnWith("a", "b|P1")});
        // 两组各一条，不合并：期望内联与明细逐条相等。
        const sp::Json jsReport = {{"issues_merged", true}, {"issues", jsDetails}};
        const workflow::MmMergedCoverage coverage =
            workflow::validateMergedIssueProjection(jsReport, jsDetails);
        check(coverage.m_strError.empty() && coverage.m_u64GroupCount == 0,
              "合并复算：分组键结构无碰撞（got " + coverage.m_strError + "）");
        // 若被误并成一条，核定条数会变成 1 而内联是 2，必须拒绝而不是接受投影。
        const sp::Json jsBad = {{"issues_merged", true},
                                {"issues", sp::Json::array({fnMerge(jsDetails)})}};
        check(!workflow::validateMergedIssueProjection(jsBad, jsDetails).m_strError.empty(),
              "合并复算：碰撞键不得把两条并成一条");
    }
    // 3) event_id 三态：缺失与空串不同组（Worker `_group_key` 口径）。
    {
        auto fnEvent = [&](const sp::Json &jsEventId) {
            sp::Json jsItem = fnDetail(0, 1000, "e");
            if (!jsEventId.is_null()) jsItem["event_id"] = jsEventId;
            return jsItem;
        };
        sp::Json jsMissing = fnEvent(sp::Json());
        sp::Json jsEmpty = fnEvent(sp::Json(""));
        jsEmpty["window_us"] = sp::Json::array({2000, 3000});
        jsMissing["window_us"] = sp::Json::array({0, 1000});
        const sp::Json jsDetails = sp::Json::array({jsMissing, jsEmpty});
        const sp::Json jsReport = {{"issues_merged", true}, {"issues", jsDetails}};
        check(workflow::validateMergedIssueProjection(jsReport, jsDetails).m_u64GroupCount == 0,
              "合并复算：event_id 缺失与空串分属不同组");
    }
    // 4) 证据并集按原始序号：模板取时间首条，证据不按时间序拼接。
    {
        sp::Json jsFirst = fnDetail(5000, 6000, "后到先出");
        jsFirst["evidence_ids"] = sp::Json::array({"e2"});
        sp::Json jsSecond = fnDetail(0, 1000, "先出现");
        jsSecond["evidence_ids"] = sp::Json::array({"e0", "e1"});
        const sp::Json jsDetails = sp::Json::array({jsFirst, jsSecond});
        sp::Json jsWanted = jsSecond;  // 模板是时间首条（下标 1）
        jsWanted["window_us"] = sp::Json::array({0, 6000});
        jsWanted["merged_count"] = 2;
        jsWanted["reason"] = "先出现（共 2 处）";
        // 原序并集：先下标 0 的 e2，再下标 1 的 e0、e1。
        jsWanted["evidence_ids"] = sp::Json::array({"e2", "e0", "e1"});
        const sp::Json jsReport = {{"issues_merged", true},
                                   {"issues", sp::Json::array({jsWanted})}};
        const workflow::MmMergedCoverage coverage =
            workflow::validateMergedIssueProjection(jsReport, jsDetails);
        check(coverage.m_strError.empty(),
              "合并复算：模板取时间首条且证据按原序并集（got " + coverage.m_strError + "）");
        // 时间序并集（e0,e1,e2）必须被拒：同一组换输入顺序会得到不同证据。
        sp::Json jsWrong = jsWanted;
        jsWrong["evidence_ids"] = sp::Json::array({"e0", "e1", "e2"});
        const sp::Json jsBad = {{"issues_merged", true},
                                {"issues", sp::Json::array({jsWrong})}};
        check(!workflow::validateMergedIssueProjection(jsBad, jsDetails).m_strError.empty(),
              "合并复算：按时间序的证据并集拒绝");
    }
    // 5) 完整字段比较：改写 measure/threshold/unknown_facts/must_handle 都必须被发现。
    {
        sp::Json jsA = fnDetail(0, 1000, "a");
        jsA["measure"] = {{"value", 0.5}, {"unit", "rad"}};
        jsA["threshold"] = {{"value", 0.4}, {"unit", "rad"}};
        jsA["unknown_facts"] = sp::Json::array({"基座是否固定"});
        jsA["must_handle"] = true;
        sp::Json jsB = fnDetail(2000, 3000, "b");
        jsB["measure"] = {{"value", 0.5}, {"unit", "rad"}};
        jsB["threshold"] = {{"value", 0.4}, {"unit", "rad"}};
        jsB["unknown_facts"] = sp::Json::array({"基座是否固定"});
        jsB["must_handle"] = true;
        const sp::Json jsDetails = sp::Json::array({jsA, jsB});
        sp::Json jsWanted = fnMerge(jsDetails);
        const sp::Json jsGood = {{"issues_merged", true},
                                 {"issues", sp::Json::array({jsWanted})}};
        check(workflow::validateMergedIssueProjection(jsGood, jsDetails).m_strError.empty(),
              "合并复算：定位/测量字段一致时通过");
        for (const char *szField : {"measure", "threshold", "unknown_facts", "must_handle"}) {
            sp::Json jsTampered = jsWanted;
            if (std::string(szField) == std::string("measure"))
                jsTampered["measure"] = {{"value", 0.9}, {"unit", "rad"}};
            else if (std::string(szField) == std::string("threshold"))
                jsTampered.erase("threshold");
            else if (std::string(szField) == std::string("unknown_facts"))
                jsTampered["unknown_facts"] = sp::Json::array();
            else
                jsTampered["must_handle"] = false;
            const sp::Json jsBad = {{"issues_merged", true},
                                    {"issues", sp::Json::array({jsTampered})}};
            check(!workflow::validateMergedIssueProjection(jsBad, jsDetails).m_strError.empty(),
                  std::string("合并复算：篡改 ") + szField + " 被拒");
        }
        // 金色硬性：投影私藏一个未知字段也拒绝（服务器唯一补写的只有 issue_id）。
        sp::Json jsExtra = jsWanted;
        jsExtra["hidden_fact"] = "x";
        const sp::Json jsBadExtra = {{"issues_merged", true},
                                     {"issues", sp::Json::array({jsExtra})}};
        check(!workflow::validateMergedIssueProjection(jsBadExtra, jsDetails).m_strError.empty(),
              "合并复算：投影多出的未知字段被拒");
        sp::Json jsServer = jsWanted;
        jsServer["issue_id"] = "srv-1";
        const sp::Json jsOkServer = {{"issues_merged", true},
                                     {"issues", sp::Json::array({jsServer})}};
        check(workflow::validateMergedIssueProjection(jsOkServer, jsDetails).m_strError.empty(),
              "合并复算：服务器补写的 issue_id 不算冲突");
    }
    // 6) 原始明细携带 merged_count 一律拒绝，不提供嵌套合并后门。
    {
        sp::Json jsDetail = fnDetail(0, 1000, "d");
        jsDetail["merged_count"] = 2;
        const sp::Json jsDetails = sp::Json::array({jsDetail, fnDetail(2000, 3000, "e")});
        const sp::Json jsReport = {{"issues_merged", true}, {"issues", jsDetails}};
        check(!workflow::validateMergedIssueProjection(jsReport, jsDetails).m_strError.empty(),
              "合并复算：原始明细带 merged_count 拒绝");
    }
    // 6b) 分组字段取值域：越域取值必须整份报告拒收，不得以“不参与合并”放行。
    {
        auto fnBase = [] {
            return sp::Json{{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", "x"},
                            {"stream", "arm/left"},
                            {"window_us", sp::Json::array({0, 1000})}};
        };
        struct BadField {
            const char *m_szField;
            sp::Json m_jsValue;
            const char *m_szName;
        };
        const BadField vBad[] = {
            {"rule", sp::Json(1), "rule 为数字"},
            {"stream", sp::Json(true), "stream 为布尔"},
            {"event_id", sp::Json(5), "event_id 为数字"},
            {"hard_reject", sp::Json("true"), "hard_reject 为字符串"},
            {"must_handle", sp::Json(1), "must_handle 为数字"},
            {"acceptable_limitation", sp::Json("yes"), "acceptable_limitation 为字符串"},
            {"training_impact", sp::Json("maybe"), "training_impact 越域枚举"},
        };
        for (const BadField &bad : vBad) {
            sp::Json jsIssue = fnBase();
            jsIssue[bad.m_szField] = bad.m_jsValue;
            // 走真实验证入口，不是只调合并复算：越域要在报告核验阶段就整份拒收。
            sp::Json jsMutated = mmReportFixture();
            jsMutated["decision"] = "REVIEW";
            jsMutated["issues"] = sp::Json::array({jsIssue});
            const workflow::MmReportExpectation expect = mmReportExpectation();
            const std::string strError = workflow::validateMmReport(jsMutated, expect);
            check(!strError.empty(),
                  std::string("合并分组域：") + bad.m_szName + " 整份报告拒收（got " +
                      strError + "）");
        }
        // 数字 1 与字符串 "1" 的 hard_reject 不得同组（mergedGroupKey 按原值记 N…/S…，
        // 见 workflow.cpp:1173-1174）。两组各一条、都不构成合并，因此"原样投影"是合法
        // 期望；若被并成一条，核定条数与内联不符，必须拒绝。
        sp::Json jsNum = fnBase();
        jsNum["hard_reject"] = sp::Json(1);
        sp::Json jsStr = fnBase();
        jsStr["hard_reject"] = sp::Json("1");
        jsStr["window_us"] = sp::Json::array({2000, 3000});
        const sp::Json jsDetails = sp::Json::array({jsNum, jsStr});
        const sp::Json jsReport = {{"issues_merged", true}, {"issues", jsDetails}};
        const workflow::MmMergedCoverage coverageNumStr =
            workflow::validateMergedIssueProjection(jsReport, jsDetails);
        check(coverageNumStr.m_strError.empty() && coverageNumStr.m_u64GroupCount == 0,
              "合并分组域：数字与同文本字符串不并组（got " + coverageNumStr.m_strError + "）");
        // 反例：把两条误并成一条时核定条数与内联不一致，必须拒绝而不是接受投影。
        sp::Json jsWrongMerge = jsNum;
        jsWrongMerge["window_us"] = sp::Json::array({0, 3000});
        jsWrongMerge["merged_count"] = 2;
        jsWrongMerge["reason"] = "r（共 2 处）";
        const sp::Json jsBadMerge = {{"issues_merged", true},
                                     {"issues", sp::Json::array({jsWrongMerge})}};
        check(!workflow::validateMergedIssueProjection(jsBadMerge, jsDetails).m_strError.empty(),
              "合并分组域：数字与字符串被误并成一条时拒绝");
    }
    // 7) 浮点窗口按银行家舍入后参与合并（workflow.cpp:1094-1114 mergedWindowValue →
    //    mergedRoundHalfEven）：端点 0.5→0、1000.5→1000、1.5→2、1001.5→1002。
    //    reason 不在分组键内（kMergedGroupFields: rule/stream/event_id/severity/category/
    //    hard_reject/must_handle/training_impact/acceptable_limitation），因此这里只构造
    //    **两条**可合法合并的明细；模板取时间排序首成员（最早起），reason 也取其原文。
    {
        sp::Json jsOne = fnDetail(0, 1000, "x");
        jsOne["window_us"] = sp::Json::array({sp::Json(0.5), sp::Json(1000.5)});
        sp::Json jsTwo = fnDetail(2000, 3000, "y");
        jsTwo["window_us"] = sp::Json::array({sp::Json(1.5), sp::Json(2999.5)});
        const sp::Json jsDetails = sp::Json::array({jsOne, jsTwo});
        sp::Json jsWanted = jsOne;
        jsWanted["window_us"] = sp::Json::array({0, 3000});
        jsWanted["merged_count"] = 2;
        jsWanted["reason"] = "x（共 2 处）";
        const sp::Json jsReport = {{"issues_merged", true},
                                   {"issues", sp::Json::array({jsWanted})}};
        const workflow::MmMergedCoverage coverage =
            workflow::validateMergedIssueProjection(jsReport, jsDetails);
        check(coverage.m_strError.empty() && coverage.m_u64MergedMemberCount == 2 &&
                  coverage.m_u64GroupCount == 1,
              "合并复算：浮点窗口按半到偶数取整（got " + coverage.m_strError + "）");
        // 反例一：半远离零（llround 式）把 0.5 取成 1，起点端点必须被拒绝。
        sp::Json jsLlroundStart = jsWanted;
        jsLlroundStart["window_us"] = sp::Json::array({1, 3000});
        const sp::Json jsBadStart = {{"issues_merged", true},
                                     {"issues", sp::Json::array({jsLlroundStart})}};
        check(!workflow::validateMergedIssueProjection(jsBadStart, jsDetails).m_strError.empty(),
              "合并复算：起点半远离零的舍入结果被拒");
        // 反例二：终点 2999.5 半偶取 3000；半远离零会得到 3000 相同，改用 1000.5→1001
        // 的写法构造端点差异，确认止端也按半偶比较。
        sp::Json jsEndDetail = jsOne;
        jsEndDetail["window_us"] = sp::Json::array({0, 1000});
        sp::Json jsEndTwo = jsTwo;
        jsEndTwo["window_us"] = sp::Json::array({0, sp::Json(1000.5)});
        const sp::Json jsEndDetails = sp::Json::array({jsEndDetail, jsEndTwo});
        sp::Json jsEndWanted = jsEndDetail;
        jsEndWanted["window_us"] = sp::Json::array({0, 1000});
        jsEndWanted["merged_count"] = 2;
        jsEndWanted["reason"] = "x（共 2 处）";
        const sp::Json jsEndReport = {{"issues_merged", true},
                                      {"issues", sp::Json::array({jsEndWanted})}};
        check(workflow::validateMergedIssueProjection(jsEndReport, jsEndDetails).m_strError.empty(),
              "合并复算：终点 1000.5 半偶取 1000 被接受");
        sp::Json jsEndAway = jsEndWanted;
        jsEndAway["window_us"] = sp::Json::array({0, 1001});
        const sp::Json jsEndBad = {{"issues_merged", true},
                                   {"issues", sp::Json::array({jsEndAway})}};
        check(!workflow::validateMergedIssueProjection(jsEndBad, jsEndDetails).m_strError.empty(),
              "合并复算：终点半远离零的舍入结果被拒");
    }
    // 7b) 合法整数窗口的合并模板：模板取时间排序首成员（最早起），窗口取
    //     [最早起, 最晚止]，reason 取模板原文并追加计数（workflow.cpp:1184-1200）。
    //     同时给两端做半偶见证：投影端点用 0/3000 两项偶数端点，若改用 llround 式
    //     半远离零会得到 1/3001，必须被拒绝。
    {
        const sp::Json jsDetails = sp::Json::array(
            {fnDetail(0, 1000, "x"), fnDetail(2000, 3000, "y")});
        sp::Json jsWanted = fnDetail(0, 3000, "x");
        jsWanted["merged_count"] = 2;
        jsWanted["reason"] = "x（共 2 处）";
        const sp::Json jsReport = {{"issues_merged", true},
                                   {"issues", sp::Json::array({jsWanted})}};
        const workflow::MmMergedCoverage coverage =
            workflow::validateMergedIssueProjection(jsReport, jsDetails);
        check(coverage.m_strError.empty() && coverage.m_u64MergedMemberCount == 2,
              "合并复算：模板取最早起成员且窗口取 [最早起, 最晚止]（got " +
                  coverage.m_strError + "）");
        // 反例一：模板误取后到成员（reason=y）必须被拒。
        sp::Json jsWrongTemplate = jsWanted;
        jsWrongTemplate["reason"] = "y（共 2 处）";
        const sp::Json jsBadTemplate = {{"issues_merged", true},
                                        {"issues", sp::Json::array({jsWrongTemplate})}};
        check(!workflow::validateMergedIssueProjection(jsBadTemplate, jsDetails).m_strError.empty(),
              "合并复算：模板不是最早起成员时拒绝");
        // 反例二：半远离零的端点（1/3001）必须被拒。
        sp::Json jsHalfAway = jsWanted;
        jsHalfAway["window_us"] = sp::Json::array({1, 3001});
        const sp::Json jsBadHalf = {{"issues_merged", true},
                                    {"issues", sp::Json::array({jsHalfAway})}};
        check(!workflow::validateMergedIssueProjection(jsBadHalf, jsDetails).m_strError.empty(),
              "合并复算：半远离零的端点被拒");
    }
    // 8) 非法窗口不参与合并，原样返回；非法投影不被当作合并证据。
    {
        sp::Json jsBool = fnDetail(0, 1000, "b");
        jsBool["window_us"] = sp::Json::array({true, 1000});
        sp::Json jsNeg = fnDetail(0, 1000, "n");
        jsNeg["window_us"] = sp::Json::array({-1, 1000});
        sp::Json jsReversed = fnDetail(0, 1000, "r");
        jsReversed["window_us"] = sp::Json::array({1000, 0});
        const sp::Json jsDetails = sp::Json::array({jsBool, jsNeg, jsReversed});
        const sp::Json jsReport = {{"issues_merged", true}, {"issues", jsDetails}};
        const workflow::MmMergedCoverage coverage =
            workflow::validateMergedIssueProjection(jsReport, jsDetails);
        check(coverage.m_strError.empty() && coverage.m_u64GroupCount == 0,
              "合并复算：非法窗口不参与合并");
    }
}

// 合并报告的审核投影：超过 200 条时限制事实由冻结事实提供，审批与分页同源。
void testMergedIssuesReviewFacts(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "merged-review-facts");
    fs::remove_all(pathRoot / "converter-three-way");
    WorkflowFixture fixture(pathRoot / "merged-review-facts");
    const std::string strPackage = "merged-review-package";
    const std::string strFlowKey = workflow::key(kProject, strPackage, 0);
    const std::string strLeaseToken = "merged-review-lease";
    // 250 条需处理审核项：内联只留前 200，其余必须靠 Leader 冻结事实。
    sp::Json jsMustIds = sp::Json::array();
    sp::Json jsInline = sp::Json::array();
    sp::Json jsReportIssues = sp::Json::array();
    for (int n = 0; n < 250; ++n) {
        // 冻结事实完整性要求 rule/category/hard_reject/acceptable_limitation 同时存在
        // （engine_workflow.cpp:1874-1879）。
        sp::Json jsIssue = {{"rule", "MM-T01"}, {"severity", "P1"},
                            {"reason", "m-" + std::to_string(n)},
                            {"stream", "arm/left"}, {"must_handle", true},
                            {"category", "limitation"},
                            {"hard_reject", false},
                            {"acceptable_limitation", true},
                            {"unknown_facts", sp::Json::array({"遮挡是否持续"})}};
        jsMustIds.push_back(std::string());
        jsReportIssues.push_back(jsIssue);
        if (n < 200) jsInline.push_back(jsIssue);
    }
    // 正文定稿后重算 ID：报告正文自身携带判断字段（rule/stream/…），不含 issue_id，
    // 因此先用无 ID 正文算摘要，再把 ID 回填到流转与内联投影。
    const std::string strReportBodyFinal =
        sp::dumpJson({{"schema_version", 2}, {"issues_merged", true},
                      {"decision", "REVIEW"}, {"issues", jsReportIssues}});
    const std::string strReportSha = sp::sha256Hex(strReportBodyFinal);
    for (int n = 0; n < 250; ++n) {
        const std::string strIssueId = workflow::issueIdFor(
            strReportSha, jsReportIssues[static_cast<size_t>(n)],
            static_cast<uint64_t>(n));
        jsMustIds[static_cast<size_t>(n)] = strIssueId;
        jsReportIssues[static_cast<size_t>(n)]["issue_id"] = strIssueId;
        if (n < 200) jsInline[static_cast<size_t>(n)]["issue_id"] = strIssueId;
    }
    // 报告作为已发布质检版本的清单条目落盘：Leader 预检按清单读正文、核验 Blob 摘要。
    const std::string strReportBlob = "blob-merged-report";
    ObjectRecord reportObject;
    reportObject.m_strObjectId = strReportBlob;
    reportObject.m_strTenant = kProject;
    reportObject.m_u64Size = strReportBodyFinal.size();
    reportObject.m_u32ChunkCount = 1;
    reportObject.m_u64Version = 1;
    reportObject.m_eState = ObjectState::kCommitted;
    reportObject.i64CreatedAtMs = kNow;
    reportObject.m_strSha256 = strReportSha;
    reportObject.m_vChunks = {ChunkRef{0, "chunk-merged-report", strReportBodyFinal.size()}};
    check(fixture.m_pMeta->putObject(reportObject), "合并审核：报告对象");
    PackageStore reportPackage;
    reportPackage.m_strPackageId = "qc-package";
    reportPackage.m_strProjectId = kProject;
    reportPackage.m_u64LatestVersion = 1;
    reportPackage.m_u64NextVersion = 2;
    fixture.m_pMeta->putPackageMeta("qc-package", packageToJson(reportPackage));
    VersionStore reportVersion;
    reportVersion.m_strPackageId = "qc-package";
    reportVersion.m_u64Version = 1;
    reportVersion.m_strState = "PUBLISHED";
    reportVersion.m_optManifest = sp::Json{
        {"entries", sp::Json::array({{{"path", "qc/episodes/000000.json"},
                                      {"role", "report"},
                                      {"blob_id", strReportBlob}}})}};
    reportVersion.m_strManifestDigest =
        sp::sha256Hex(sp::dumpJson(*reportVersion.m_optManifest));
    check(fixture.m_pMeta->putPackageVersion(
              "qc-package", 1, sp::dumpJson(versionToJson(reportVersion, 1))),
          "合并审核：质检版本");
    const sp::Json jsQcRef = {{"package_id", "qc-package"}, {"version", 1},
        {"report_sha256", strReportSha}, {"quality_generation", 1},
        {"quality_report_schema_version", "2"}};
    fixture.put(strFlowKey,
        {{"project_id", kProject}, {"package_id", strPackage}, {"episode_index", 0},
         {"state", "AWAITING_REVIEW"}, {"revision", 7}, {"round", 1}, {"attempt", 1},
         {"generation", 1}, {"quality_mode", workflow::kQualityModeAnnotatedMultimodalV1},
         {"quality_config_id", "config-a"}, {"quality_config_digest", "digest-a"},
         {"quality_report_schema_version", "2"}, {"quality_attempt", 1},
         {"submission_id", "submission-merged"}, {"annotation_digest", "ann-merged"},
         {"task_id", "task-merged"}, {"qc_ref", jsQcRef}, {"machine_decision", "REVIEW"},
         {"issues_merged", true},
         {"must_handle_issues", jsInline}, {"must_handle_ids", jsMustIds},
         {"issues_truncated", true},
         {"issue_summary", {{"count", 250}, {"must_handle_count", 250},
                            {"by_rule", {{"MM-T01", 250}}},
                            {"id_digest", std::string(64, 'd')}}},
         {"submitted_episode", sp::Json::object()}});
    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = kProject;
    episode.m_strPackageId = strPackage;
    episode.m_u64EpisodeIndex = 0;
    episode.m_u64PublishedVersion = 1;
    episode.m_strLeaseUserId = fixture.m_strUser;
    episode.m_strLeasePurpose = "review";
    episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
    episode.i64LeaseExpiresMs = kNow + 60000;
    (void)fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
        keyAnnotationEpisode(kProject, strPackage, 0), encodeAnnotationEpisode(episode));
    // 第 249 条（不在内联 200 条内）走冻结事实：不能被当成缺少事实。
    sp::Json jsResolutions = sp::Json::array();
    for (const sp::Json &jsId : jsMustIds) {
        const std::string strId = jsId.get<std::string>();
        if (strId == jsMustIds[249].get<std::string>()) {
            jsResolutions.push_back({{"issue_id", strId}, {"status", "accepted_limitation"},
                                     {"reason", "遮挡持续整段"},
                                     {"window_us", sp::Json::array({uint64_t{0}, uint64_t{100000}})},
                                     {"confirmed_facts", sp::Json::array({"机械臂遮挡"})},
                                     {"unknown_facts", sp::Json::array({"遮挡是否持续"})},
                                     {"training_impact", "none"},
                                     // 可接受限制必须引用质检结果内的证据（engine_workflow.cpp:277-294）：
                                     // 空数组直接拒收，这里引用本包已封存的单集报告证据。
                                     {"evidence", sp::Json::array(
                                          {{{"path", "qc/episodes/000000.json"},
                                            {"sha256", strReportSha},
                                            {"size", strReportBodyFinal.size()}}})}});
            continue;
        }
        jsResolutions.push_back({{"issue_id", strId}, {"status", "verified"},
                                 {"reason", "已核实"}});
    }
    const sp::Json jsInput = {{"package_id", strPackage}, {"episode_index", 0},
        {"expected_revision", 7}, {"round", 1}, {"generation", 1},
        {"qc_ref", jsQcRef}, {"lease_token", strLeaseToken},
        {"decision", "ACCEPT"}, {"reason", "复核通过"},
        {"issue_resolutions", jsResolutions},
        {"rule_resolutions", sp::Json::array({{{"rule", "MM-T01"}, {"status", "verified"},
                                               {"reason", "已核实"}}})},
        {"event_confirmations", sp::Json::array()}};
    // apply 只能凭冻结事实判定：缺第 249 条事实时必须拒绝（不是放行）。
    sp::Json jsCommand = fixture.commandNew("review", "merged-facts-missing", jsInput);
    jsCommand["quality_interpretation_version"] = uint64_t{2};
    jsCommand["review_evidence_set_known"] = true;
    jsCommand["review_issue_facts"] = sp::Json::array();
    const sp::Json jsMissing = fixture.apply(jsCommand);
    check(jsMissing.value("code", "") == "invalid_request" &&
              jsMissing.value("message", "").find("问题事实") != std::string::npos,
          "合并审核：截断项缺冻结事实拒绝（got " + jsMissing.dump() + "）");
    // 冻结事实带完整明细（含 unknown_facts）：按事实校验后放行。
    sp::Json jsFacts = sp::Json::array();
    const sp::Json &jsFactIssue = jsReportIssues[249];
    sp::Json jsFact = jsFactIssue;
    jsFacts.push_back(jsFact);
    jsCommand = fixture.commandNew("review", "merged-facts-ok", jsInput);
    jsCommand["quality_interpretation_version"] = uint64_t{2};
    jsCommand["review_evidence_set_known"] = true;
    jsCommand["review_issue_facts"] = jsFacts;
    const sp::Json jsOk = fixture.apply(jsCommand);
    check(jsOk.value("ok", false),
          "合并审核：第 249 条按冻结事实通过（got " + jsOk.dump() + "）");
    // 凭空补充 unknown_facts 必须拒绝：限制不能拿不存在的不确定性换批准。
    //
    // 负例必须从**当前有效流转**出发：上一条 review 已推进 revision，继续用 jsin 里
    // expected_revision=7 会在乐观并发处先失败（workflow_conflict），验证不到事实校验。
    sp::Json jsInvented = jsInput;
    jsInvented["expected_revision"] =
        workflow::read(*fixture.m_pMeta, strFlowKey).value("revision", 0);
    // 上一条 review 成功后会消耗审核租约（engine_workflow.cpp:1701），负例必须重新持租，
    // 否则先在 lease_conflict 处失败，验证不到事实校验。
    episode.m_strLeasePurpose = "review";
    episode.m_strLeaseTokenDigest = sp::tokenDigest(strLeaseToken);
    episode.i64LeaseExpiresMs = kNow + 60000;
    (void)fixture.m_pMeta->putGeneric(MetaState::cfMeta(),
        keyAnnotationEpisode(kProject, strPackage, 0), encodeAnnotationEpisode(episode));
    jsInvented["issue_resolutions"][249]["unknown_facts"] =
        sp::Json::array({"遮挡是否持续", "目标是否移动"});
    jsCommand = fixture.commandNew("review", "merged-facts-invented", jsInvented);
    jsCommand["quality_interpretation_version"] = uint64_t{2};
    jsCommand["review_evidence_set_known"] = true;
    jsCommand["review_issue_facts"] = jsFacts;
    const sp::Json jsInventedResult = fixture.apply(jsCommand);
    check(jsInventedResult.value("code", "") == "invalid_request",
          "合并审核：超出问题事实的 unknown_facts 拒绝（got " +
              jsInventedResult.dump() + "）");
}

// 合并报告：内联合并问题 + issues_ref 明细，摘要与审核 ID 用合并结果。
void testMergedIssuesAcceptance(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "merged-acceptance");
    fs::remove_all(pathRoot / "merged-review-facts");
    WorkflowFixture fixture(pathRoot / "merged-acceptance");
    const std::string strPackage = "merged-package";
    const sp::Json jsMerged = sp::Json::array(
        {{{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", "合并问题0"},
          {"stream", "arm/left"}, {"merged_count", 2}},
         {{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", "合并问题1"},
          {"stream", "arm/left"}, {"merged_count", 1}}});
    const sp::Json jsDetails = sp::Json::array(
        {{{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", "明细0"}, {"stream", "arm/left"}},
         {{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", "明细1"}, {"stream", "arm/left"}},
         {{"rule", "MM-T01"}, {"severity", "P1"}, {"reason", "明细2"}, {"stream", "arm/left"}}});
    // 最小报告：只验证合并分支（完整 schema2 校验由其他用例覆盖）。
    sp::Json jsReport = {{"schema_version", 2}, {"issues_merged", true},
                         {"issues", jsMerged}};
    sp::Json jsRef{{"path", "qc/issues/0/index.json"}};
    sp::Json vEntries = sp::Json::array();
    sp::Json jsIndex0 = {{"schema_version", 1}, {"episode_index", 0}, {"count", 3},
                         {"parts", sp::Json::array()}};
    const std::string strPart = sp::dumpJson(
        {{"schema_version", 1}, {"episode_index", 0}, {"part_index", 0},
         {"issues", jsDetails}});
    jsIndex0["parts"].push_back({{"path", "qc/issues/0/part-000.json"}, {"count", 3},
                                 {"sha256", sp::sha256Hex(strPart)},
                                 {"size", strPart.size()}});
    const std::string strIndex = sp::dumpJson(jsIndex0);
    jsRef["count"] = 3;
    jsRef["sha256"] = sp::sha256Hex(strIndex);
    jsRef["size"] = strIndex.size();
    jsRef["parts"] = sp::Json::array({{{"path", "qc/issues/0/part-000.json"},
                                       {"count", 3},
                                       {"sha256", sp::sha256Hex(strPart)},
                                       {"size", strPart.size()}}});
    jsReport["issues_ref"] = jsRef;
    // 直接验证合并分支的计数与摘要语义：报告正文校验由 loadChunkedIssues + 汇总完成。
    sp::Json jsMergedIssues = jsReport["issues"];
    const workflow::MmIssueDigest digest = workflow::summarizeMmIssues(jsMergedIssues);
    check(digest.m_jsSummary.value("count", 0) == 2 &&
              digest.m_jsSummary.value("must_handle_count", 0) == 2 &&
              digest.m_jsMustHandleIds.size() == 2,
          "合并报告：摘要按合并后内联问题计数");
    // 分片校验：合并报告允许内联非空，明细按 count/sha/size 核验。
    workflow::MmEvidenceExpectation expect;
    expect.m_strEpisodeIndex = "0";
    expect.m_mapEntries["qc/issues/0/index.json"] = {
        "qc/issues/0/index.json", "blob-index", sp::sha256Hex(strIndex), strIndex.size(), true};
    expect.m_mapEntries["qc/issues/0/part-000.json"] = {
        "qc/issues/0/part-000.json", "blob-part", sp::sha256Hex(strPart), strPart.size(), true};
    const auto fnRead = [&](const std::string &strBlobId, std::string &strOut) {
        if (strBlobId == "blob-index") strOut = strIndex;
        else if (strBlobId == "blob-part") strOut = strPart;
        else return false;
        return true;
    };
    const workflow::MmIssuesChunks chunks =
        workflow::loadChunkedIssues(jsReport, expect, fnRead);
    check(chunks.m_bOk && chunks.m_jsIssues.size() == 3,
          "合并报告：内联非空 + 分片明细可同时通过校验（got " +
              chunks.m_strError + "）");
    jsReport["issues_merged"] = false;
    check(!workflow::loadChunkedIssues(jsReport, expect, fnRead).m_bOk,
          "合并报告：未标记 merged 时内联与分片仍互斥");
}

}  // namespace

static void fnTerminateForTest() {
    void *vFrames[40];
    const int nFrames = backtrace(vFrames, 40);
    backtrace_symbols_fd(vFrames, nFrames, 2);
    std::abort();
}

// 多进程指标回归的离线前置状态。HTTP 完成回报与 Raft 提交由独立服务进程执行。
int seedLateQualityTask(const fs::path &pathRoot, const std::string &strProject) {
    MetaState meta(workflowConfig(pathRoot), "node-1");
    meta.open();
    const std::string strOldTask(32, 'a');
    const std::string strCurrentTask(32, 'b');
    const std::string strPackage(32, 'c');
    const int64_t i64Expires = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch() + std::chrono::hours(1)).count();
    const sp::Json jsTask = {
        {"task_id", strOldTask}, {"project_id", strProject},
        {"source_package_id", strPackage}, {"converter", "lerobot-event-qc"},
        {"state", "RUNNING"}, {"worker_id", "late-qc-worker"}, {"lease_expires_ms", i64Expires},
        {"parameters", {{"episodes", sp::Json::array({0})}, {"workflow_round", 1}}}};
    const sp::Json jsFlow = {
        {"project_id", strProject}, {"package_id", strPackage}, {"episode_index", 0},
        {"state", "QC_QUEUED"}, {"revision", 3}, {"round", 2}, {"task_id", strCurrentTask}};
    meta.putPackageMeta(strPackage, pkgMetaJson(strProject, strPackage, 1));
    return meta.applyBatch({
        MetaState::rawPut(MetaState::cfMeta(), keyConversion(strOldTask), sp::dumpJson(jsTask)),
        MetaState::rawPut(MetaState::cfMeta(), workflow::key(strProject, strPackage, 0),
                          sp::dumpJson(jsFlow))}) ? EXIT_SUCCESS : EXIT_FAILURE;
}

// 训练冻结的 episode_map 两种形式必须走同一条唯一性规则：数组形式与对象形式在同一集
// 出现第二个原始来源时都必须失败，不能按遍历顺序让最后一个覆盖前一个。新规则从生产写
// 请求版本 kTrainingFreezeUniqueSourceCommandVersion 起生效；更旧日志保留原重放语义。
// 判别性：只对数组做重复检查时，对象形式的随后覆盖会让歧义报告被固化成看似唯一的来源，
// 冻结成功（断言失败）；去掉版本门控时，旧 cv7 对象形式命令会被新规则拒绝。
void testTrainingFreezeRejectsAmbiguousEpisodeMap(const fs::path &pathRoot) {
    using namespace sp::engine;
    WorkflowFixture fixture(pathRoot / "freeze-ambig");
    const sp::Json jsSeed = seedTrainingSources(fixture);
    const auto fnCommand = [&](uint64_t u64Cv, const std::string &strOperation,
                               const std::string &strKey, const sp::Json &jsInput) {
        sp::Json jsCommand = fixture.commandVersion(u64Cv, fixture.m_strUser,
                                                    fixture.m_strSession, strOperation,
                                                    strKey, jsInput);
        if (u64Cv >= cmd::kQualityWorkflowSafetyCommandVersion) {
            jsCommand["quality_interpretation_version"] = uint64_t{2};
        }
        return jsCommand;
    };
    const auto fnFreeze = [&](const std::string &strKey, const sp::Json &jsSeedIn,
                              uint64_t u64FreezeCv) {
        // 创建草稿仍走普通写版本；只有 snapshot-freeze 使用 cv40 的唯一来源边界。
        const uint64_t u64CreateCv = u64FreezeCv >= cmd::kTrainingFreezeUniqueSourceCommandVersion
                                         ? cmd::kQualityWorkflowWriteCommandVersion
                                         : u64FreezeCv;
        const sp::Json jsCreated =
            fixture.apply(fnCommand(u64CreateCv, "snapshot-create", "create-" + strKey,
                                    {{"members", jsSeedIn["members"]}}));
        check(jsCreated.value("ok", false), "冻结歧义映射：创建草稿 " + strKey);
        const std::string strId = jsCreated.at("response").at("snapshot_id").get<std::string>();
        sp::Json jsFreeze = fnCommand(u64FreezeCv, "snapshot-freeze", "freeze-" + strKey,
                                      {{"snapshot_id", strId}, {"expected_revision", 1}});
        jsFreeze["evidence_blobs"] = jsSeedIn["evidence_blobs"];
        return fixture.apply(jsFreeze);
    };
    // 替换转换报告的 episode_map，并同步对象摘要：冻结会复核命令携带的证据正文与
    // 已提交对象摘要一致，只改正文会让命令在映射判定之前以 source_unavailable 失败。
    const auto fnReplaceMap = [&](sp::Json &jsSeedIn, const sp::Json &jsEpisodeMap) {
        sp::Json jsReport = sp::parseJsonStrict(
            jsSeedIn["evidence_blobs"]["conversion-0"].get<std::string>(), "conversion report");
        jsReport["provenance"]["episode_map"] = jsEpisodeMap;
        const std::string strBody = sp::dumpJson(jsReport);
        jsSeedIn["evidence_blobs"]["conversion-0"] = strBody;
        const auto optObject = fixture.m_pMeta->getObject("conversion-0");
        check(optObject.has_value(), "冻结歧义映射：转换报告对象存在");
        ObjectRecord object = *optObject;
        object.m_u64Size = strBody.size();
        object.m_strSha256 = sp::sha256Hex(strBody);
        check(fixture.m_pMeta->putObject(object), "冻结歧义映射：同步转换报告对象摘要");
    };

    // 对象形式：两个键都映射到第 0 集。
    sp::Json jsObjectSeed = jsSeed;
    fnReplaceMap(jsObjectSeed, sp::Json::object({{"a.hdf5", 0}, {"episode.hdf5", 0}}));
    const sp::Json jsObject =
        fnFreeze("ambig-object", jsObjectSeed, cmd::kTrainingFreezeUniqueSourceCommandVersion);
    check(!jsObject.value("ok", true) &&
              jsObject.value("code", std::string()) == "training_ineligible" &&
              jsObject.value("message", std::string()).find("多个原始来源映射") !=
                  std::string::npos,
          "冻结歧义映射：对象形式同集两来源 -> training_ineligible（不覆盖）");

    // 数组形式：同一集有两条映射。
    sp::Json jsArraySeed = jsSeed;
    fnReplaceMap(jsArraySeed,
                 sp::Json::array({{{"episode_index", 0}, {"path", "a.hdf5"}},
                                  {{"episode_index", 0}, {"path", "episode.hdf5"}}}));
    const sp::Json jsArray =
        fnFreeze("ambig-array", jsArraySeed, cmd::kTrainingFreezeUniqueSourceCommandVersion);
    check(!jsArray.value("ok", true) &&
              jsArray.value("code", std::string()) == "training_ineligible" &&
              jsArray.value("message", std::string()).find("多个原始来源映射") !=
                  std::string::npos,
          "冻结歧义映射：数组形式同集两来源 -> training_ineligible（与对象形式同规则）");

    // 版本保留：cv7 的旧对象形式仍按历史"逐次覆盖"语义重放（最后一个 episode.hdf5
    // 与原始清单匹配，冻结成功）。数组用例刚改过同一个转换报告对象，这里重新同步回
    // 对象形式正文，避免摘要不符在映射判定之前失败。
    fnReplaceMap(jsObjectSeed,
                 sp::Json::object({{"a.hdf5", 0}, {"episode.hdf5", 0}}));
    const sp::Json jsLegacy = fnFreeze("ambig-legacy-object", jsObjectSeed, 7);
    check(jsLegacy.value("ok", false),
          "冻结歧义映射：cv7 旧对象形式保留历史覆盖语义（版本门控不改变旧日志）");
}

int main(int argc, char **argv) {
    if (argc == 4 && std::string_view(argv[1]) == "--seed-late-quality-task") {
        return seedLateQualityTask(argv[2], argv[3]);
    }
    std::set_terminate(fnTerminateForTest);
    const char *szRoot = std::getenv("SP_ENGINE_UNIT_ROOT");
    const fs::path pathRoot = szRoot != nullptr ? fs::path(szRoot) : fs::path("/tmp/sp-workflow-unit");
    fs::create_directories(pathRoot);
    sp::logConfigure((pathRoot / "errors.jsonl").string(), (pathRoot / "audit.jsonl").string(), sp::LogLevel::kError);
    fs::remove_all(pathRoot / "retry-atomic");
    fs::remove_all(pathRoot / "stale-result");
    fs::remove_all(pathRoot / "freeze-atomic");
    fs::remove_all(pathRoot / "freeze-curves");
    fs::remove_all(pathRoot / "freeze-ambig");
    fs::remove_all(pathRoot / "authorization-order");
    fs::remove_all(pathRoot / "review-guards");
    fs::remove_all(pathRoot / "config-recovery");
    fs::remove_all(pathRoot / "snapshot-identity");
    fs::remove_all(pathRoot / "withdraw-time");
    fs::remove_all(pathRoot / "project-quality");
    fs::remove_all(pathRoot / "project-quality-v1");
    fs::remove_all(pathRoot / "quality-freeze-contract");
    fs::remove_all(pathRoot / "quality-freeze-metrics");
    fs::remove_all(pathRoot / "quality-submit-legacy");
    fs::remove_all(pathRoot / "quality-submit-new");
    fs::remove_all(pathRoot / "mm-report-flow");
    fs::remove_all(pathRoot / "recheck-generation");
    fs::remove_all(pathRoot / "review-generation-limit");
    fs::remove_all(pathRoot / "issues-paging");
    fs::remove_all(pathRoot / "review-confirmations");
    fs::remove_all(pathRoot / "review-confirm-leader");
    fs::remove_all(pathRoot / "version-reference");
    fs::remove_all(pathRoot / "version-reference-delete");
    fs::remove_all(pathRoot / "chunked-acceptance");
    fs::remove_all(pathRoot / "chunked-paging");
    fs::remove_all(pathRoot / "retry-identity");
    fs::remove_all(pathRoot / "review-definition-binding");
    fs::remove_all(pathRoot / "recheck-config-change");
    fs::remove_all(pathRoot / "issue-summary-flow");
    fs::remove_all(pathRoot / "interpretation-compat");
    fs::remove_all(pathRoot / "issue-limit");
    fs::remove_all(pathRoot / "leader-metrics");
    fs::remove_all(pathRoot / "late-metric");
    fs::remove_all(pathRoot / "review-issue-facts");
    fs::remove_all(pathRoot / "merged-acceptance");
    testWorkflowHttpErrorStatus();
    testWorkflowRetryBatchFailureAndReplay(pathRoot);
    testWorkflowLateTaskDoesNotOverwriteCurrentRound(pathRoot);
    testTrainingFreezeAndPurgeBatchAtomicity(pathRoot);
    testTrainingFreezeCurvesEvidenceIsolation(pathRoot);
    testTrainingFreezeRejectsAmbiguousEpisodeMap(pathRoot);
    testRequestAuthorizationChangesBeforeApply(pathRoot);
    testWorkflowReviewDecisionsAndGuards(pathRoot);
    testQualityConfigValidationAndRecovery(pathRoot);
    testTrainingSnapshotIdentityProtection(pathRoot);
    testWithdrawTimeAndRetentionSemantics(pathRoot);
    testQualityProjectConfigAndActivation(pathRoot);
    testProjectConfigContractV1(pathRoot);
    testProjectConfigDigestFixture();
    testQualityConfigFreezeContract(pathRoot);
    testQualitySubmissionFreeze(pathRoot);
    testMmReportValidation();
    testMmReportFlowUpdate(pathRoot);
    testWorkflowRecheckGeneration(pathRoot);
    testWorkflowReviewGenerationAndLimitation(pathRoot);
    testTrainingAdmissionBlockers();
    testMmIssuesPaging();
    testIssuesEndpoint(pathRoot);
    testMmEvidenceContract();
    testMmCurvesContract();
    testQualityOpsMetrics();
    testQualityFreezeMetrics(pathRoot);
    testEventConfirmations();
    testReviewEventConfirmations(pathRoot);
    testReviewConfirmationsLeader(pathRoot);
    testVersionReferenceProtection(pathRoot);
    testVersionReferenceDelete(pathRoot);
    testChunkedIssues();
    testChunkedIssuesAcceptance(pathRoot);
    testChunkedIssuesPaging(pathRoot);
    testIssuesFilteredPaging(pathRoot);
    testRetryTaskIdentity(pathRoot);
    testCapabilityContractVersions();
    testWorkerPresenceExpiryBoundary(pathRoot);
    testMmReportFrozenCoverage();
    testReviewDefinitionBinding(pathRoot);
    testIssueSummaryProjection();
    testIssueStructuredFields();
    testRecheckConfigChange(pathRoot);
    testIssueSummaryFlow(pathRoot);
    testInterpretationVersionCompat(pathRoot);
    testIssueLimitNotRetryable(pathRoot);
    testIssueLimitMarkerCopiesTaskCode(pathRoot);
    testLeaderMetricCounting(pathRoot);
    testLateResultMetricLeader(pathRoot);
    testReviewIssueFacts(pathRoot);
    testMergedIssuesAcceptance(pathRoot);
    testMergedProjectionRecompute();
    testConverterThreeWay(pathRoot);
    testLeaderChunkedFacts201(pathRoot);
    testIssueLimitTwoCounts(pathRoot);
    testReviewLimitRealChain(pathRoot);
    testQualitySuccessClearsStaleFailureFields(pathRoot);
    fs::remove_all(pathRoot / "review-limit-code");
    testExceedReviewLimitCodeCarry(pathRoot);
    testMergedIssuesReviewFacts(pathRoot);
    std::cout << "流转回归：" << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures << " 项\n";
    sp::logShutdown();
    return g_nEngineFailures == 0 ? 0 : 1;
}
