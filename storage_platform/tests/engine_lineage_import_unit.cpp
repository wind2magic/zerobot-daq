/**
 * @file engine_lineage_import_unit.cpp
 * @brief 血缘导入计划的整批一致性、逐项裁决与确定性单测。
 *
 * 约束：
 *   - 只构造内存 JSON；不读文件、不访问网络、不使用时钟。
 *   - 断言对应 docs/data-lineage-design.md §5.1、§10、§11.2、§12 的交付/状态判据。
 */

#include <cstdint>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "engine/lineage_import.h"
#include "support/engine_unit_support.h"

namespace {

using sp::Json;
using sp::engine::lineage::ImportItemStatus;
using sp::engine::lineage::ImportPlan;
using sp::engine::lineage::importItemStatusText;
using sp::engine::lineage::planLineageImport;

constexpr char kTransferId[] = "transfer-lineage-import-001";
constexpr char kCreatedAt[] = "2026-11-11T00:00:00Z";
constexpr char kIndexPath[] = "lineage-index.json";
constexpr char kRunPath[] = "run-record.json";
constexpr char kEpisodesPath[] = "episodes/summaries.jsonl";
constexpr char kSnapshotPath[] = "snapshots/snapshot.json";

constexpr char kCodeInvalidIndex[] = "lineage_invalid_index";
constexpr char kCodeInvalidManifest[] = "lineage_invalid_manifest";
constexpr char kCodeCapacityExceeded[] = "lineage_capacity_exceeded";

constexpr char kStatusAccepted[] = "accepted";
constexpr char kStatusInvalid[] = "invalid";
constexpr char kStatusUnsupported[] = "unsupported";

constexpr char kReasonPayload[] = "INVALID_PAYLOAD";
constexpr char kReasonParser[] = "UNSUPPORTED_PARSER";
constexpr char kReasonForbidden[] = "FORBIDDEN_RECORD_TYPE";
constexpr char kReasonCorrection[] = "INVALID_CORRECTION";

std::string sha(char cChar) { return std::string(64, cChar); }

Json makeFileEntry(const std::string &strPath, const std::string &strSha, int64_t i64Size) {
    return Json{{"path", strPath}, {"size_bytes", i64Size}, {"sha256", strSha}};
}

Json pointerLocator(const std::string &strValue) {
    return Json{{"kind", "json_pointer"}, {"value", strValue}};
}

Json lineLocator(int64_t i64Line) {
    return Json{{"kind", "jsonl_line"}, {"value", i64Line}};
}

Json makeRecord(const std::string &strType, const std::string &strId, const std::string &strPath,
                const std::string &strSha, const Json &jsLocator) {
    return Json{
        {"record_type", strType},
        {"payload_schema_version", 1},
        {"record_id", strId},
        {"producer", Json{{"component", "training-fixture/export"},
                          {"version", "synthetic-001"}}},
        {"occurred_at", kCreatedAt},
        {"event_seq", nullptr},
        {"source", Json{{"path", strPath}, {"sha256", strSha}, {"locator", jsLocator}}},
        {"correction", nullptr},
    };
}

Json makeBaseManifest() {
    return Json{
        {"schema_version", 1},
        {"transfer_id", kTransferId},
        {"created_at", kCreatedAt},
        {"files", Json::array({makeFileEntry(kIndexPath, sha('a'), 4096),
                               makeFileEntry(kRunPath, sha('b'), 512),
                               makeFileEntry(kEpisodesPath, sha('c'), 256),
                               makeFileEntry(kSnapshotPath, sha('d'), 1024)})},
        {"external_refs", Json::array()},
    };
}

Json makeBaseIndex() {
    Json jsIndex = Json{
        {"schema_version", 1},
        {"transfer_id", kTransferId},
        {"created_at", kCreatedAt},
        {"records", Json::array()},
    };
    jsIndex["records"].push_back(
        makeRecord("training_run", "run-1/source/r1", kRunPath, sha('b'), pointerLocator("")));
    jsIndex["records"].push_back(makeRecord("episode_summary", "attempt-1/summary/r1",
                                            kEpisodesPath, sha('c'), lineLocator(1)));
    jsIndex["records"].push_back(makeRecord("platform_snapshot", "snapshot-1/frozen/r1",
                                            kSnapshotPath, sha('d'),
                                            pointerLocator("/episodes/0")));
    jsIndex["records"][2]["producer"] =
        Json{{"component", "platform/platform_snapshot"}, {"version", "native@1"}};
    return jsIndex;
}

Json makeSingleRecordManifest() {
    return Json{
        {"schema_version", 1},
        {"transfer_id", kTransferId},
        {"created_at", kCreatedAt},
        {"files", Json::array({makeFileEntry(kRunPath, sha('b'), 512)})},
        {"external_refs", Json::array()},
    };
}

Json makeSingleRecordIndex() {
    return Json{
        {"schema_version", 1},
        {"transfer_id", kTransferId},
        {"created_at", kCreatedAt},
        {"records", Json::array({makeRecord("training_run", "run-1/source/r1", kRunPath,
                                            sha('b'), pointerLocator(""))})},
    };
}

// 键顺序刻意打乱的等价输入；用于证明计划与对象键顺序无关。
std::string permutedIndexText() {
    std::string strText = "{\"records\":[{\"source\":{\"locator\":{\"value\":\"\",";
    strText += "\"kind\":\"json_pointer\"},\"sha256\":\"";
    strText += sha('b');
    strText += "\",\"path\":\"";
    strText += kRunPath;
    strText += "\"},\"correction\":null,\"event_seq\":null,\"occurred_at\":\"";
    strText += kCreatedAt;
    strText += "\",\"producer\":{\"version\":\"synthetic-001\",";
    strText += "\"component\":\"training-fixture/export\"},\"record_id\":";
    strText += "\"run-1/source/r1\",\"payload_schema_version\":1,";
    strText += "\"record_type\":\"training_run\"}],\"created_at\":\"";
    strText += kCreatedAt;
    strText += "\",\"transfer_id\":\"";
    strText += kTransferId;
    strText += "\",\"schema_version\":1}";
    return strText;
}

std::string permutedManifestText() {
    std::string strText = "{\"external_refs\":[],\"files\":[{\"sha256\":\"";
    strText += sha('b');
    strText += "\",\"size_bytes\":512,\"path\":\"";
    strText += kRunPath;
    strText += "\"}],\"created_at\":\"";
    strText += kCreatedAt;
    strText += "\",\"transfer_id\":\"";
    strText += kTransferId;
    strText += "\",\"schema_version\":1}";
    return strText;
}

ImportPlan planOf(const Json &jsIndex, const Json &jsManifest) {
    ImportPlan plan;
    (void)planLineageImport(jsIndex, jsManifest, plan);
    return plan;
}

Json planToJson(const ImportPlan &plan) {
    Json jsItems = Json::array();
    for (const auto &item : plan.m_vItems) {
        jsItems.push_back(Json{{"ordinal", item.m_nOrdinal},
                               {"record_type", item.m_strRecordType},
                               {"record_id", item.m_strRecordId},
                               {"status", item.m_strStatus},
                               {"reason", item.m_strReasonCode},
                               {"producer", item.m_jsProducer},
                               {"source", item.m_jsSource}});
    }
    return Json{{"ok", plan.m_bOk},
                {"code", plan.m_strErrorCode},
                {"message", plan.m_strErrorMessage},
                {"transfer_id", plan.m_strTransferId},
                {"items", jsItems}};
}

void checkItem(const ImportPlan &plan, size_t nIndex, const std::string &strStatus,
               const std::string &strReason, const std::string &strWhat) {
    check(plan.m_vItems.size() > nIndex, strWhat + "：存在计划项");
    if (plan.m_vItems.size() <= nIndex) {
        return;
    }
    check(plan.m_vItems[nIndex].m_strStatus == strStatus,
          strWhat + "：status 应为 " + strStatus + "（实际 " +
              plan.m_vItems[nIndex].m_strStatus + "）");
    check(plan.m_vItems[nIndex].m_strReasonCode == strReason,
          strWhat + "：reason 应为 " + strReason + "（实际 " +
              plan.m_vItems[nIndex].m_strReasonCode + "）");
}

void checkRejected(const Json &jsIndex, const Json &jsManifest, const std::string &strCode,
                   const std::string &strWhat) {
    const ImportPlan plan = planOf(jsIndex, jsManifest);
    check(!plan.m_bOk, strWhat + "：整批拒绝");
    check(plan.m_strErrorCode == strCode,
          strWhat + "：错误码应为 " + strCode + "（实际 " + plan.m_strErrorCode + "）");
    check(!plan.m_strErrorMessage.empty(), strWhat + "：给出原因");
    check(plan.m_vItems.empty(), strWhat + "：不产生逐项计划");
}

void testStatusText() {
    check(std::string(importItemStatusText(ImportItemStatus::kAccepted)) == "accepted",
          "状态文本：accepted");
    check(std::string(importItemStatusText(ImportItemStatus::kAlreadyReceived)) ==
              "already_received",
          "状态文本：already_received");
    check(std::string(importItemStatusText(ImportItemStatus::kPendingReference)) ==
              "pending_reference",
          "状态文本：pending_reference");
    check(std::string(importItemStatusText(ImportItemStatus::kInvalid)) == "invalid",
          "状态文本：invalid");
    check(std::string(importItemStatusText(ImportItemStatus::kConflict)) == "conflict",
          "状态文本：conflict");
    check(std::string(importItemStatusText(ImportItemStatus::kUnsupported)) == "unsupported",
          "状态文本：unsupported");
    check(std::string(importItemStatusText(ImportItemStatus::kCanceled)) == "canceled",
          "状态文本：canceled");
}

void testValidBatch() {
    ImportPlan plan;
    check(planLineageImport(makeBaseIndex(), makeBaseManifest(), plan), "合法批次返回 true");
    check(plan.m_bOk, "合法批次 m_bOk=true");
    check(plan.m_strErrorCode.empty() && plan.m_strErrorMessage.empty(), "合法批次无错误");
    check(plan.m_strTransferId == kTransferId, "计划携带 transfer_id");
    check(plan.m_vItems.size() == 3, "三条记录生成三项");
    if (plan.m_vItems.size() != 3) {
        return;
    }
    for (size_t nIndex = 0; nIndex < plan.m_vItems.size(); ++nIndex) {
        check(plan.m_vItems[nIndex].m_nOrdinal == nIndex, "计划项序号从 0 递增");
        checkItem(plan, nIndex, kStatusAccepted, "", "合法记录");
    }
    check(plan.m_vItems[0].m_strRecordId == "run-1/source/r1", "第一项按 index 顺序");
    check(plan.m_vItems[1].m_strRecordId == "attempt-1/summary/r1", "第二项按 index 顺序");
    check(plan.m_vItems[2].m_strRecordId == "snapshot-1/frozen/r1", "第三项按 index 顺序");
    check(plan.m_vItems[0].m_strRecordType == "training_run", "计划项保留 record_type");
    check(plan.m_vItems[0].m_jsProducer.is_object() &&
              plan.m_vItems[0].m_jsProducer["component"] == "training-fixture/export",
          "计划项复制 producer");
    check(plan.m_vItems[0].m_jsSource.is_object() &&
              plan.m_vItems[0].m_jsSource["path"] == kRunPath,
          "计划项复制 source");
    check(plan.m_vItems[0].m_jsSource["locator"]["kind"] == "json_pointer",
          "计划项保留 locator");
    check(plan.m_vItems[2].m_jsProducer["component"] == "platform/platform_snapshot",
          "平台记录保留平台 producer");
}

void testTransferIdentity() {
    Json jsManifest = makeBaseManifest();
    jsManifest["transfer_id"] = "transfer-other-001";
    checkRejected(makeBaseIndex(), jsManifest, kCodeInvalidManifest, "transfer_id 不一致");

    Json jsManifestTime = makeBaseManifest();
    jsManifestTime["created_at"] = "2026-11-11T08:00:00+08:00";
    checkRejected(makeBaseIndex(), jsManifestTime, kCodeInvalidManifest,
                  "created_at 文本不一致（同一时刻的不同写法也拒绝）");

    Json jsIndexTime = makeBaseIndex();
    jsIndexTime["created_at"] = "2026-11-11 00:00:00";
    checkRejected(jsIndexTime, makeBaseManifest(), kCodeInvalidIndex, "index.created_at 格式非法");

    Json jsManifestBadTime = makeBaseManifest();
    jsManifestBadTime["created_at"] = "2026-13-01T00:00:00Z";
    checkRejected(makeBaseIndex(), jsManifestBadTime, kCodeInvalidManifest,
                  "manifest.created_at 日历非法");

    Json jsIndexEmptyId = makeBaseIndex();
    jsIndexEmptyId["transfer_id"] = "";
    checkRejected(jsIndexEmptyId, makeBaseManifest(), kCodeInvalidIndex, "index.transfer_id 为空");

    Json jsManifestLongId = makeBaseManifest();
    jsManifestLongId["transfer_id"] = std::string(257, 't');
    checkRejected(makeBaseIndex(), jsManifestLongId, kCodeInvalidManifest,
                  "manifest.transfer_id 超长");
}

void testManifestStructure() {
    checkRejected(makeBaseIndex(), Json(1), kCodeInvalidManifest, "manifest 不是对象");

    Json jsMissingRefs = makeBaseManifest();
    jsMissingRefs.erase("external_refs");
    checkRejected(makeBaseIndex(), jsMissingRefs, kCodeInvalidManifest, "manifest 缺 external_refs");

    Json jsUnknown = makeBaseManifest();
    jsUnknown["checksums"] = "checksums.sha256";
    checkRejected(makeBaseIndex(), jsUnknown, kCodeInvalidManifest, "manifest 含未知字段");

    Json jsVersion2 = makeBaseManifest();
    jsVersion2["schema_version"] = 2;
    checkRejected(makeBaseIndex(), jsVersion2, kCodeInvalidManifest, "manifest 版本不支持");

    Json jsVersionText = makeBaseManifest();
    jsVersionText["schema_version"] = "1";
    checkRejected(makeBaseIndex(), jsVersionText, kCodeInvalidManifest, "manifest 版本不是整数");

    Json jsFilesText = makeBaseManifest();
    jsFilesText["files"] = "run-record.json";
    checkRejected(makeBaseIndex(), jsFilesText, kCodeInvalidManifest, "manifest.files 不是数组");

    Json jsFilesEmpty = makeBaseManifest();
    jsFilesEmpty["files"] = Json::array();
    checkRejected(makeBaseIndex(), jsFilesEmpty, kCodeInvalidManifest, "manifest.files 为空");

    Json jsRefsText = makeBaseManifest();
    jsRefsText["external_refs"] = Json::object();
    checkRejected(makeBaseIndex(), jsRefsText, kCodeInvalidManifest,
                  "manifest.external_refs 不是数组");

    Json jsDuplicate = makeBaseManifest();
    jsDuplicate["files"].push_back(makeFileEntry(kRunPath, sha('e'), 512));
    checkRejected(makeBaseIndex(), jsDuplicate, kCodeInvalidManifest, "manifest 文件路径重复");

    Json jsPrefix = makeBaseManifest();
    jsPrefix["files"].push_back(makeFileEntry("directory", sha('e'), 1));
    jsPrefix["files"].push_back(makeFileEntry("directory/file.json", sha('f'), 1));
    checkRejected(makeBaseIndex(), jsPrefix, kCodeInvalidManifest, "manifest 文件/目录前缀冲突");

    Json jsBadSize = makeBaseManifest();
    jsBadSize["files"][0]["size_bytes"] = -1;
    checkRejected(makeBaseIndex(), jsBadSize, kCodeInvalidManifest, "manifest size_bytes 为负");

    Json jsFloatSize = makeBaseManifest();
    jsFloatSize["files"][0]["size_bytes"] = 1.5;
    checkRejected(makeBaseIndex(), jsFloatSize, kCodeInvalidManifest,
                  "manifest size_bytes 不是整数");

    Json jsUpperSha = makeBaseManifest();
    jsUpperSha["files"][0]["sha256"] = std::string(64, 'A');
    checkRejected(makeBaseIndex(), jsUpperSha, kCodeInvalidManifest, "manifest sha256 大写被拒");

    Json jsShortSha = makeBaseManifest();
    jsShortSha["files"][0]["sha256"] = sha('a').substr(0, 63);
    checkRejected(makeBaseIndex(), jsShortSha, kCodeInvalidManifest, "manifest sha256 长度错误");

    Json jsManyFiles = makeBaseManifest();
    jsManyFiles["files"] = Json::array();
    for (size_t nIndex = 0; nIndex <= 10000; ++nIndex) {
        jsManyFiles["files"].push_back(Json::object());
    }
    checkRejected(makeBaseIndex(), jsManyFiles, kCodeCapacityExceeded, "文件数超过 10000");

    Json jsManyRefs = makeBaseManifest();
    jsManyRefs["external_refs"] = Json::array();
    for (size_t nIndex = 0; nIndex <= 10000; ++nIndex) {
        jsManyRefs["external_refs"].push_back(Json::object());
    }
    checkRejected(makeBaseIndex(), jsManyRefs, kCodeCapacityExceeded, "external_refs 超过 10000");
}

void testUnsafeManifestPaths() {
    const std::vector<std::pair<std::string, std::string>> vCases = {
        {"/abs.json", "绝对路径"},
        {"../escape.json", "上跳路径"},
        {"a/../b.json", "中间上跳"},
        {"./a.json", "当前目录前缀"},
        {"a/", "结尾斜杠"},
        {"a//b.json", "空路径段"},
        {"a\\b.json", "反斜杠"},
        {"a:b.json", "冒号"},
        {std::string("a\x01") + "b.json", "控制字符"},
        {std::string("a\0b.json", 8), "NUL 字符"},
        {"..", "纯上跳段"},
        {".", "纯当前段"},
        {"a/./b.json", "中间当前目录段"},
        {std::string(1025, 'a'), "超长路径"},
        {std::string("\xff") + ".json", "非法 UTF-8"},
    };
    for (const auto &[strPath, strWhat] : vCases) {
        Json jsManifest = makeBaseManifest();
        jsManifest["files"][0]["path"] = strPath;
        checkRejected(makeBaseIndex(), jsManifest, kCodeInvalidManifest,
                      "manifest 路径拒绝：" + strWhat);
    }
}

void testIndexStructure() {
    checkRejected(Json(1), makeBaseManifest(), kCodeInvalidIndex, "index 不是对象");

    Json jsMissingRecords = makeBaseIndex();
    jsMissingRecords.erase("records");
    checkRejected(jsMissingRecords, makeBaseManifest(), kCodeInvalidIndex, "index 缺 records");

    Json jsUnknown = makeBaseIndex();
    jsUnknown["payloads"] = Json::array();
    checkRejected(jsUnknown, makeBaseManifest(), kCodeInvalidIndex, "index 含未知字段");

    Json jsVersion2 = makeBaseIndex();
    jsVersion2["schema_version"] = 2;
    checkRejected(jsVersion2, makeBaseManifest(), kCodeInvalidIndex, "index 版本不支持");

    Json jsRecordsText = makeBaseIndex();
    jsRecordsText["records"] = Json::object();
    checkRejected(jsRecordsText, makeBaseManifest(), kCodeInvalidIndex, "index.records 不是数组");

    Json jsRecordsEmpty = makeBaseIndex();
    jsRecordsEmpty["records"] = Json::array();
    checkRejected(jsRecordsEmpty, makeBaseManifest(), kCodeInvalidIndex, "index.records 为空");

    Json jsManyRecords = makeBaseIndex();
    jsManyRecords["records"] = Json::array();
    for (size_t nIndex = 0; nIndex <= 10000; ++nIndex) {
        jsManyRecords["records"].push_back(Json::object());
    }
    checkRejected(jsManyRecords, makeBaseManifest(), kCodeCapacityExceeded, "记录数超过 10000");

    Json jsDuplicate = makeBaseIndex();
    jsDuplicate["records"].push_back(jsDuplicate["records"][0]);
    checkRejected(jsDuplicate, makeBaseManifest(), kCodeInvalidIndex, "重复的 (record_type, id)");

    Json jsDuplicateOtherProducer = jsDuplicate;
    jsDuplicateOtherProducer["records"][3]["producer"]["component"] = "other/export";
    checkRejected(jsDuplicateOtherProducer, makeBaseManifest(), kCodeInvalidIndex,
                  "重复判定不看 producer");

    Json jsVersionHigh = makeBaseIndex();
    jsVersionHigh["records"][0]["payload_schema_version"] = 2;
    checkRejected(jsVersionHigh, makeBaseManifest(), kCodeInvalidIndex,
                  "已注册类型 payload 版本不支持");

    Json jsVersionZero = makeBaseIndex();
    jsVersionZero["records"][0]["payload_schema_version"] = 0;
    checkRejected(jsVersionZero, makeBaseManifest(), kCodeInvalidIndex,
                  "payload 版本 0 不在注册表");

    Json jsUnlisted = makeBaseIndex();
    jsUnlisted["records"][0]["source"]["path"] = "unlisted.json";
    checkRejected(jsUnlisted, makeBaseManifest(), kCodeInvalidIndex, "source.path 未列入清单");

    Json jsHashMismatch = makeBaseIndex();
    jsHashMismatch["records"][0]["source"]["sha256"] = sha('e');
    checkRejected(jsHashMismatch, makeBaseManifest(), kCodeInvalidIndex,
                  "source.sha256 与清单不一致");

    // 字节级 HASH_MISMATCH 由读取阶段判定；索引声明一致即受理。
    const ImportPlan plan = planOf(makeBaseIndex(), makeBaseManifest());
    check(plan.m_bOk, "声明一致的记录不因未读文件被拒");
    checkItem(plan, 0, kStatusAccepted, "", "未读文件仍为 accepted");
}

void testClassification() {
    Json jsForbidden = makeBaseIndex();
    jsForbidden["records"][0]["producer"]["component"] = "platform/training_run";
    ImportPlan plan = planOf(jsForbidden, makeBaseManifest());
    check(plan.m_bOk, "外部类型冒用平台命名空间时整批仍可受理");
    checkItem(plan, 0, kStatusInvalid, kReasonForbidden, "外部类型冒用平台命名空间");
    checkItem(plan, 1, kStatusAccepted, "", "同批其它记录不受影响");

    Json jsSimilar = makeBaseIndex();
    jsSimilar["records"][0]["producer"]["component"] = "platformx/training_run";
    plan = planOf(jsSimilar, makeBaseManifest());
    check(plan.m_bOk, "相似前缀不触发命名空间拒绝");
    checkItem(plan, 0, kStatusAccepted, "", "platformx/ 不是平台保留命名空间");

    Json jsUnknown = makeBaseIndex();
    jsUnknown["records"][0]["record_type"] = "unknown_fact";
    plan = planOf(jsUnknown, makeBaseManifest());
    check(plan.m_bOk, "未注册类型不终止整批");
    checkItem(plan, 0, kStatusUnsupported, kReasonParser, "未注册 record_type");

    Json jsUnknownFake = makeBaseIndex();
    jsUnknownFake["records"][0]["record_type"] = "unknown_fact";
    jsUnknownFake["records"][0]["producer"]["component"] = "platform/unknown_fact";
    plan = planOf(jsUnknownFake, makeBaseManifest());
    check(plan.m_bOk, "未注册类型冒用命名空间时整批仍可受理");
    checkItem(plan, 0, kStatusInvalid, kReasonForbidden,
              "命名空间拒绝先于未注册解析器");

    Json jsBogusPlatform = makeBaseIndex();
    jsBogusPlatform["records"][0]["record_type"] = "platform_bogus";
    jsBogusPlatform["records"][0]["producer"]["component"] = "platform/platform_bogus";
    plan = planOf(jsBogusPlatform, makeBaseManifest());
    check(plan.m_bOk, "platform_ 前缀的未注册类型不终止整批");
    checkItem(plan, 0, kStatusUnsupported, kReasonParser, "platform_ 未注册类型为 unsupported");

    Json jsPlatformExternal = makeBaseIndex();
    jsPlatformExternal["records"][0]["record_type"] = "platform_package";
    jsPlatformExternal["records"][0]["producer"]["component"] = "external/adapter";
    plan = planOf(jsPlatformExternal, makeBaseManifest());
    check(plan.m_bOk, "平台类型仅按注册表裁决");
    checkItem(plan, 0, kStatusAccepted, "", "平台类型由内部适配器负责");
}

void testCorrections() {
    const Json jsCorrection = Json{{"supersedes_record_id", "run-1/source/r0"},
                                   {"corrected_by", "training-fixture/export"},
                                   {"corrected_at", kCreatedAt},
                                   {"reason", "修正先前声明"}};

    Json jsValid = makeBaseIndex();
    jsValid["records"][0]["correction"] = jsCorrection;
    ImportPlan plan = planOf(jsValid, makeBaseManifest());
    check(plan.m_bOk, "合法更正所在批次受理");
    checkItem(plan, 0, kStatusAccepted, "", "合法更正");

    Json jsSame = makeBaseIndex();
    jsSame["records"][0]["correction"] = jsCorrection;
    jsSame["records"][0]["correction"]["supersedes_record_id"] = "run-1/source/r1";
    plan = planOf(jsSame, makeBaseManifest());
    checkItem(plan, 0, kStatusInvalid, kReasonCorrection, "更正不能指向自身");

    Json jsEmptyReason = makeBaseIndex();
    jsEmptyReason["records"][0]["correction"] = jsCorrection;
    jsEmptyReason["records"][0]["correction"]["reason"] = "";
    plan = planOf(jsEmptyReason, makeBaseManifest());
    checkItem(plan, 0, kStatusInvalid, kReasonCorrection, "更正理由为空");

    Json jsBadTime = makeBaseIndex();
    jsBadTime["records"][0]["correction"] = jsCorrection;
    jsBadTime["records"][0]["correction"]["corrected_at"] = "2026-02-30T00:00:00Z";
    plan = planOf(jsBadTime, makeBaseManifest());
    checkItem(plan, 0, kStatusInvalid, kReasonCorrection, "更正时间日历非法");

    Json jsMissingBy = makeBaseIndex();
    jsMissingBy["records"][0]["correction"] = jsCorrection;
    jsMissingBy["records"][0]["correction"].erase("corrected_by");
    plan = planOf(jsMissingBy, makeBaseManifest());
    checkItem(plan, 0, kStatusInvalid, kReasonCorrection, "更正缺少 corrected_by");

    Json jsEmptySupersedes = makeBaseIndex();
    jsEmptySupersedes["records"][0]["correction"] = jsCorrection;
    jsEmptySupersedes["records"][0]["correction"]["supersedes_record_id"] = "";
    plan = planOf(jsEmptySupersedes, makeBaseManifest());
    checkItem(plan, 0, kStatusInvalid, kReasonCorrection, "更正父记录 ID 为空");

    Json jsUnknownField = makeBaseIndex();
    jsUnknownField["records"][0]["correction"] = jsCorrection;
    jsUnknownField["records"][0]["correction"]["actor"] = "someone";
    plan = planOf(jsUnknownField, makeBaseManifest());
    checkItem(plan, 0, kStatusInvalid, kReasonCorrection, "更正含未知字段");

    Json jsStringCorrection = makeBaseIndex();
    jsStringCorrection["records"][0]["correction"] = "改正";
    plan = planOf(jsStringCorrection, makeBaseManifest());
    checkItem(plan, 0, kStatusInvalid, kReasonPayload, "correction 不是对象或 null");
}

void testLocators() {
    struct LocatorCase {
        Json m_jsLocator;
        std::string m_strStatus;
        std::string m_strReason;
        std::string m_strWhat;
    };
    const std::vector<LocatorCase> vCases = {
        {pointerLocator(""), kStatusAccepted, "", "空 JSON Pointer"},
        {pointerLocator("/episodes/0"), kStatusAccepted, "", "合法 JSON Pointer"},
        {pointerLocator("/a~0b"), kStatusAccepted, "", "合法 ~ 转义"},
        {pointerLocator("a"), kStatusInvalid, kReasonPayload, "JSON Pointer 缺少 / 前缀"},
        {pointerLocator("/a~2b"), kStatusInvalid, kReasonPayload, "非法 ~ 转义"},
        {pointerLocator("/a~"), kStatusInvalid, kReasonPayload, "结尾 ~ 转义"},
        {lineLocator(1), kStatusAccepted, "", "合法 JSONL 行号"},
        {lineLocator(0), kStatusInvalid, kReasonPayload, "JSONL 行号 0"},
        {lineLocator(-1), kStatusInvalid, kReasonPayload, "JSONL 行号负数"},
        {Json{{"kind", "jsonl_line"}, {"value", 1.5}}, kStatusInvalid, kReasonPayload,
         "JSONL 行号是浮点"},
        {Json{{"kind", "jsonl_line"}, {"value", "1"}}, kStatusInvalid, kReasonPayload,
         "JSONL 行号是字符串"},
        {Json{{"kind", "yaml_path"}, {"value", "/a"}}, kStatusInvalid, kReasonPayload,
         "未知 locator.kind"},
        {Json{{"kind", "json_pointer"}}, kStatusInvalid, kReasonPayload, "locator 缺 value"},
        {Json{{"kind", "json_pointer"}, {"value", "/a"}, {"offset", 0}}, kStatusInvalid,
         kReasonPayload, "locator 含未知字段"},
    };
    for (const LocatorCase &item : vCases) {
        Json jsIndex = makeBaseIndex();
        jsIndex["records"][0]["source"]["locator"] = item.m_jsLocator;
        const ImportPlan plan = planOf(jsIndex, makeBaseManifest());
        check(plan.m_bOk, "locator 用例不拒绝整批：" + item.m_strWhat);
        checkItem(plan, 0, item.m_strStatus, item.m_strReason, item.m_strWhat);
    }
}

void testRecordShape() {
    struct ShapeCase {
        std::string m_strField;  // 空串表示整条记录替换
        Json m_jsValue;
        bool m_bRemove = false;
        std::string m_strStatus;
        std::string m_strReason;
        std::string m_strWhat;
    };
    const std::vector<ShapeCase> vCases = {
        {"", Json(7), false, kStatusInvalid, kReasonPayload, "记录不是对象"},
        {"record_type", Json(), true, kStatusInvalid, kReasonPayload, "缺 record_type"},
        {"record_id", Json(), true, kStatusInvalid, kReasonPayload, "缺 record_id"},
        {"payload_schema_version", Json(), true, kStatusInvalid, kReasonPayload,
         "缺 payload_schema_version"},
        {"producer", Json(), true, kStatusInvalid, kReasonPayload, "缺 producer"},
        {"occurred_at", Json(), true, kStatusInvalid, kReasonPayload, "缺 occurred_at"},
        {"event_seq", Json(), true, kStatusInvalid, kReasonPayload, "缺 event_seq"},
        {"source", Json(), true, kStatusInvalid, kReasonPayload, "缺 source"},
        {"correction", Json(), true, kStatusInvalid, kReasonPayload, "缺 correction"},
        {"unexpected", 1, false, kStatusInvalid, kReasonPayload, "记录含未知字段"},
        {"payload_schema_version", nullptr, false, kStatusInvalid, kReasonPayload,
         "payload 版本为 null"},
        {"payload_schema_version", 1.5, false, kStatusInvalid, kReasonPayload,
         "payload 版本是浮点"},
        {"producer", Json{{"component", "x"}}, false, kStatusInvalid, kReasonPayload,
         "producer 缺 version"},
        {"producer", Json{{"component", "x"}, {"version", "v"}, {"build", "b"}}, false,
         kStatusInvalid, kReasonPayload, "producer 含未知字段"},
        {"occurred_at", nullptr, false, kStatusAccepted, "", "occurred_at 允许 null"},
        {"occurred_at", "not-a-time", false, kStatusInvalid, kReasonPayload,
         "occurred_at 格式非法"},
        {"occurred_at", "2026-02-30T00:00:00Z", false, kStatusInvalid, kReasonPayload,
         "occurred_at 日历非法"},
        {"event_seq", 0, false, kStatusAccepted, "", "event_seq 允许 0"},
        {"event_seq", -1, false, kStatusInvalid, kReasonPayload, "event_seq 为负"},
        {"event_seq", 1.5, false, kStatusInvalid, kReasonPayload, "event_seq 是浮点"},
        {"event_seq", "1", false, kStatusInvalid, kReasonPayload, "event_seq 是字符串"},
        {"source", Json{{"path", "/abs.json"},
                        {"sha256", sha('b')},
                        {"locator", pointerLocator("")}},
         false, kStatusInvalid, kReasonPayload, "source.path 不安全时逐项拒绝"},
        {"source", Json{{"path", kRunPath},
                        {"sha256", std::string(64, 'B')},
                        {"locator", pointerLocator("")}},
         false, kStatusInvalid, kReasonPayload, "source.sha256 大写"},
        {"source", Json{{"path", kRunPath},
                        {"sha256", sha('b')},
                        {"locator", pointerLocator("")},
                        {"size_bytes", 1}},
         false, kStatusInvalid, kReasonPayload, "source 含未知字段"},
    };
    for (const ShapeCase &item : vCases) {
        Json jsIndex = makeBaseIndex();
        if (item.m_strField.empty()) {
            jsIndex["records"][0] = item.m_jsValue;
        } else if (item.m_bRemove) {
            jsIndex["records"][0].erase(item.m_strField);
        } else {
            jsIndex["records"][0][item.m_strField] = item.m_jsValue;
        }
        const ImportPlan plan = planOf(jsIndex, makeBaseManifest());
        check(plan.m_bOk, "记录形状用例不拒绝整批：" + item.m_strWhat);
        checkItem(plan, 0, item.m_strStatus, item.m_strReason, item.m_strWhat);
    }

    // 子对象各自独立校验：合法者保留诊断副本，非法者为 null。
    Json jsBadProducer = makeBaseIndex();
    jsBadProducer["records"][0]["producer"].erase("version");
    const ImportPlan plan = planOf(jsBadProducer, makeBaseManifest());
    check(plan.m_vItems.size() == 3, "形状非法仍生成计划项");
    if (plan.m_vItems.size() == 3) {
        check(plan.m_vItems[0].m_jsProducer.is_null(), "非法 producer 不复制诊断副本");
        check(plan.m_vItems[0].m_jsSource.is_object(), "独立合法的 source 仍复制诊断副本");
    }
}

void testDeterminism() {
    const ImportPlan planCanonical = planOf(makeSingleRecordIndex(), makeSingleRecordManifest());
    check(planCanonical.m_bOk, "确定性基准批次受理");

    const Json jsPermutedIndex = sp::parseJsonStrict(permutedIndexText(), "permuted index");
    const Json jsPermutedManifest =
        sp::parseJsonStrict(permutedManifestText(), "permuted manifest");
    const ImportPlan planPermuted = planOf(jsPermutedIndex, jsPermutedManifest);
    check(planPermuted.m_bOk, "键顺序打乱的批次同样受理");
    check(sp::canonicalJson(planToJson(planPermuted)) ==
              sp::canonicalJson(planToJson(planCanonical)),
          "键顺序不同产生逐字节相同的计划");

    const ImportPlan planAgain = planOf(makeBaseIndex(), makeBaseManifest());
    const ImportPlan planRepeat = planOf(makeBaseIndex(), makeBaseManifest());
    check(sp::canonicalJson(planToJson(planAgain)) ==
              sp::canonicalJson(planToJson(planRepeat)),
          "同一输入重复执行产生相同计划");

    // 计划顺序由 index 顺序而非 record_type 字典序决定。
    Json jsOrder = makeBaseIndex();
    jsOrder["records"] = Json::array({
        makeRecord("training_run", "zzz", kRunPath, sha('b'), pointerLocator("")),
        makeRecord("candidate", "aaa", kRunPath, sha('b'), pointerLocator("")),
        makeRecord("episode_summary", "mmm", kRunPath, sha('b'), pointerLocator("")),
    });
    const ImportPlan planOrder = planOf(jsOrder, makeBaseManifest());
    check(planOrder.m_vItems.size() == 3, "顺序用例生成三项");
    if (planOrder.m_vItems.size() == 3) {
        check(planOrder.m_vItems[0].m_strRecordId == "zzz", "首项是 index 首条");
        check(planOrder.m_vItems[1].m_strRecordId == "aaa", "次项不被类型排序打乱");
        check(planOrder.m_vItems[2].m_strRecordId == "mmm", "末项是 index 末条");
    }

    // 未知字段错误只报告字典序最小的键，与 JSON 文本里的出现顺序无关。
    std::string strTextA = "{\"schema_version\":1,\"transfer_id\":\"x\",\"created_at\":\"";
    strTextA += kCreatedAt;
    strTextA += "\",\"records\":[],\"zz\":1,\"aa\":2}";
    std::string strTextB = "{\"aa\":2,\"records\":[],\"zz\":1,\"created_at\":\"";
    strTextB += kCreatedAt;
    strTextB += "\",\"transfer_id\":\"x\",\"schema_version\":1}";
    const ImportPlan planA = planOf(sp::parseJsonStrict(strTextA, "index A"), makeBaseManifest());
    const ImportPlan planB = planOf(sp::parseJsonStrict(strTextB, "index B"), makeBaseManifest());
    check(planA.m_strErrorCode == kCodeInvalidIndex, "未知字段键序用例 A 拒绝整批");
    check(planA.m_strErrorMessage == planB.m_strErrorMessage,
          "未知字段错误信息与键顺序无关");
    check(planA.m_strErrorMessage.find("aa") != std::string::npos,
          "未知字段错误报告字典序最小的键");

    // 复用同一 ImportPlan：上一次成功的字段必须被清空。
    ImportPlan plan;
    check(planLineageImport(makeBaseIndex(), makeBaseManifest(), plan) && plan.m_bOk,
          "复用计划：先成功");
    Json jsBadManifest = makeBaseManifest();
    jsBadManifest["schema_version"] = 2;
    check(!planLineageImport(makeBaseIndex(), jsBadManifest, plan), "复用计划：后失败");
    check(!plan.m_bOk && plan.m_strErrorCode == kCodeInvalidManifest, "复用计划：错误码更新");
    check(plan.m_vItems.empty() && plan.m_strTransferId.empty(), "复用计划：旧结果清空");
}

}  // namespace

int main() {
    testStatusText();
    testValidBatch();
    testTransferIdentity();
    testManifestStructure();
    testUnsafeManifestPaths();
    testIndexStructure();
    testClassification();
    testCorrections();
    testLocators();
    testRecordShape();
    testDeterminism();
    std::cout << "血缘导入计划：" << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures
              << " 项\n";
    return g_nEngineFailures == 0 ? 0 : 1;
}
