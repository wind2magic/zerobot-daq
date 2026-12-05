/**
 * @file active_learning_feedback_unit.cpp
 * @brief 主动学习反馈纯内存观察器的 §4 边界单测。
 *
 * 用例只传入内存字节；不启动引擎、不读包/Blob/网络/时钟。
 */

#include <cstddef>
#include <iostream>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "engine/active_learning_feedback.h"

namespace {

using nlohmann::json;
using namespace sp::engine;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

json inspect(const json &jsInput) { return inspectActiveLearningFeedback(jsInput.dump()); }

json inspectRaw(std::string_view svInput) {
    return inspectActiveLearningFeedback(svInput);
}

void checkStatus(const json &jsResult, std::string_view svStatus, std::string_view svReason,
                 const std::string &strWhat) {
    check(jsResult["inspection"]["status"].get<std::string>() == std::string(svStatus),
          strWhat + "：status");
    if (svReason.empty()) {
        check(jsResult["inspection"]["status_reason"].is_null(), strWhat + "：reason null");
    } else {
        check(jsResult["inspection"]["status_reason"].get<std::string>() ==
                  std::string(svReason),
              strWhat + "：status_reason");
    }
}

const char *const kOfflineSample = R"json(
{
  "schema_version": 1,
  "feedback_id": "feedback-eval-dr02-20261015-001",
  "revision": 1,
  "source_kind": "offline_validation",
  "dataset_role": "validation",
  "produced_by": "offline-evaluator",
  "producer_version": "eval-dr02-reviewed-001",
  "produced_at": "2026-10-15T02:00:00Z",
  "evaluation_id": "eval-dr02-20261015-001",
  "model_ref": {
    "kind": "native_checkpoint",
    "run_id": "run-dr02-20261015-001",
    "attempt_id": "attempt-001",
    "step": 1000,
    "checkpoint_inventory_sha256": "4444444444444444444444444444444444444444444444444444444444444444"
  },
  "model_evidence_refs": [
    {"path": "source/run-record.json", "sha256": "6666666666666666666666666666666666666666666666666666666666666666"}
  ],
  "data_ref": {
    "snapshot_id": "snapshot-dr02-20261015-001",
    "snapshot_sha256": "1111111111111111111111111111111111111111111111111111111111111111",
    "splits_sha256": "2222222222222222222222222222222222222222222222222222222222222222",
    "split": "val",
    "members_ref": {"path": "source/val-window-list.json", "sha256": "9999999999999999999999999999999999999999999999999999999999999999"}
  },
  "evaluation_config_ref": {"path": "source/evaluation.json", "sha256": "5555555555555555555555555555555555555555555555555555555555555555"},
  "context_mapping_ref": {"path": "source/task-scene-map.json", "sha256": "8888888888888888888888888888888888888888888888888888888888888888"},
  "groups": [
    {
      "task_id": "pick_cup",
      "scene_id": "table_01",
      "sample_counts": {"episodes": 8, "windows": 408, "excluded_window_starts": 392},
      "metrics": [
        {"name": "normalized_action_mae", "value": 0.12, "unit": "normalized_action", "direction": "lower_is_better", "counting_unit": "episode_equal_mean"},
        {"name": "joint_mae", "value": 0.04, "unit": "rad", "direction": "lower_is_better", "counting_unit": "episode_equal_mean"},
        {"name": "gripper_mae", "value": 0.03, "unit": "gripper_0_1", "direction": "lower_is_better", "counting_unit": "episode_equal_mean"}
      ],
      "source_conclusion": "source conclusion only",
      "case_refs": [],
      "case_gap_reason": "case locations stay in the verification list",
      "source_report_refs": [
        {"path": "source/by-task-scene.json", "sha256": "7777777777777777777777777777777777777777777777777777777777777777", "locator": {"kind": "json_pointer", "value": "/groups/0"}}
      ]
    }
  ],
  "gaps": [],
  "exclusions": [{"reason": "incomplete_tail", "window_starts": 392}]
}
)json";

const char *const kRobotSample = R"json(
{
  "schema_version": 1,
  "feedback_id": "feedback-robot-20261015-001",
  "revision": 2,
  "source_kind": "robot_validation",
  "dataset_role": "validation",
  "produced_by": "robot-validator",
  "producer_version": "robot-reviewed-001",
  "produced_at": "2026-10-15T02:00:00Z",
  "evaluation_id": "robot-eval-20261015-001",
  "model_ref": {
    "kind": "release",
    "release_id": "release-dr02-001",
    "release_sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    "model_inventory_sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
  },
  "model_evidence_refs": [
    {"path": "source/release.json", "sha256": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"}
  ],
  "data_ref": {
    "evaluation_id": "robot-eval-20261015-001",
    "attempts_ref": {"path": "source/attempts.jsonl", "sha256": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"},
    "session_evidence_ref": {"path": "source/sessions.jsonl", "sha256": "3333333333333333333333333333333333333333333333333333333333333333"}
  },
  "evaluation_config_ref": {"path": "source/evaluation.json", "sha256": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"},
  "context_mapping_ref": {"path": "source/task-scene-map.json", "sha256": "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"},
  "groups": [
    {
      "task_id": "pick_cup",
      "scene_id": "table_01",
      "sample_counts": {"attempts": 30, "confirmed": null, "unconfirmed": 0},
      "metrics": [
        {"name": "task_success_rate", "value": null, "unit": "ratio", "direction": "higher_is_better", "counting_unit": "confirmed_attempt", "numerator": 0, "denominator": 0, "internal_note": "must not be copied"},
        {"name": "takeover_rate", "value": 0.5, "unit": "ratio", "direction": "lower_is_better", "counting_unit": "attempt_with_complete_event_coverage", "numerator": 1, "denominator": 2},
        {"name": "unknown_ratio", "value": null, "unit": "ratio", "direction": "lower_is_better", "counting_unit": "attempt", "numerator": null, "denominator": null}
      ],
      "source_conclusion": null,
      "case_refs": [{"path": "source/case.json", "sha256": "1111111111111111111111111111111111111111111111111111111111111111"}],
      "source_report_refs": [{"path": "source/report.json", "sha256": "2222222222222222222222222222222222222222222222222222222222222222"}]
    }
  ],
  "gaps": [],
  "exclusions": []
}
)json";

json offlineSample() { return json::parse(kOfflineSample); }
json robotSample() { return json::parse(kRobotSample); }

const json *findMetric(const json &jsGroup, const std::string &strName) {
    for (const json &jsMetric : jsGroup["raw_metrics"]) {
        if (jsMetric["name"] == strName) {
            return &jsMetric;
        }
    }
    return nullptr;
}

void testOfflineSampleProjection() {
    const json jsResult = inspectRaw(kOfflineSample);
    checkStatus(jsResult, "unverified", "", "§5.2 样例");
    check(jsResult["inspection"]["plannable"] == false, "§5.2：恒不可规划");
    check(jsResult["inspection"]["audit_only"] == false, "§5.2：非独立测试");
    check(jsResult["feedback"]["source_kind"] == "offline_validation",
          "§5.2：source_kind 原样保留");
    check(jsResult["feedback"]["dataset_role"] == "validation",
          "§5.2：dataset_role 原样保留");
    check(jsResult["feedback"]["model_ref"]["kind"] == "native_checkpoint" &&
              jsResult["feedback"]["model_ref"]["run_id"] == "run-dr02-20261015-001" &&
              jsResult["feedback"]["model_ref"]["step"] == 1000 &&
              jsResult["feedback"]["model_ref"]["resolution"] == "not_checked",
          "§5.2：model_ref 仅暴露 allowlist 身份摘要");
    check(jsResult["feedback"]["group_count"] == 1, "§5.2：group_count");
    check(jsResult["feedback"]["gap_count"] == 0, "§5.2：gap_count 为零");
    check(jsResult["feedback"]["exclusion_count"] == 1, "§5.2：exclusion_count");
    check(!jsResult.contains("artifact") && !jsResult.contains("registration"),
          "§5.2：纯观察不伪造 artifact/registration");

    const json &jsGroup = jsResult["groups"][0];
    check(jsGroup["task_id"] == "pick_cup" && jsGroup["scene_id"] == "table_01",
          "§5.2：任务/场景");
    check(jsGroup["sample_counts"]["episodes"] == 8 && jsGroup["sample_counts"]["windows"] == 408 &&
              jsGroup["sample_counts"]["excluded_window_starts"] == 392,
          "§5.2：样本计数");
    check(jsGroup["case_ref_count"] == 0 && jsGroup["source_report_ref_count"] == 1,
          "§5.2：引用数组长度");
    check(jsGroup["case_gap_reason"] == "case locations stay in the verification list",
          "§5.2：无案例但保留 allowlist 说明");
    const json *pMetric = findMetric(jsGroup, "normalized_action_mae");
    check(pMetric != nullptr && (*pMetric)["value"] == 0.12,
          "§5.2：浮点指标按原值保留");
    check(pMetric != nullptr && (*pMetric)["numerator"].is_null(),
          "§5.2：非比例指标缺少操作数时为 null");
    check(jsResult["exclusions"][0]["reason"] == "incomplete_tail",
          "§5.2：排除原因原样保留");
    check(jsResult["evidence"]["model_evidence_refs"]["declared_count"] == 1,
          "§5.2：嵌套证据只计声明数");
    check(jsResult["evidence"]["data_ref"]["resolution"] == "not_checked",
          "§5.2：嵌套证据不声称已检查");
    check(jsResult["comparability"] == "not_evaluated" &&
              jsResult["authority"] == "not_verified",
          "§5.2：可比性/权威性未评估");
}

void testIndependentTestWithGaps() {
    json jsInput = offlineSample();
    jsInput["dataset_role"] = "independent_test";
    jsInput["data_ref"]["split"] = "test";
    jsInput["gaps"] = json::array();
    jsInput["gaps"].push_back({{"reason", "missing_case"}});
    const json jsResult = inspect(jsInput);
    checkStatus(jsResult, "audit_only", "dataset_role_independent_test", "独立测试");
    check(jsResult["inspection"]["audit_only"] == true, "独立测试：audit_only=true");
    check(jsResult["inspection"]["plannable"] == false, "独立测试：不可规划");
    check(jsResult["feedback"]["dataset_role"] == "independent_test",
          "独立测试：角色不重分类");
    check(jsResult["feedback"]["gap_count"] == 1, "独立测试：仍保留 gaps 计数");
}

void testRobotSampleFloatsNullZero() {
    const json jsResult = inspectRaw(kRobotSample);
    checkStatus(jsResult, "unverified", "", "真机样例");
    check(jsResult["feedback"]["source_kind"] == "robot_validation",
          "真机样例：source_kind 保留");
    check(jsResult["feedback"]["dataset_role"] == "validation",
          "真机样例：dataset_role 保留");
    check(jsResult["feedback"]["model_ref"]["kind"] == "release" &&
              jsResult["feedback"]["model_ref"]["release_id"] == "release-dr02-001" &&
              jsResult["feedback"]["model_ref"]["resolution"] == "not_checked",
          "真机样例：release 身份摘要可区分且不解析");
    const json &jsGroup = jsResult["groups"][0];
    check(jsGroup["sample_counts"]["confirmed"].is_null() &&
              jsGroup["sample_counts"]["unconfirmed"] == 0,
          "真机样例：未知 null 与确认零 0 分开保留");
    const json *pSuccess = findMetric(jsGroup, "task_success_rate");
    check(pSuccess != nullptr && (*pSuccess)["value"].is_null(),
          "真机样例：零分母比率为 null");
    check(pSuccess != nullptr && (*pSuccess)["numerator"] == 0 &&
              (*pSuccess)["denominator"] == 0,
          "真机样例：零分母操作数保留");
    const json *pTakeover = findMetric(jsGroup, "takeover_rate");
    check(pTakeover != nullptr && (*pTakeover)["value"] == 0.5,
          "真机样例：浮点比率保留");
    const json *pUnknown = findMetric(jsGroup, "unknown_ratio");
    check(pUnknown != nullptr && (*pUnknown)["value"].is_null() &&
              (*pUnknown)["numerator"].is_null() && (*pUnknown)["denominator"].is_null(),
          "真机样例：未知操作数比率保持 null");
    check(pSuccess != nullptr && !pSuccess->contains("internal_note"),
          "真机样例：raw_metrics 未知字段不复制");
    check(jsResult["evidence"]["model_evidence_refs"]["declared_count"] == 1 &&
              jsResult["evidence"]["case_refs"]["declared_count"] == 1,
          "真机样例：引用计数");
    json jsWithExtra = robotSample();
    jsWithExtra["model_ref"]["unused_field"] = "must not be copied";
    check(!inspect(jsWithExtra)["feedback"]["model_ref"].contains("unused_field"),
          "真机样例：model_ref 未知字段不复制");
}

void testFixedRefsAndSplits() {
    {
        json jsInput = robotSample();
        jsInput["model_evidence_refs"] = json::array();
        jsInput["model_evidence_refs"].push_back(json::object());
        checkStatus(inspect(jsInput), "pending", "missing_evidence_ref",
                    "空固定引用对象");
    }
    {
        json jsInput = robotSample();
        jsInput["model_evidence_refs"] = json::array();
        jsInput["model_evidence_refs"].push_back({{"latest", true}});
        checkStatus(inspect(jsInput), "malformed", "latest_not_allowed",
                    "固定引用禁止 latest");
    }
    {
        json jsInput = robotSample();
        jsInput["model_evidence_refs"] = json::array();
        jsInput["model_evidence_refs"].push_back({{"path", "source/run.json"}});
        checkStatus(inspect(jsInput), "pending", "missing_evidence_ref",
                    "固定引用缺少摘要");
    }
    {
        json jsInput = robotSample();
        jsInput["model_evidence_refs"] = json::array({42});
        checkStatus(inspect(jsInput), "malformed", "invalid_refs",
                    "固定引用类型错误");
    }
    {
        json jsInput = robotSample();
        jsInput["model_evidence_refs"] = json::array();
        jsInput["model_evidence_refs"].push_back(
            {{"path", "source/run.json"},
             {"sha256", "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"},
             {"package_id", "0123456789abcdef0123456789abcdef"}});
        checkStatus(inspect(jsInput), "pending", "missing_evidence_ref",
                    "部分包 pin 不完整");
    }
    {
        json jsInput = robotSample();
        jsInput["model_evidence_refs"] = json::array();
        jsInput["model_evidence_refs"].push_back(
            {{"path", "source/run.json"},
             {"sha256", "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"},
             {"package_id", "0123456789abcdef0123456789abcdef"},
             {"version", 1},
             {"manifest_digest",
              "1111111111111111111111111111111111111111111111111111111111111111"}});
        checkStatus(inspect(jsInput), "unverified", "", "完整包 pin 引用");
    }
    {
        json jsInput = robotSample();
        jsInput["groups"][0]["case_refs"] = json::array();
        jsInput["groups"][0]["case_refs"].push_back(json::object());
        checkStatus(inspect(jsInput), "pending", "missing_evidence_ref",
                    "case_refs 空对象");
    }
    {
        json jsInput = robotSample();
        jsInput["data_ref"] = {{"latest", true}};
        checkStatus(inspect(jsInput), "malformed", "latest_not_allowed",
                    "data_ref 禁止 latest");
    }
    {
        json jsInput = robotSample();
        jsInput["data_ref"] = json::object();
        checkStatus(inspect(jsInput), "pending", "missing_evidence_ref",
                    "data_ref 空对象");
    }
    {
        json jsInput = robotSample();
        jsInput["data_ref"]["attempts_ref"] = json::object();
        checkStatus(inspect(jsInput), "pending", "missing_evidence_ref",
                    "data_ref 固定引用不完整");
    }
    {
        json jsInput = robotSample();
        jsInput["data_ref"].erase("session_evidence_ref");
        checkStatus(inspect(jsInput), "pending", "missing_evidence_ref",
                    "robot data_ref 缺 session 证据");
    }
    {
        json jsInput = offlineSample();
        jsInput["data_ref"]["split"] = "test";
        const json jsResult = inspect(jsInput);
        checkStatus(jsResult, "malformed", "split_role_conflict",
                    "validation 与 test split 冲突");
        check(jsResult["feedback"].is_null() && jsResult["groups"].empty(),
              "冲突拒绝时不回显指标");
    }
    {
        json jsInput = offlineSample();
        jsInput["dataset_role"] = "diagnostic";
        jsInput["data_ref"]["split"] = "test";
        const json jsResult = inspect(jsInput);
        checkStatus(jsResult, "malformed", "split_role_conflict",
                    "diagnostic 与 test split 冲突");
        check(jsResult["feedback"].is_null() && jsResult["groups"].empty(),
              "diagnostic test 拒绝时不回显指标");
    }
    {
        json jsInput = offlineSample();
        jsInput["dataset_role"] = "diagnostic";
        jsInput["data_ref"]["split"] = "val";
        checkStatus(inspect(jsInput), "unverified", "",
                    "diagnostic 与 val split 仍支持");
    }
    {
        json jsInput = offlineSample();
        jsInput["data_ref"]["split"] = "val_test";
        checkStatus(inspect(jsInput), "malformed", "mixed_split",
                    "混合 split 被拒绝");
    }
    {
        json jsInput = offlineSample();
        jsInput["data_ref"]["split"] = 1;
        checkStatus(inspect(jsInput), "malformed", "invalid_split",
                    "split 类型错误");
    }
    {
        json jsInput = offlineSample();
        jsInput["dataset_role"] = "independent_test";
        jsInput["data_ref"]["split"] = "val";
        checkStatus(inspect(jsInput), "malformed", "split_role_conflict",
                    "independent_test 与 val split 冲突");
    }
}

void testOnlineAndPathValidation() {
    {
        json jsInput = robotSample();
        jsInput["source_kind"] = "online_feedback";
        const json jsResult = inspect(jsInput);
        checkStatus(jsResult, "unverified", "", "online attempts/session 固定引用");
        check(jsResult["inspection"]["plannable"] == false,
              "online 固定引用仍不可规划");
    }
    {
        json jsInput = robotSample();
        jsInput["source_kind"] = "online_feedback";
        jsInput["data_ref"].erase("attempts_ref");
        checkStatus(inspect(jsInput), "pending", "missing_evidence_ref",
                    "online 仅 session 证据为 pending");
    }
    {
        json jsInput = robotSample();
        jsInput["source_kind"] = "online_feedback";
        jsInput["data_ref"].erase("session_evidence_ref");
        checkStatus(inspect(jsInput), "pending", "missing_evidence_ref",
                    "online 仅 attempts 证据为 pending");
    }
    {
        json jsInput = robotSample();
        jsInput["model_evidence_refs"][0]["path"] = "/tmp/local-model.json";
        checkStatus(inspect(jsInput), "malformed", "invalid_refs",
                    "绝对本地引用路径被拒绝");
    }
    {
        json jsInput = robotSample();
        jsInput["model_evidence_refs"][0]["path"] = "../local-model.json";
        checkStatus(inspect(jsInput), "malformed", "invalid_refs",
                    "遍历引用路径被拒绝");
    }
}

void testUnsupportedAndMalformed() {
    {
        json jsInput = robotSample();
        jsInput["schema_version"] = 2;
        checkStatus(inspect(jsInput), "unsupported", "schema_version_unsupported",
                    "不支持 schema");
    }
    {
        json jsInput = robotSample();
        jsInput["source_kind"] = "some_future_source";
        checkStatus(inspect(jsInput), "unsupported", "source_kind_unsupported",
                    "不支持 source_kind");
    }
    {
        json jsInput = robotSample();
        jsInput["dataset_role"] = "some_future_role";
        checkStatus(inspect(jsInput), "unsupported", "dataset_role_unsupported",
                    "不支持 dataset_role");
    }
    {
        json jsInput = robotSample();
        jsInput["groups"][0]["metrics"][0]["value"] = 0.5;
        checkStatus(inspect(jsInput), "malformed", "invalid_metrics",
                    "零分母比率必须 value=null");
    }
    {
        json jsInput = robotSample();
        jsInput["groups"][0]["metrics"][0].erase("numerator");
        checkStatus(inspect(jsInput), "malformed", "invalid_metrics",
                    "ratio 缺 numerator");
    }
    {
        json jsInput = robotSample();
        jsInput["groups"][0]["sample_counts"]["attempts"] = "30";
        checkStatus(inspect(jsInput), "malformed", "invalid_counts",
                    "计数不能是字符串");
    }
    {
        json jsInput = robotSample();
        jsInput["revision"] = 0;
        checkStatus(inspect(jsInput), "malformed", "invalid_envelope",
                    "revision 必须为正");
    }
    {
        json jsInput = json::array();
        checkStatus(inspect(jsInput), "malformed", "invalid_envelope",
                    "顶层必须是对象");
    }
    checkStatus(inspectRaw("not json"), "malformed", "json_invalid", "非法 JSON");
    checkStatus(inspectRaw(R"json({"schema_version":1,"schema_version":2})json"),
                "malformed", "json_invalid", "重复键");
    checkStatus(inspectRaw(std::string_view("\xC3\x28", 2)), "malformed", "json_invalid",
                "非法 UTF-8");
    {
        json jsInput = robotSample();
        jsInput["model_ref"]["release_sha256"] = "abc";
        checkStatus(inspect(jsInput), "malformed", "invalid_model_ref",
                    "model_ref 身份摘要非法");
    }
}

void testPendingConditions() {
    {
        json jsInput = robotSample();
        jsInput["groups"] = json::array();
        checkStatus(inspect(jsInput), "pending", "empty_groups", "空 groups");
    }
    {
        json jsInput = robotSample();
        jsInput["data_ref"] = nullptr;
        checkStatus(inspect(jsInput), "pending", "missing_evidence_ref", "null data_ref");
    }
    {
        json jsInput = robotSample();
        jsInput["model_evidence_refs"] = json::array();
        checkStatus(inspect(jsInput), "pending", "missing_model_evidence_refs",
                    "空 model_evidence_refs");
    }
    {
        json jsInput = robotSample();
        jsInput["groups"][0].erase("task_id");
        checkStatus(inspect(jsInput), "pending", "missing_task_or_scene",
                    "缺少 task_id");
    }
    {
        json jsInput = robotSample();
        jsInput["groups"][0]["source_report_refs"] = json::array();
        checkStatus(inspect(jsInput), "pending", "missing_source_report_refs",
                    "空 source_report_refs");
    }
    {
        json jsInput = robotSample();
        jsInput["groups"][0]["sample_counts"] = json::object();
        checkStatus(inspect(jsInput), "pending", "missing_sample_counts",
                    "空 sample_counts");
    }
    {
        json jsInput = robotSample();
        jsInput["groups"][0]["case_refs"] = json::array();
        jsInput["groups"][0].erase("case_gap_reason");
        checkStatus(inspect(jsInput), "pending", "missing_case_refs",
                    "空 case_refs 且无说明");
    }
    {
        json jsInput = robotSample();
        jsInput["groups"][0]["case_refs"] = json::array();
        jsInput["groups"][0]["case_gap_reason"] = "";
        checkStatus(inspect(jsInput), "pending", "missing_case_refs",
                    "空 case_refs 且说明为空");
    }
    {
        json jsInput = robotSample();
        jsInput["gaps"] = json::array();
        jsInput["gaps"].push_back({{"reason", "missing_mapping"}});
        checkStatus(inspect(jsInput), "pending", "declared_gaps", "声明 gaps");
    }
}

void testTimeAndNulBoundaries() {
    for (const char *szValid : {"2026-10-15T02:00:00+08:00", "2026-10-15T02:00:00-05:30",
                                "2026-10-15T02:00:00.500Z"}) {
        json jsInput = robotSample();
        jsInput["produced_at"] = szValid;
        checkStatus(inspect(jsInput), "unverified", "", std::string("有效时间 ") + szValid);
    }
    for (const char *szInvalid : {"2026-02-30T00:00:00Z", "2026-10-15T99:99:99Z",
                                  "2026-10-15T02:00:00+99:99"}) {
        json jsInput = robotSample();
        jsInput["produced_at"] = szInvalid;
        checkStatus(inspect(jsInput), "malformed", "invalid_time",
                    std::string("非法时间 ") + szInvalid);
    }
    {
        std::string strPayload = robotSample().dump();
        strPayload.push_back('\0');
        checkStatus(inspectRaw(strPayload), "malformed", "json_invalid",
                    "尾部字面 NUL 被拒绝");
    }
    {
        std::string strPayload = "{\"feedback_id\":\"a";
        strPayload.push_back('\0');
        strPayload += "b\"}";
        checkStatus(inspectRaw(strPayload), "malformed", "json_invalid",
                    "任意位置字面 NUL 被拒绝");
    }
    {
        json jsInput = robotSample();
        const std::string strEscaped("a\0b", 3);
        jsInput["groups"][0]["source_conclusion"] = strEscaped;
        const json jsResult = inspect(jsInput);
        checkStatus(jsResult, "unverified", "", "合法转义 NUL");
        check(jsResult["groups"][0]["source_conclusion"].get<std::string>() == strEscaped,
              "合法转义 NUL：字符串按原值保留");
    }
}

void testBoundsAndParserCaps() {
    {
        json jsInput = {{"payload", json::array()}};
        for (int nIndex = 0; nIndex < 70000; ++nIndex) {
            jsInput["payload"].push_back(0);
        }
        checkStatus(inspect(jsInput), "unsupported", "inspection_limit_exceeded",
                    "节点预算");
    }
    {
        json jsNested = json::array();
        for (int nIndex = 0; nIndex < 70; ++nIndex) {
            jsNested = json::array({jsNested});
        }
        json jsInput = {{"payload", jsNested}};
        checkStatus(inspect(jsInput), "unsupported", "inspection_limit_exceeded",
                    "递归深度预算");
    }
    {
        json jsInput = robotSample();
        jsInput["groups"] = json::array();
        for (int nIndex = 0; nIndex < 65; ++nIndex) {
            jsInput["groups"].push_back(json::object());
        }
        checkStatus(inspect(jsInput), "unsupported", "inspection_limit_exceeded",
                    "group 上限");
    }
    {
        json jsInput = robotSample();
        jsInput["groups"][0]["metrics"] = json::array();
        for (int nIndex = 0; nIndex < 33; ++nIndex) {
            jsInput["groups"][0]["metrics"].push_back(json::object());
        }
        checkStatus(inspect(jsInput), "unsupported", "inspection_limit_exceeded",
                    "metric 上限");
    }
    {
        json jsInput = robotSample();
        jsInput["model_evidence_refs"] = json::array();
        for (int nIndex = 0; nIndex < 33; ++nIndex) {
            jsInput["model_evidence_refs"].push_back(json::object());
        }
        checkStatus(inspect(jsInput), "unsupported", "inspection_limit_exceeded",
                    "引用数组上限");
    }
    {
        json jsInput = robotSample();
        jsInput["feedback_id"] = std::string(kActiveLearningFeedbackMaxStringBytes + 1, 'x');
        checkStatus(inspect(jsInput), "unsupported", "inspection_limit_exceeded",
                    "字符串上限");
    }
    {
        const std::string strTooLarge(kActiveLearningFeedbackMaxBytes + 1, ' ');
        checkStatus(inspectRaw(strTooLarge), "unsupported", "inspection_limit_exceeded",
                    "输入字节上限");
    }
}

}  // namespace

int main() {
    testOfflineSampleProjection();
    testIndependentTestWithGaps();
    testRobotSampleFloatsNullZero();
    testFixedRefsAndSplits();
    testOnlineAndPathValidation();
    testUnsupportedAndMalformed();
    testPendingConditions();
    testTimeAndNulBoundaries();
    testBoundsAndParserCaps();

    std::cout << "主动学习反馈观察：" << g_nChecks << " 项检查，失败 " << g_nFailures
              << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
