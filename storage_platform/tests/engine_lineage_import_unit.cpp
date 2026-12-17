/**
 * @file engine_lineage_import_unit.cpp
 * @brief 血缘导入计划的整批一致性、逐项裁决与确定性单测。
 *
 * 约束：
 *   - 只构造内存 JSON；不读文件、不访问网络、不使用时钟。
 *   - 断言对应 docs/data-lineage-design.md §5.1、§10、§11.2、§12 的交付/状态判据。
 */

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "engine/command.h"
#include "engine/distributed_engine.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/lineage.h"
#include "engine/lineage_auth.h"
#include "engine/lineage_import.h"
#include "engine/lineage_store.h"
#include "engine/metastate.h"
#include "support/engine_unit_fixtures.h"
#include "support/engine_unit_support.h"

namespace {

namespace fs = std::filesystem;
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

// ---------------------------------------------------------------------------
// cv26 状态一致性：引擎 apply 级行为回归（#4–5 一致视图、#6 回执、#7/#8 幂等/动作）
// ---------------------------------------------------------------------------

constexpr char kCv26ProjectA[] = "11111111111111111111111111111111";
constexpr char kCv26ProjectB[] = "22222222222222222222222222222222";
constexpr char kCv26Transfer[] = "transfer-cv26-001";

Json cv26PackageRef(const std::string &strId, uint64_t u64Version) {
    return Json{{"kind", "package"}, {"id", strId}, {"version", u64Version}};
}

// 同 native_id、不同 source 摘要 → 同一身份异内容的两条原生事实。
Json cv26PackageFact(char cDigest) {
    const std::string strPackageId = "0123456789abcdef0123456789abcdef";
    return Json{
        {"schema_version", 1},
        {"record_type", "platform_package"},
        {"native_id", "platform_package/" + strPackageId + "/v1"},
        {"subject", cv26PackageRef(strPackageId, 1)},
        {"source_ref", nullptr},
        {"native_ref", Json{{"kind", "PACKAGE_MANIFEST"},
                            {"package_id", strPackageId},
                            {"version", 1},
                            {"manifest_digest", sha('a')},
                            {"sha256", sha('b')}}},
        {"source", Json{{"path", "manifest.json"},
                        {"sha256", sha(cDigest)},
                        {"locator", Json{{"kind", "json_pointer"}, {"value", ""}}}}},
        {"links", Json::array()},
        {"gaps", Json::array()},
    };
}

std::string cv26ApplyInternal(DistributedEngine &engine, const std::string &strCommand,
                              const std::string &strProject) {
    Json jsCommand = sp::parseJsonStrict(strCommand, "cv26 internal command");
    jsCommand[sp::engine::lineage::kAuthField] = sp::engine::lineage::makeAuth(
        strProject, sp::engine::lineage::kActorInternal, std::string(), std::string(),
        std::string(), 0, 0);
    return applyCommandForTest(engine, sp::dumpJson(jsCommand));
}

bool cv26SeedAdmin(DistributedEngine &engine, const std::string &strProject,
                   const std::string &strUser, const std::string &strSession) {
    sp::engine::MetaState &meta = engine.metaForTest();
    sp::engine::WebUserRecord user;
    user.m_strUserId = strUser;
    user.m_strUsername = strUser;
    user.m_strUsernameNormalized = strUser;
    user.m_strDisplayName = "cv26 lineage admin";
    user.m_bAdmin = true;
    sp::engine::WebSessionRecord session;
    session.m_strDigest = strSession;
    session.m_strUserId = strUser;
    session.m_strProjectId = strProject;
    session.m_strKind = "program";
    session.i64AbsoluteExpiresMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count() +
        3600000;
    sp::engine::WebUserProjectRecord grant;
    grant.m_strUserId = strUser;
    grant.m_strProjectId = strProject;
    grant.m_bCanWrite = true;
    (void)meta.putProject(strProject,
                          sp::dumpJson(Json{{"project_name", "cv26-lineage-project"}}));
    return meta.putGeneric(sp::engine::MetaState::cfMeta(), sp::engine::keyUser(strUser),
                           sp::engine::encodeWebUser(user)) &&
           meta.putGeneric(sp::engine::MetaState::cfMeta(),
                           sp::engine::keyWebSession(strSession),
                           sp::engine::encodeWebSession(session)) &&
           meta.putGeneric(sp::engine::MetaState::cfMeta(),
                           sp::engine::keyUserProject(strUser, strProject),
                           sp::engine::encodeUserProject(grant));
}

Json cv26ReadMeta(DistributedEngine &engine, const std::string &strKey) {
    const auto optValue = engine.metaForTest().getGeneric(sp::engine::MetaState::cfMeta(), strKey);
    if (!optValue.has_value()) {
        return Json::object();
    }
    try {
        return sp::parseJsonStrict(*optValue, strKey);
    } catch (const std::exception &) {
        return Json::object();
    }
}

bool cv26EnqueueAndClaim(DistributedEngine &engine, const std::string &strProject,
                         const std::string &strImport, uint64_t u64NowMs) {
    const Json jsTask = {{"import_id", strImport},
                         {"project_id", strProject},
                         {"revision", 1},
                         {"state", "QUEUED"},
                         {"attempt", 0},
                         {"max_attempts", 3},
                         {"created_at", "2026-11-30T00:00:00Z"}};
    const std::string strEnqueue = cv26ApplyInternal(
        engine,
        sp::engine::cmd::encodeLineageImportState(
            strProject, strImport, "enqueue", jsTask, Json(), Json(), 0,
            sp::engine::cmd::kStateConsistencyCommandVersion),
        strProject);
    if (!sp::parseJsonStrict(strEnqueue, "enqueue").value("ok", false)) {
        return false;
    }
    const Json jsClaim = {{"import_id", strImport},
                          {"project_id", strProject},
                          {"revision", 1},
                          {"state", "RUNNING"},
                          {"attempt", 0},
                          {"now_ms", u64NowMs},
                          {"started_at", "2026-11-30T00:00:01Z"}};
    const std::string strClaim = cv26ApplyInternal(
        engine,
        sp::engine::cmd::encodeLineageImportState(
            strProject, strImport, "claim", jsClaim, Json(), Json(), 1,
            sp::engine::cmd::kStateConsistencyCommandVersion),
        strProject);
    return sp::parseJsonStrict(strClaim, "claim").value("ok", false);
}

Json cv26CorrectionRecord(const std::string &strParent, const std::string &strChild) {
    return Json{{"record_type", "training_run"},
                {"record_id", strChild},
                {"producer_component", "external/export"},
                {"producer_version", "v1"},
                {"occurred_at", "2026-11-30T00:00:00Z"},
                {"event_seq", nullptr},
                {"correction",
                 Json{{"supersedes_record_id", strParent}, {"corrected_by", strChild}}},
                {"source", Json::object()},
                {"subject", cv26PackageRef("0123456789abcdef0123456789abcdef", 1)},
                {"links", Json::array()},
                {"gaps", Json::array()},
                {"payload", Json{{"kind", "correction"}}}};
}

Json cv26PlainRecord(const std::string &strRecord) {
    return Json{{"record_type", "training_run"},
                {"record_id", strRecord},
                {"producer_component", "external/export"},
                {"producer_version", "v1"},
                {"occurred_at", "2026-11-30T00:00:00Z"},
                {"event_seq", nullptr},
                {"correction", nullptr},
                {"source", Json::object()},
                {"subject", cv26PackageRef("0123456789abcdef0123456789abcdef", 1)},
                {"links", Json::array()},
                {"gaps", Json::array()},
                {"payload", Json{{"kind", "plain"}}}};
}

Json cv26Item(uint64_t u64Ordinal, int64_t i64RecordIndex, const std::string &strRecordId) {
    return Json{{"index_ordinal", u64Ordinal},
                {"record_index", i64RecordIndex},
                {"record_type", "training_run"},
                {"record_id", strRecordId},
                {"status", "accepted"},
                {"reason_code", nullptr}};
}

std::string cv26ItemKey(const std::string &strProject, const std::string &strImport,
                        uint64_t u64Ordinal) {
    std::string strOrdinal = std::to_string(u64Ordinal);
    while (strOrdinal.size() < 6) {
        strOrdinal.insert(strOrdinal.begin(), '0');
    }
    return "lineage/item/" + sp::engine::encodeSegment(strProject) + "/" + strImport + "/" +
           strOrdinal;
}

sp::Config cv26EngineConfig(const fs::path &pathRoot, const char *szName) {
    const fs::path pathDb = pathRoot / szName;
    fs::remove_all(pathDb);
    sp::Config config = makeEngineConfig(pathDb);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    return config;
}

// #4–5：cv26 ingest 走一致批内视图；同批同身份异摘要不再都计 accepted。
void testCv26IngestConsistent(const fs::path &pathRoot) {
    sp::Config config = cv26EngineConfig(pathRoot, "lineage-cv26-ingest");
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv26 ingest：引擎启动");
    waitEngineLeader(engine, "cv26 ingest");
    const std::string strUser = "cv26-ingest-admin";
    const std::string strSession(64, 'a');
    check(cv26SeedAdmin(engine, kCv26ProjectA, strUser, strSession), "cv26 ingest：管理员会话");
    check(engine.lineageAdmin(true, 0, int64_t{1764460800000}, strUser, strSession).m_nStatus ==
              200,
          "cv26 ingest：启用血缘");

    const EngineResult ingested =
        engine.lineageIngest(kCv26ProjectA, {cv26PackageFact('c'), cv26PackageFact('d')});
    check(ingested.m_nStatus == 200, "cv26 ingest：批次受理");
    check(ingested.m_jsBody.value("accepted", size_t{0}) == 1,
          "cv26 ingest：同批同身份异摘要只接受首条");
    check(ingested.m_jsBody.value("conflicts", size_t{0}) == 1,
          "cv26 ingest：后一条按实际裁决计 conflict");
    check(ingested.m_jsBody.value("registration_seq", uint64_t{0}) == 1,
          "cv26 ingest：登记序号只推进一次");
    const auto vReview = engine.metaForTest().scanGeneric(
        sp::engine::MetaState::cfMeta(),
        "lineage/review/" + sp::engine::encodeSegment(kCv26ProjectA) + "/");
    check(vReview.empty(), "cv26 ingest：登记成功后不再另做 best-effort 复核写");
    engine.stop();
}

Json emptyCountsForTest() {
    return Json{{"accepted", uint64_t{1}},       {"already_received", uint64_t{0}},
                {"pending_reference", uint64_t{0}}, {"invalid", uint64_t{0}},
                {"conflict", uint64_t{0}},        {"unsupported", uint64_t{0}},
                {"canceled", uint64_t{0}}};
}

// #6：cv26 finish 用 ingress ordinal→record 映射与实际逐项裁决写回执；pending 有明确原因。
// #4–5：同批父记录晚于子记录也能落终态，而不是把子记录错误留在 waiting。
void testCv26FinishActualStatuses(const fs::path &pathRoot) {
    sp::Config config = cv26EngineConfig(pathRoot, "lineage-cv26-finish");
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv26 finish：引擎启动");
    waitEngineLeader(engine, "cv26 finish");

    // 任务 A：父记录缺失 → 实际 pending_reference，任务 PARTIAL。
    const std::string strImportA = std::string(32, '1');
    check(cv26EnqueueAndClaim(engine, kCv26ProjectA, strImportA, uint64_t{1000000}),
          "cv26 finish：任务 A 入队并领取");
    const std::string strFinishA = cv26ApplyInternal(
        engine,
        sp::engine::cmd::encodeLineageImportState(
            kCv26ProjectA, strImportA, "finish",
            Json{{"import_id", strImportA}, {"state", "RUNNING"},
                 {"completed_at", "2026-11-30T00:00:03Z"}, {"revision", 999}},
            Json::array({cv26CorrectionRecord("missing-parent", "child-1")}),
            Json::array({cv26Item(uint64_t{0}, 0, "child-1")}), 2,
            sp::engine::cmd::kStateConsistencyCommandVersion),
        kCv26ProjectA);
    const Json jsFinishA = sp::parseJsonStrict(strFinishA, "finish A");
    if (!jsFinishA.value("ok", false)) {
        std::cerr << "finish A result: " << strFinishA << "\n";
    }
    check(jsFinishA.value("ok", false), "cv26 finish：任务 A 完成命令受理");
    const Json jsTaskA =
        cv26ReadMeta(engine, "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectA) + "/" +
                                 strImportA);
    check(jsTaskA.value("state", "") == "PARTIAL", "cv26 finish：等待项使任务为 PARTIAL");
    check(jsTaskA.value("processed", uint64_t{0}) == 1,
          "cv26 finish：processed 取实际项数");
    check(jsTaskA["current_counts"].value("pending_reference", uint64_t{0}) == 1,
          "cv26 finish：current_counts 取实际 pending");
    check(jsTaskA.value("revision", uint64_t{0}) == 3,
          "cv26 finish：revision 从权威当前状态单调推进");
    const Json jsItemA = cv26ReadMeta(engine, cv26ItemKey(kCv26ProjectA, strImportA, 0));
    check(jsItemA.value("status", "") == "pending_reference",
          "cv26 finish：物化预判 accepted 被实际裁决覆盖");
    check(jsItemA.value("reason_code", std::string()) == "REFERENCE_MISSING",
          "cv26 finish：pending 原因显式落盘");
    check(!jsItemA.contains("record_index") && !jsItemA.contains("ordinal"),
          "cv26 finish：内部映射键不写入 import_item");
    check(cv26ReadMeta(engine, "lineage/quota/" + sp::engine::encodeSegment(kCv26ProjectA))
                  .value("active_imports", uint64_t{1}) == 0,
          "cv26 finish：活动导入配额与终态同批释放");

    // 任务 B：同批 child 在前、parent 在后；一致视图应让两条都落终态。
    const std::string strImportB = std::string(32, '2');
    check(cv26EnqueueAndClaim(engine, kCv26ProjectA, strImportB, uint64_t{2000000}),
          "cv26 finish：任务 B 入队并领取");
    const std::string strFinishB = cv26ApplyInternal(
        engine,
        sp::engine::cmd::encodeLineageImportState(
            kCv26ProjectA, strImportB, "finish",
            Json{{"import_id", strImportB}, {"state", "RUNNING"},
                 {"completed_at", "2026-11-30T00:00:04Z"}},
            Json::array({cv26CorrectionRecord("parent-1", "child-2"),
                         cv26PlainRecord("parent-1")}),
            Json::array({cv26Item(uint64_t{0}, 0, "child-2"),
                         cv26Item(uint64_t{1}, 1, "parent-1")}),
            2, sp::engine::cmd::kStateConsistencyCommandVersion),
        kCv26ProjectA);
    check(sp::parseJsonStrict(strFinishB, "finish B").value("ok", false),
          "cv26 finish：任务 B 完成命令受理");
    const Json jsTaskB =
        cv26ReadMeta(engine, "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectA) + "/" +
                                 strImportB);
    check(jsTaskB.value("state", "") == "SUCCEEDED",
          "cv26 finish：同批父记录使子更正落终态");
    check(jsTaskB["current_counts"].value("accepted", uint64_t{0}) == 2,
          "cv26 finish：父子两条均计 accepted");
    check(cv26ReadMeta(engine, cv26ItemKey(kCv26ProjectA, strImportB, 0))
                  .value("status", "") == "accepted",
          "cv26 finish：同批后到的父记录不把子项留在 pending");

    // 历史 cv11 finish 保持旧解释：默认编码不写 cv，apply 走 legacy 分支。
    const std::string strImportC = std::string(32, '7');
    check(cv26EnqueueAndClaim(engine, kCv26ProjectA, strImportC, uint64_t{3000000}),
          "cv26 finish：历史任务入队并领取");
    // 历史 cv11 的 finish 载荷自带 worker 预判的终态与计数（apply 逐字落盘）。
    const Json jsLegacyTask = {{"import_id", strImportC},
                               {"state", "SUCCEEDED"},
                               {"processed", uint64_t{1}},
                               {"total", uint64_t{1}},
                               {"initial_counts", emptyCountsForTest()},
                               {"current_counts", emptyCountsForTest()},
                               {"completed_at", "2026-11-30T00:00:08Z"},
                               {"revision", 3}};
    const Json jsLegacyItem = {{"ordinal", uint64_t{0}},
                               {"record_index", 0},
                               {"record_type", "training_run"},
                               {"record_id", "legacy-1"},
                               {"status", "accepted"},
                               {"reason_code", nullptr}};
    check(sp::parseJsonStrict(
              cv26ApplyInternal(
                  engine,
                  sp::engine::cmd::encodeLineageImportState(
                      kCv26ProjectA, strImportC, "finish", jsLegacyTask,
                      Json::array({cv26PlainRecord("legacy-1")}),
                      Json::array({jsLegacyItem}), 2),
                  kCv26ProjectA),
              "legacy finish")
              .value("ok", false),
          "历史 cv11 finish：旧编码仍可施加");
    const Json jsLegacyDone =
        cv26ReadMeta(engine, "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectA) +
                                 "/" + strImportC);
    if (jsLegacyDone.value("state", "") != "SUCCEEDED") {
        std::cerr << "legacy finish task: " << sp::dumpJson(jsLegacyDone) << "\n";
    }
    check(jsLegacyDone.value("state", "") == "SUCCEEDED",
          "历史 cv11 finish：旧语义终态保持");
    engine.stop();
}

// #6：cv24 风格续租后的终结复用同一围栏，但 cv26 仍按实际逐项裁决写回执。
void testCv26RenewedLeaseCompletion(const fs::path &pathRoot) {
    sp::Config config = cv26EngineConfig(pathRoot, "lineage-cv26-renewed");
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv26 续租终结：引擎启动");
    waitEngineLeader(engine, "cv26 续租终结");
    const std::string strImport = std::string(32, '3');
    check(cv26EnqueueAndClaim(engine, kCv26ProjectA, strImport, uint64_t{1000000}),
          "cv26 续租终结：入队并领取");
    check(sp::parseJsonStrict(
              cv26ApplyInternal(
                  engine,
                  sp::engine::cmd::encodeLineageRenewImportLease(kCv26ProjectA, strImport, 2, 1,
                                                                 7, 1030000, 120000),
                  kCv26ProjectA),
              "renew")
              .value("ok", false),
          "cv26 续租终结：cv24 续租成功");
    const std::string strDone = cv26ApplyInternal(
        engine,
        sp::engine::cmd::encodeLineageCompleteImportLease(
            kCv26ProjectA, strImport, "finish",
            Json{{"import_id", strImport}, {"state", "RUNNING"},
                 {"completed_at", "2026-11-30T00:00:05Z"}},
            Json::array({cv26CorrectionRecord("missing-parent", "child-3")}),
            Json::array({cv26Item(uint64_t{0}, 0, "child-3")}), 2, 1, 7, 1150000, 1100000),
        kCv26ProjectA);
    check(sp::parseJsonStrict(strDone, "complete").value("ok", false),
          "cv26 续租终结：带围栏终结成功");
    const Json jsTask =
        cv26ReadMeta(engine, "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectA) + "/" +
                                 strImport);
    check(jsTask.value("state", "") == "PARTIAL", "cv26 续租终结：实际 pending 使任务 PARTIAL");
    check(cv26ReadMeta(engine, cv26ItemKey(kCv26ProjectA, strImport, 0))
                  .value("reason_code", std::string()) == "REFERENCE_MISSING",
          "cv26 续租终结：逐项原因与直接 finish 一致");
    engine.stop();
}

// #4/#5：竞争领取与过期终结的确定性围栏回归。
//   - 两个执行者基于同一观察 epoch/revision 领取，只有先施加的一次能推进 epoch；
//   - 租约过期后新一次成功接管推进 epoch，旧尝试不能再追加批次或落终态。
// 时间全部作为命令数据注入（now_ms / completed_at / 租约截止），不读时钟。
void testCv26CompetingClaimAndStaleCompletion(const fs::path &pathRoot) {
    sp::Config config = cv26EngineConfig(pathRoot, "lineage-cv26-competing-claim");
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv26 竞争领取：引擎启动");
    waitEngineLeader(engine, "cv26 竞争领取");
    // 停后台扫描：测试只用携带显式时间的命令直驱，避免 2s 轮询插入额外领取。
    stopEngineBackgroundForTest(engine);
    stopLineageImportWorkerForTest(engine);

    // 已知 apply 顺序：竞争命令按显式索引投喂，先后关系不依赖线程调度。
    const auto fnApplyAt = [&](const std::string &strCommand, uint64_t u64Index) -> Json {
        Json jsCommand = sp::parseJsonStrict(strCommand, "cv26 ordered command");
        jsCommand[sp::engine::lineage::kAuthField] = sp::engine::lineage::makeAuth(
            kCv26ProjectA, sp::engine::lineage::kActorInternal, std::string(), std::string(),
            std::string(), 0, 0);
        return sp::parseJsonStrict(
            applyCommandForTest(engine, sp::dumpJson(jsCommand), u64Index),
            "cv26 ordered result");
    };

    const std::string strImport(32, 'd');
    const Json jsEnqueue = {{"import_id", strImport},
                            {"project_id", kCv26ProjectA},
                            {"revision", 1},
                            {"state", "QUEUED"},
                            {"attempt", 0},
                            {"max_attempts", 3},
                            {"created_at", "2026-11-30T00:00:00Z"}};
    check(fnApplyAt(sp::engine::cmd::encodeLineageImportState(
                        kCv26ProjectA, strImport, "enqueue", jsEnqueue, Json(), Json(), 0,
                        sp::engine::cmd::kStateConsistencyCommandVersion),
                    1001)
              .value("ok", false),
          "cv26 竞争领取：任务入队");

    const std::string strTaskKey =
        "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectA) + "/" + strImport;
    const std::string strMetaKey =
        "lineage/import_meta/" + sp::engine::encodeSegment(kCv26ProjectA) + "/" + strImport;

    // 两个执行者都观察到 epoch=1、revision=1；只有先施加的领取能胜出。
    const Json jsClaimFirst = {{"import_id", strImport},
                               {"project_id", kCv26ProjectA},
                               {"revision", 1},
                               {"state", "RUNNING"},
                               {"attempt", 0},
                               {"now_ms", uint64_t{1000000}},
                               {"started_at", "2026-11-30T00:00:01Z"}};
    Json jsClaimSecond = jsClaimFirst;
    jsClaimSecond["now_ms"] = uint64_t{1000001};
    jsClaimSecond["started_at"] = "2026-11-30T00:00:02Z";
    check(fnApplyAt(sp::engine::cmd::encodeLineageImportState(
                        kCv26ProjectA, strImport, "claim", jsClaimFirst, Json(), Json(), 1,
                        sp::engine::cmd::kStateConsistencyCommandVersion),
                    1002)
              .value("ok", false),
          "cv26 竞争领取：先到领取成功");
    const Json jsClaimLose = fnApplyAt(
        sp::engine::cmd::encodeLineageImportState(
            kCv26ProjectA, strImport, "claim", jsClaimSecond, Json(), Json(), 1,
            sp::engine::cmd::kStateConsistencyCommandVersion),
        1003);
    check(!jsClaimLose.value("ok", false) &&
              jsClaimLose.value("code", "") == "lineage_invalid_state" &&
              jsClaimLose["response"].value("current_epoch", uint64_t{0}) == 2,
          "cv26 竞争领取：同观察 epoch 的后到领取被拒");
    Json jsTask = cv26ReadMeta(engine, strTaskKey);
    Json jsMeta = cv26ReadMeta(engine, strMetaKey);
    check(jsTask.value("state", "") == "RUNNING" &&
              jsTask.value("attempt", uint64_t{0}) == 1 &&
              jsTask.value("revision", uint64_t{0}) == 2,
          "cv26 竞争领取：只有一次领取推进任务 revision/attempt");
    check(jsMeta.value("epoch", uint64_t{0}) == 2 &&
              jsMeta.value("lease_until_ms", uint64_t{0}) == 1060000,
          "cv26 竞争领取：只有一次领取推进 epoch/租约");

    // 租约在 1060000ms 到期。两个接管者都观察到 epoch=2、revision=2、旧截止 1060000。
    const Json jsTakeoverFirst = {{"import_id", strImport},
                                  {"project_id", kCv26ProjectA},
                                  {"revision", 2},
                                  {"state", "RUNNING"},
                                  {"attempt", 1},
                                  {"now_ms", uint64_t{1060001}},
                                  {"started_at", "2026-11-30T00:00:03Z"}};
    Json jsTakeoverSecond = jsTakeoverFirst;
    jsTakeoverSecond["now_ms"] = uint64_t{1060002};
    jsTakeoverSecond["started_at"] = "2026-11-30T00:00:04Z";
    check(fnApplyAt(sp::engine::cmd::encodeLineageImportState(
                        kCv26ProjectA, strImport, "claim", jsTakeoverFirst, Json(), Json(), 2,
                        sp::engine::cmd::kStateConsistencyCommandVersion),
                    1004)
              .value("ok", false),
          "cv26 竞争领取：租约到期后先到接管成功");
    const Json jsTakeoverLose = fnApplyAt(
        sp::engine::cmd::encodeLineageImportState(
            kCv26ProjectA, strImport, "claim", jsTakeoverSecond, Json(), Json(), 2,
            sp::engine::cmd::kStateConsistencyCommandVersion),
        1005);
    check(!jsTakeoverLose.value("ok", false) &&
              jsTakeoverLose.value("code", "") == "lineage_invalid_state" &&
              jsTakeoverLose["response"].value("current_epoch", uint64_t{0}) == 3,
          "cv26 竞争领取：同观察 epoch 的后到接管被拒");

    // 旧尝试（epoch=2/attempt=1/旧截止 1060000）不能再追加批次或落终态。
    sp::engine::lineage::LineageStore store(engine.metaForTest());
    std::vector<Json> vFacts;
    check(store.listFacts(kCv26ProjectA, vFacts) && vFacts.empty(),
          "cv26 过期终结：接管前没有事实");
    const Json jsStaleRecords = Json::array({cv26PlainRecord("stale-batch-1")});
    const Json jsStaleItems = Json::array({cv26Item(uint64_t{0}, 0, "stale-batch-1")});
    const Json jsStaleFinish = fnApplyAt(
        sp::engine::cmd::encodeLineageImportState(
            kCv26ProjectA, strImport, "finish",
            Json{{"import_id", strImport}, {"state", "RUNNING"},
                 {"completed_at", "2026-11-30T00:00:05Z"}},
            jsStaleRecords, jsStaleItems, 2,
            sp::engine::cmd::kStateConsistencyCommandVersion),
        1006);
    check(!jsStaleFinish.value("ok", false) &&
              jsStaleFinish.value("code", "") == "lineage_invalid_state" &&
              jsStaleFinish["response"].value("current_epoch", uint64_t{0}) == 3,
          "cv26 过期终结：旧 epoch 的 cv26 finish 被拒");
    const Json jsStaleComplete = fnApplyAt(
        sp::engine::cmd::encodeLineageCompleteImportLease(
            kCv26ProjectA, strImport, "finish",
            Json{{"import_id", strImport}, {"state", "RUNNING"},
                 {"completed_at", "2026-11-30T00:00:06Z"}},
            jsStaleRecords, jsStaleItems, 2, 1, 0, 1060000, 1060001),
        1007);
    check(!jsStaleComplete.value("ok", false) &&
              jsStaleComplete.value("code", "") == "lineage_revision_conflict" &&
              jsStaleComplete["response"].value("current_epoch", uint64_t{0}) == 3 &&
              jsStaleComplete["response"].value("current_attempt", uint64_t{0}) == 2,
          "cv26 过期终结：旧 epoch/attempt 的 cv24 终结被拒");
    check(store.listFacts(kCv26ProjectA, vFacts) && vFacts.empty(),
          "cv26 过期终结：旧尝试的批次未落事实");
    uint64_t u64Seq = 1;
    check(store.readRegistrationSeq(kCv26ProjectA, u64Seq) && u64Seq == 0,
          "cv26 过期终结：旧尝试未推进登记序号");
    check(cv26ReadMeta(engine, cv26ItemKey(kCv26ProjectA, strImport, 0)).empty(),
          "cv26 过期终结：旧尝试未写 import_item");
    jsTask = cv26ReadMeta(engine, strTaskKey);
    jsMeta = cv26ReadMeta(engine, strMetaKey);
    check(jsTask.value("state", "") == "RUNNING" &&
              jsTask.value("revision", uint64_t{0}) == 3,
          "cv26 过期终结：旧尝试不改任务终态/revision");
    check(jsMeta.value("epoch", uint64_t{0}) == 3 &&
              jsMeta.value("attempt", uint64_t{0}) == 2 &&
              jsMeta.value("lease_until_ms", uint64_t{0}) == 1120001,
          "cv26 过期终结：租约与执行代次保持接管后的值");

    // 当前尝试（epoch=3/attempt=2）带批次终结成功，且只有它写事实与终态。
    const Json jsCurrentFinish = fnApplyAt(
        sp::engine::cmd::encodeLineageImportState(
            kCv26ProjectA, strImport, "finish",
            Json{{"import_id", strImport}, {"state", "RUNNING"},
                 {"completed_at", "2026-11-30T00:00:07Z"}},
            Json::array({cv26PlainRecord("current-batch-1")}),
            Json::array({cv26Item(uint64_t{0}, 0, "current-batch-1")}), 3,
            sp::engine::cmd::kStateConsistencyCommandVersion),
        1008);
    check(jsCurrentFinish.value("ok", false),
          "cv26 过期终结：当前 epoch 的批次终结成功");
    jsTask = cv26ReadMeta(engine, strTaskKey);
    check(jsTask.value("state", "") == "SUCCEEDED" &&
              jsTask.value("revision", uint64_t{0}) == 4 &&
              jsTask["current_counts"].value("accepted", uint64_t{0}) == 1,
          "cv26 过期终结：当前尝试落 SUCCEEDED 与实际计数");
    check(cv26ReadMeta(engine, cv26ItemKey(kCv26ProjectA, strImport, 0))
                  .value("status", "") == "accepted",
          "cv26 过期终结：当前尝试写实际逐项裁决");
    check(store.listFacts(kCv26ProjectA, vFacts) && vFacts.size() == 1,
          "cv26 过期终结：当前尝试是唯一写入事实的批次");
    check(store.readRegistrationSeq(kCv26ProjectA, u64Seq) && u64Seq == 1,
          "cv26 过期终结：当前尝试推进登记序号");

    // 过期尝试在任务已终结后仍不能“补写”批次。
    const Json jsStaleAfter = fnApplyAt(
        sp::engine::cmd::encodeLineageImportState(
            kCv26ProjectA, strImport, "finish",
            Json{{"import_id", strImport}, {"state", "RUNNING"},
                 {"completed_at", "2026-11-30T00:00:08Z"}},
            Json::array({cv26PlainRecord("stale-batch-2")}),
            Json::array({cv26Item(uint64_t{0}, 0, "stale-batch-2")}), 2,
            sp::engine::cmd::kStateConsistencyCommandVersion),
        1009);
    check(!jsStaleAfter.value("ok", false),
          "cv26 过期终结：终态后旧尝试仍被拒");
    check(store.listFacts(kCv26ProjectA, vFacts) && vFacts.size() == 1,
          "cv26 过期终结：终态后旧尝试未追加事实");
    engine.stop();
}

// #7/#8：公开动作按项目/任务/动作分域幂等；expected_revision 与私有 epoch 双 CAS；
// 同请求同 key 重放不再复查已推进的 revision；旧全局回执不被盲目复用。
void testCv26ImportActions(const fs::path &pathRoot) {
    sp::Config config = cv26EngineConfig(pathRoot, "lineage-cv26-actions");
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv26 动作：引擎启动");
    waitEngineLeader(engine, "cv26 动作");
    const std::string strUserA = "cv26-action-a";
    const std::string strSessionA(64, 'b');
    const std::string strUserB = "cv26-action-b";
    const std::string strSessionB(64, 'c');
    check(cv26SeedAdmin(engine, kCv26ProjectA, strUserA, strSessionA), "cv26 动作：A 会话");
    check(cv26SeedAdmin(engine, kCv26ProjectB, strUserB, strSessionB), "cv26 动作：B 会话");

    const std::string strImportA = std::string(32, '4');
    check(cv26EnqueueAndClaim(engine, kCv26ProjectA, strImportA, uint64_t{1000000}),
          "cv26 动作：A 任务领取（revision=2, epoch=2）");

    // 旧全局幂等回执：tenant=lineage + 原始 key。新作用域不得命中它。
    (void)engine.metaForTest().putGeneric(
        sp::engine::MetaState::cfIdempotency(),
        sp::engine::keyIdempotency("lineage", "legacy-import-key"),
        sp::dumpJson(Json{{"status", 200},
                          {"response", Json{{"state", "FAKE_LEGACY_REPLAY"}}},
                          {"fingerprint", "legacy"}}));
    const Json jsCancel = {{"expected_revision", uint64_t{2}}, {"reason", "operator cancel"}};
    const EngineResult cancelled = engine.lineageImportAction(
        kCv26ProjectA, strImportA, "cancel", jsCancel, strUserA, strSessionA,
        "legacy-import-key");
    check(cancelled.m_nStatus == 200, "cv26 动作：刚创建的 RUNNING 任务可按 revision 取消");
    check(cancelled.m_jsBody.value("state", "") != "FAKE_LEGACY_REPLAY",
          "cv26 动作：旧全局回执不被盲目重放");
    check(cancelled.m_jsBody.value("state", "") == "CANCELED", "cv26 动作：取消落到 CANCELED");
    const Json jsTaskA =
        cv26ReadMeta(engine, "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectA) + "/" +
                                 strImportA);
    check(jsTaskA.value("state", "") == "CANCELED" && jsTaskA.value("revision", uint64_t{0}) == 3,
          "cv26 动作：取消推进权威 revision");

    const EngineResult replayed = engine.lineageImportAction(
        kCv26ProjectA, strImportA, "cancel", jsCancel, strUserA, strSessionA,
        "legacy-import-key");
    check(replayed.m_nStatus == 200 && replayed.m_jsBody.value("replayed", false),
          "cv26 动作：同请求同 key 在 revision 已推进后仍回放");

    const EngineResult stale = engine.lineageImportAction(
        kCv26ProjectA, strImportA, "cancel", jsCancel, strUserA, strSessionA, "stale-key");
    check(stale.m_nStatus == 409 &&
              stale.m_jsBody["error"].value("code", "") == "lineage_revision_conflict",
          "cv26 动作：过期 revision 被拒");

    // 同名 key 在另一个项目上不得复用 A 的回执。
    const std::string strImportB = std::string(32, '5');
    check(cv26EnqueueAndClaim(engine, kCv26ProjectB, strImportB, uint64_t{1000000}),
          "cv26 动作：B 任务领取");
    const EngineResult cancelledB = engine.lineageImportAction(
        kCv26ProjectB, strImportB, "cancel", jsCancel, strUserB, strSessionB,
        "legacy-import-key");
    check(cancelledB.m_nStatus == 200 && !cancelledB.m_jsBody.value("replayed", false),
          "cv26 动作：同 key/正文跨项目不共享回执");
    check(cv26ReadMeta(engine, "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectB) + "/" +
                                   strImportB)
                  .value("state", "") == "CANCELED",
          "cv26 动作：B 实际执行取消");

    // retry：attempt 只在真实 claim 时消耗一次；retry 自身不预扣次数。
    const std::string strImportC = std::string(32, '6');
    check(cv26EnqueueAndClaim(engine, kCv26ProjectA, strImportC, uint64_t{3000000}),
          "cv26 动作：C 任务领取（attempt=1）");
    check(sp::parseJsonStrict(
              cv26ApplyInternal(
                  engine,
                  sp::engine::cmd::encodeLineageImportState(
                      kCv26ProjectA, strImportC, "fail",
                      Json{{"import_id", strImportC}, {"state", "FAILED"},
                           {"attempt", 1},
                           {"completed_at", "2026-11-30T00:00:06Z"}, {"revision", 999}},
                      Json(), Json(), 2,
                      sp::engine::cmd::kStateConsistencyCommandVersion),
                  kCv26ProjectA),
              "fail C")
              .value("ok", false),
          "cv26 动作：C 失败终结（cv26 实际路径）");
    const Json jsFailedC =
        cv26ReadMeta(engine, "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectA) + "/" +
                                 strImportC);
    check(jsFailedC.value("state", "") == "FAILED" &&
              jsFailedC.value("revision", uint64_t{0}) == 3,
          "cv26 动作：fail 用权威当前 revision+1，忽略载荷 revision");
    check(cv26ReadMeta(engine, "lineage/import_meta/" +
                                   sp::engine::encodeSegment(kCv26ProjectA) + "/" + strImportC)
                  .value("state", "") == "FAILED",
          "cv26 动作：fail 同时更新内部 meta 状态");
    const EngineResult retried = engine.lineageImportAction(
        kCv26ProjectA, strImportC, "retry",
        Json{{"expected_revision", uint64_t{3}}, {"reason", "retry transient"}}, strUserA,
        strSessionA, "retry-key");
    check(retried.m_nStatus == 200, "cv26 动作：FAILED 任务可重试");
    Json jsMetaC =
        cv26ReadMeta(engine, "lineage/import_meta/" +
                                 sp::engine::encodeSegment(kCv26ProjectA) + "/" + strImportC);
    check(jsMetaC.value("epoch", uint64_t{0}) == 3,
          "cv26 动作：retry 推进私有 epoch 以围栏旧执行者");
    Json jsTaskC =
        cv26ReadMeta(engine, "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectA) + "/" +
                                 strImportC);
    check(jsTaskC.value("attempt", uint64_t{0}) == 1,
          "cv26 动作：retry 不预扣 attempt");
    check(jsTaskC.value("revision", uint64_t{0}) == 4, "cv26 动作：retry revision 单调推进");
    Json jsClaimC = {{"import_id", strImportC},
                     {"project_id", kCv26ProjectA},
                     {"revision", 4},
                     {"state", "RUNNING"},
                     {"attempt", 1},
                     {"now_ms", uint64_t{4000000}},
                     {"started_at", "2026-11-30T00:00:07Z"}};
    check(sp::parseJsonStrict(
              cv26ApplyInternal(
                  engine,
                  sp::engine::cmd::encodeLineageImportState(kCv26ProjectA, strImportC, "claim",
                                                            jsClaimC, Json(), Json(), 3),
                  kCv26ProjectA),
              "claim C again")
              .value("ok", false),
          "cv26 动作：retry 后按新 epoch 可再次领取");
    jsTaskC = cv26ReadMeta(engine, "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectA) +
                                       "/" + strImportC);
    check(jsTaskC.value("attempt", uint64_t{0}) == 2,
          "cv26 动作：attempt 只在真实 claim 时消耗一次");
    engine.stop();
}

// A：新执行入口 enqueue/claim/fail 都显式 cv26，走同一实际 Raft 版本门控；
// 旧默认仍 cv11，历史日志不受影响。
void testCv26ExecutionEntryVersions() {
    const auto fnVersion = [](const std::string &strCommand) -> uint64_t {
        return sp::parseJsonStrict(strCommand, "lineage cmd").value("cv", uint64_t{1});
    };
    const std::string strProject(32, '9');
    const std::string strImport(32, 'a');
    const Json jsTask = {{"import_id", strImport}, {"state", "QUEUED"}};
    check(fnVersion(sp::engine::cmd::encodeLineageImportState(
              strProject, strImport, "enqueue", jsTask, Json(), Json(), 0,
              sp::engine::cmd::kStateConsistencyCommandVersion)) == 26,
          "cv26 入口：enqueue 显式 cv26");
    check(fnVersion(sp::engine::cmd::encodeLineageImportState(
              strProject, strImport, "claim", jsTask, Json(), Json(), 1,
              sp::engine::cmd::kStateConsistencyCommandVersion)) == 26,
          "cv26 入口：claim 显式 cv26");
    check(fnVersion(sp::engine::cmd::encodeLineageImportState(
              strProject, strImport, "fail", jsTask, Json(), Json(), 2,
              sp::engine::cmd::kStateConsistencyCommandVersion)) == 26,
          "cv26 入口：fail 显式 cv26");
    check(fnVersion(sp::engine::cmd::encodeLineageImportState(strProject, strImport, "finish",
                                                              jsTask, Json(), Json(), 2)) ==
              sp::engine::cmd::kLineageCommandVersion,
          "历史默认：未指定版本仍编码 cv11");
}

// B：cv26 finish 的 ingress 映射必须一一对应；非法形状在写任何事实/回执前拒绝。
void testCv26FinishRejectsBadMapping(const fs::path &pathRoot) {
    sp::Config config = cv26EngineConfig(pathRoot, "lineage-cv26-bad-map");
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv26 映射：引擎启动");
    waitEngineLeader(engine, "cv26 映射");
    const std::string strImportA(32, 'b');
    check(cv26EnqueueAndClaim(engine, kCv26ProjectA, strImportA, uint64_t{1000000}),
          "cv26 映射：任务 A 领取");
    const auto fnFinish = [&](const std::string &strImport, const Json &jsRecords,
                              const Json &jsItems) {
        const std::string strEncoded = sp::engine::cmd::encodeLineageImportState(
                    kCv26ProjectA, strImport, "finish",
                    Json{{"import_id", strImport},
                         {"state", "RUNNING"},
                         {"completed_at", "2026-11-30T00:00:09Z"}},
                    jsRecords, jsItems, 2,
                    sp::engine::cmd::kStateConsistencyCommandVersion);
        return sp::parseJsonStrict(cv26ApplyInternal(engine, strEncoded, kCv26ProjectA),
                                   "bad-mapping finish");
    };
    const Json jsRecord = cv26PlainRecord("rec-map-1");
    Json jsMissing = fnFinish(strImportA, Json::array({jsRecord}), Json::array());
    check(!jsMissing.value("ok", false), "cv26 映射：缺少投影项映射被拒");
    Json jsDuplicate = fnFinish(
        strImportA, Json::array({jsRecord}),
        Json::array({cv26Item(uint64_t{0}, 0, "rec-map-1"),
                     cv26Item(uint64_t{1}, 0, "rec-map-1")}));
    check(!jsDuplicate.value("ok", false), "cv26 映射：重复映射同一记录被拒");
    Json jsOutOfRange = fnFinish(strImportA, Json::array({jsRecord}),
                                 Json::array({cv26Item(uint64_t{0}, 1, "rec-map-1")}));
    check(!jsOutOfRange.value("ok", false), "cv26 映射：越界 record_index 被拒");
    Json jsWrapped = cv26Item(uint64_t{0}, 0, "rec-map-1");
    jsWrapped["record_index"] = std::numeric_limits<uint64_t>::max();
    Json jsWrappedResult = fnFinish(strImportA, Json::array({jsRecord}),
                                    Json::array({jsWrapped}));
    check(!jsWrappedResult.value("ok", false), "cv26 映射：unsigned 溢出被拒");
    Json jsFakeAccepted = {{"index_ordinal", uint64_t{0}},
                           {"record_index", -1},
                           {"record_type", "training_run"},
                           {"record_id", "fake"},
                           {"status", "accepted"},
                           {"reason_code", nullptr}};
    Json jsFake = fnFinish(strImportA, Json::array(), Json::array({jsFakeAccepted}));
    check(!jsFake.value("ok", false), "cv26 映射：未映射项伪 accepted 被拒");
    Json jsNoRecordIndex = cv26Item(uint64_t{0}, 0, "rec-map-1");
    jsNoRecordIndex.erase("record_index");
    Json jsMissingField =
        fnFinish(strImportA, Json::array({jsRecord}), Json::array({jsNoRecordIndex}));
    check(!jsMissingField.value("ok", false), "cv26 映射：缺少 record_index 被拒");

    // 所有拒绝都发生在落盘前：任务 revision、登记序号与事实/逐项记录均未改变。
    check(cv26ReadMeta(engine, "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectA) +
                                   "/" + strImportA)
                  .value("revision", uint64_t{0}) == 2,
          "cv26 映射：拒绝不推进任务 revision");
    check(cv26ReadMeta(engine, cv26ItemKey(kCv26ProjectA, strImportA, 0)).empty(),
          "cv26 映射：拒绝不写 import_item");
    sp::engine::lineage::LineageStore store(engine.metaForTest());
    uint64_t u64Seq = 1;
    check(store.readRegistrationSeq(kCv26ProjectA, u64Seq) && u64Seq == 0,
          "cv26 映射：拒绝不推进登记序号");
    std::vector<Json> vFacts;
    check(store.listFacts(kCv26ProjectA, vFacts) && vFacts.empty(),
          "cv26 映射：拒绝不留事实");

    // materializer 真正产生的无事实终态（invalid/unsupported）允许 -1。
    const std::string strImportB(32, 'c');
    check(cv26EnqueueAndClaim(engine, kCv26ProjectA, strImportB, uint64_t{2000000}),
          "cv26 映射：任务 B 领取");
    Json jsNoFact = {{"index_ordinal", uint64_t{0}},
                     {"record_index", -1},
                     {"record_type", "training_run"},
                     {"record_id", "ignored"},
                     {"status", "invalid"},
                     {"reason_code", "INVALID_PAYLOAD"}};
    Json jsAllowed = fnFinish(strImportB, Json::array(), Json::array({jsNoFact}));
    check(jsAllowed.value("ok", false), "cv26 映射：无事实终态项仍可完成");
    check(cv26ReadMeta(engine, "lineage/import/" + sp::engine::encodeSegment(kCv26ProjectA) +
                                   "/" + strImportB)
                  .value("state", "") == "PARTIAL",
          "cv26 映射：无事实 invalid 项使任务 PARTIAL");
    check(cv26ReadMeta(engine, cv26ItemKey(kCv26ProjectA, strImportB, 0))
                  .value("reason_code", std::string()) == "INVALID_PAYLOAD",
          "cv26 映射：无事实终态保留 materializer 原因");
    engine.stop();
}

// #7：真实 conflict resolve 入口按项目+冲突组分域；同 key/正文跨冲突不串回执。
void testCv26ConflictResolveScopedIdem(const fs::path &pathRoot) {
    sp::Config config = cv26EngineConfig(pathRoot, "lineage-cv26-conflict-idem");
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv26 矛盾幂等：引擎启动");
    waitEngineLeader(engine, "cv26 矛盾幂等");
    const std::string strSubjectA(32, 'a');
    const std::string strSubjectB(32, 'b');
    const std::string strUser = "cv26-conflict-admin";
    const std::string strSession(64, 'd');
    check(cv26SeedAdmin(engine, kCv26ProjectA, strUser, strSession),
          "cv26 矛盾幂等：管理员会话");

    sp::engine::lineage::LineageStore store(engine.metaForTest());
    const auto fnRecord = [](const std::string &strId, const std::string &strSubject,
                             const std::string &strVariant) {
        sp::engine::lineage::ProjectedRecord record;
        record.m_strRecordType = "training_run";
        record.m_strRecordId = strId;
        record.m_strProducerComponent = "external/export";
        record.m_strProducerVersion = "v1";
        record.m_jsOccurredAt = "2026-11-30T00:00:00Z";
        record.m_jsSubject = cv26PackageRef(strSubject, 1);
        record.m_vLinks = Json::array();
        record.m_vGaps = Json::array();
        record.m_jsPayload = Json{{"variant", strVariant}};
        return record;
    };
    sp::engine::lineage::IngestOutcome outcome;
    std::string strError;
    check(store.ingestRecords(kCv26ProjectA, {fnRecord("conf-a", strSubjectA, "1")},
                              "2026-11-30T00:00:01Z", {}, outcome, strError),
          "cv26 矛盾幂等：冲突 A 首条接收");
    check(store.ingestRecords(kCv26ProjectA, {fnRecord("conf-a", strSubjectA, "2")},
                              "2026-11-30T00:00:02Z", {}, outcome, strError),
          "cv26 矛盾幂等：冲突 A 异摘要生成矛盾组");
    check(store.ingestRecords(kCv26ProjectA, {fnRecord("conf-b", strSubjectB, "3")},
                              "2026-11-30T00:00:03Z", {}, outcome, strError),
          "cv26 矛盾幂等：冲突 B 首条接收");
    check(store.ingestRecords(kCv26ProjectA, {fnRecord("conf-b", strSubjectB, "4")},
                              "2026-11-30T00:00:04Z", {}, outcome, strError),
          "cv26 矛盾幂等：冲突 B 异摘要生成矛盾组");
    std::vector<Json> vConflicts;
    check(store.listConflicts(kCv26ProjectA, vConflicts) && vConflicts.size() == 2,
          "cv26 矛盾幂等：两个独立矛盾组");
    const auto fnFind = [&](const std::string &strSubjectId) -> Json {
        for (const Json &jsConflict : vConflicts) {
            if (jsConflict["subject"].value("id", "") == strSubjectId) {
                return jsConflict;
            }
        }
        return Json::object();
    };
    const Json jsConflictA = fnFind(strSubjectA);
    const Json jsConflictB = fnFind(strSubjectB);
    check(!jsConflictA.empty() && !jsConflictB.empty() &&
              jsConflictA.value("revision", uint64_t{0}) ==
                  jsConflictB.value("revision", uint64_t{0}),
          "cv26 矛盾幂等：两组 revision 相同，可复用同一正文");
    const Json jsBody = {{"expected_revision", jsConflictA.value("revision", uint64_t{0})},
                         {"decision", "REJECT_ALL"},
                         {"selected_record_sha256", nullptr},
                         {"reason", "same body scoped idem"}};
    const EngineResult resolvedA = engine.lineageResolveConflict(
        kCv26ProjectA, jsConflictA.value("conflict_id", ""), jsBody, strUser, strSession,
        "conflict-shared-key");
    check(resolvedA.m_nStatus == 200, "cv26 矛盾幂等：冲突 A 处理成功");
    const EngineResult resolvedB = engine.lineageResolveConflict(
        kCv26ProjectA, jsConflictB.value("conflict_id", ""), jsBody, strUser, strSession,
        "conflict-shared-key");
    check(resolvedB.m_nStatus == 200 && !resolvedB.m_jsBody.value("replayed", false),
          "cv26 矛盾幂等：同 key/正文的冲突 B 实际执行而非回放 A");
    check(store.readConflict(kCv26ProjectA, jsConflictB.value("conflict_id", ""))
                  .value_or(Json::object())
                  .value("state", "") == "RESOLVED",
          "cv26 矛盾幂等：冲突 B 落为 RESOLVED");
    const EngineResult replayA = engine.lineageResolveConflict(
        kCv26ProjectA, jsConflictA.value("conflict_id", ""), jsBody, strUser, strSession,
        "conflict-shared-key");
    check(replayA.m_nStatus == 200 && replayA.m_jsBody.value("replayed", false),
          "cv26 矛盾幂等：同作用域同请求正常回放");
    engine.stop();
}

// 调度器最小年龄边界：QUEUED 0s 不领取、1s 可正常领取；RUNNING 租约过期仍接管。
void testImportSweepMinimumAgeBoundary(const fs::path &pathRoot) {
    sp::Config config = cv26EngineConfig(pathRoot, "lineage-import-sweep-min-age");
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "最小年龄：引擎启动");
    waitEngineLeader(engine, "最小年龄");

    // 先停后台 worker，再由固定时钟直驱一轮扫描，避免 2s 轮询带来的非确定性。
    stopEngineBackgroundForTest(engine);
    stopLineageImportWorkerForTest(engine);

    sp::engine::lineage::LineageStore store(engine.metaForTest());
    uint64_t u64FeatureRevision = 0;
    check(store.writeFeature(true, 0, u64FeatureRevision), "最小年龄：启用血缘");

    const auto optNow = sp::parseRfc3339("2026-12-07T12:00:00Z");
    check(optNow.has_value(), "最小年龄：固定时钟可解析");
    if (!optNow.has_value()) {
        engine.stop();
        return;
    }

    sp::engine::MetaState &meta = engine.metaForTest();
    const std::string strProject = kCv26ProjectA;
    const std::string strTransfer = "transfer-import-sweep-min-age";
    const auto fnWriteTask = [&](const std::string &strImportId, const std::string &strState,
                                 std::chrono::seconds age) {
        const Json jsSource = {{"package_id", std::string(32, '9')},
                               {"version", 1},
                               {"manifest_digest", std::string(64, '9')}};
        const Json jsTask = {
            {"import_id", strImportId},
            {"project_id", strProject},
            {"revision", 1},
            {"state", strState},
            {"source_ref", jsSource},
            {"transfer_id", strTransfer},
            {"index_path", "lineage-index.json"},
            {"index_sha256", std::string(64, '9')},
            {"transfer_manifest_path", "manifest.json"},
            {"transfer_manifest_sha256", std::string(64, '9')},
            {"processed", 0},
            {"total", 0},
            {"initial_counts", Json::object()},
            {"current_counts", Json::object()},
            {"epoch", 1},
            {"attempt", 0},
            {"max_attempts", 3},
            {"lease_until", nullptr},
            {"cancel_requested", false},
            {"last_error_code", nullptr},
            {"created_at", sp::formatRfc3339(*optNow - age)},
            {"started_at", nullptr},
            {"completed_at", nullptr}};
        const Json jsMeta = {
            {"project_id", strProject},
            {"import_id", strImportId},
            {"epoch", 1},
            {"attempt", 0},
            {"lease_until_ms", 0},
            {"index_path", "lineage-index.json"},
            {"index_sha256", std::string(64, '9')},
            {"transfer_manifest_path", "manifest.json"},
            {"transfer_manifest_sha256", std::string(64, '9')},
            {"transfer_id", strTransfer},
            {"source_ref", jsSource}};
        const std::string strTaskPrefix =
            "lineage/import/" + sp::engine::encodeSegment(strProject) + "/";
        const std::string strMetaPrefix =
            "lineage/import_meta/" + sp::engine::encodeSegment(strProject) + "/";
        return meta.putGeneric(sp::engine::MetaState::cfMeta(),
                               strTaskPrefix + strImportId, sp::dumpJson(jsTask)) &&
               meta.putGeneric(sp::engine::MetaState::cfMeta(),
                               strMetaPrefix + strImportId, sp::dumpJson(jsMeta));
    };

    const std::string strQueued0(32, 'a');
    const std::string strQueued1(32, 'b');
    const std::string strRunning(32, 'c');
    check(fnWriteTask(strQueued0, "QUEUED", std::chrono::seconds(0)),
          "最小年龄：写入 0s QUEUED");
    check(fnWriteTask(strQueued1, "QUEUED", std::chrono::seconds(1)),
          "最小年龄：写入 1s QUEUED");
    check(fnWriteTask(strRunning, "RUNNING", std::chrono::seconds(1)),
          "最小年龄：写入租约过期的 RUNNING");

    sp::setClockOverride(optNow);
    const bool bSwept = sp::engine::lineageImportSweepForTest(engine);
    sp::setClockOverride(std::nullopt);
    check(bSwept, "最小年龄：一轮扫描领取了可接管任务");

    const std::string strTaskPrefix =
        "lineage/import/" + sp::engine::encodeSegment(strProject) + "/";
    const std::string strMetaPrefix =
        "lineage/import_meta/" + sp::engine::encodeSegment(strProject) + "/";
    const Json jsQueued0 = cv26ReadMeta(engine, strTaskPrefix + strQueued0);
    const Json jsQueued0Meta = cv26ReadMeta(engine, strMetaPrefix + strQueued0);
    check(jsQueued0.value("state", "") == "QUEUED" &&
              jsQueued0.value("revision", uint64_t{0}) == 1,
          "最小年龄：0s QUEUED 保持 QUEUED 且 revision 不变");
    check(jsQueued0Meta.value("epoch", uint64_t{0}) == 1 &&
              jsQueued0Meta.value("attempt", uint64_t{0}) == 0,
          "最小年龄：0s QUEUED epoch/attempt 不变");

    const Json jsQueued1 = cv26ReadMeta(engine, strTaskPrefix + strQueued1);
    const Json jsQueued1Meta = cv26ReadMeta(engine, strMetaPrefix + strQueued1);
    check(jsQueued1.value("state", "") == "FAILED",
          "最小年龄：1s QUEUED 被领取并推进终态");
    check(jsQueued1Meta.value("epoch", uint64_t{0}) == 2 &&
              jsQueued1Meta.value("attempt", uint64_t{0}) == 1,
          "最小年龄：1s QUEUED epoch/attempt 推进");

    check(cv26ReadMeta(engine, strTaskPrefix + strRunning).value("state", "") == "FAILED",
          "最小年龄：RUNNING 租约过期仍可接管");
    engine.stop();
}

// C：复核扫描有界轮转 + 类型安全；前三项目未决时后续项目不会被永久饿死。
void testLineageReviewScanRotation() {
    const auto fnEntry = [](char cProject, const std::string &strValue) {
        return std::make_pair(
            "lineage/review/" + sp::engine::encodeSegment(std::string(32, cProject)) + "/1",
            strValue);
    };
    const Json jsLive = {{"items", Json::array({Json{{"record", Json::object()}}})}};
    std::vector<std::pair<std::string, std::string>> vEntries;
    vEntries.push_back(fnEntry('1', sp::dumpJson(Json{{"state", "CONSUMED"}})));
    vEntries.push_back(fnEntry('2', "not-json"));
    vEntries.push_back(fnEntry('3', sp::dumpJson(Json{{"items", "not-array"}})));
    vEntries.push_back(fnEntry('4', sp::dumpJson(jsLive)));
    vEntries.push_back(fnEntry('5', sp::dumpJson(jsLive)));
    vEntries.push_back(fnEntry('6', sp::dumpJson(jsLive)));
    vEntries.push_back(fnEntry('7', sp::dumpJson(jsLive)));
    const sp::engine::LineageReviewScan scan =
        sp::engine::selectLineageReviewProjects(vEntries, 3, true);
    check(scan.m_vProjects.size() == 3, "复核轮转：一轮最多 3 个项目");
    check(scan.m_vProjects.size() == 3 && scan.m_vProjects[0] == std::string(32, '4') &&
              scan.m_vProjects[1] == std::string(32, '5') &&
              scan.m_vProjects[2] == std::string(32, '6'),
          "复核轮转：跳过墓碑/畸形键并选中前三个真实等待项目");
    check(scan.m_strNextAfterKey == vEntries[5].first,
          "复核轮转：受限停下时游标停在最后扫描键");

    std::vector<std::pair<std::string, std::string>> vAfter(vEntries.begin() + 6,
                                                            vEntries.end());
    const sp::engine::LineageReviewScan scanNext =
        sp::engine::selectLineageReviewProjects(vAfter, 3, false);
    check(scanNext.m_vProjects.size() == 1 && scanNext.m_vProjects[0] == std::string(32, '7'),
          "复核轮转：下一轮从游标继续，后续项目不被饿死");
    check(scanNext.m_strNextAfterKey.empty(), "复核轮转：扫描结束回到起点");

    const auto entryOnlyLive = fnEntry('8', sp::dumpJson(jsLive));
    const sp::engine::LineageReviewScan scanTruncated =
        sp::engine::selectLineageReviewProjects({entryOnlyLive}, 3, true);
    check(scanTruncated.m_vProjects.size() == 1 &&
              scanTruncated.m_strNextAfterKey == entryOnlyLive.first,
          "复核轮转：截断页即使未凑满也推进游标");
    const sp::engine::LineageReviewScan scanEmpty =
        sp::engine::selectLineageReviewProjects({}, 3, false);
    check(scanEmpty.m_vProjects.empty() && scanEmpty.m_strNextAfterKey.empty(),
          "复核轮转：空页清空游标");
}


// C：outbox 扫描与 review 独立；跳过 ACK 墓碑，游标轮转保证后续项目不被饿死。
void testLineageOutboxScanRotation() {
    const auto fnEntry = [](char cProject, const std::string &strValue) {
        return std::make_pair(
            "lineage/outbox/" + sp::engine::encodeSegment(std::string(32, cProject)) + "/" +
                std::string(32, '0'),
            strValue);
    };
    const Json jsLive = {{"outbox_id", std::string(32, '0')},
                         {"fact", Json{{"schema_version", 1}}}};
    std::vector<std::pair<std::string, std::string>> vEntries;
    vEntries.push_back(fnEntry('1', sp::dumpJson(Json{{"acked", true}})));
    vEntries.push_back(fnEntry('2', "not-json"));
    vEntries.push_back(fnEntry('3', sp::dumpJson(Json{{"fact", "not-object"}})));
    vEntries.push_back(fnEntry('4', sp::dumpJson(jsLive)));
    vEntries.push_back(fnEntry('5', sp::dumpJson(jsLive)));
    vEntries.push_back(fnEntry('6', sp::dumpJson(jsLive)));
    vEntries.push_back(fnEntry('7', sp::dumpJson(jsLive)));
    const sp::engine::LineageOutboxScan scan =
        sp::engine::selectLineageOutboxProjects(vEntries, 3, true);
    check(scan.m_vProjects.size() == 3, "outbox 轮转：一轮最多 3 个项目");
    check(scan.m_vProjects.size() == 3 && scan.m_vProjects[0] == std::string(32, '4') &&
              scan.m_vProjects[1] == std::string(32, '5') &&
              scan.m_vProjects[2] == std::string(32, '6'),
          "outbox 轮转：跳过 ACK 墓碑/畸形键并选中前三个待投影项目");
    check(scan.m_strNextAfterKey == vEntries[5].first,
          "outbox 轮转：受限停下时游标停在最后扫描键");

    std::vector<std::pair<std::string, std::string>> vAfter(vEntries.begin() + 6,
                                                            vEntries.end());
    const sp::engine::LineageOutboxScan scanNext =
        sp::engine::selectLineageOutboxProjects(vAfter, 3, false);
    check(scanNext.m_vProjects.size() == 1 && scanNext.m_vProjects[0] == std::string(32, '7'),
          "outbox 轮转：下一轮从游标继续，后续项目不被饿死");
    check(scanNext.m_strNextAfterKey.empty(), "outbox 轮转：扫描结束回到起点");

    const auto entryOnlyLive = fnEntry('8', sp::dumpJson(jsLive));
    const sp::engine::LineageOutboxScan scanTruncated =
        sp::engine::selectLineageOutboxProjects({entryOnlyLive}, 3, true);
    check(scanTruncated.m_vProjects.size() == 1 &&
              scanTruncated.m_strNextAfterKey == entryOnlyLive.first,
          "outbox 轮转：截断页即使未凑满也推进游标");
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
    const char *szRoot = std::getenv("SP_ENGINE_UNIT_ROOT");
    const fs::path pathRoot = (szRoot != nullptr && *szRoot != '\0')
                                  ? fs::path(szRoot)
                                  : fs::path("/tmp/sp-engine-lineage-import");
    try {
        testCv26IngestConsistent(pathRoot);
    } catch (const std::exception &error) {
        std::cerr << "testCv26IngestConsistent: " << error.what() << "\n";
        return 2;
    }
    try {
        testCv26FinishActualStatuses(pathRoot);
    } catch (const std::exception &error) {
        std::cerr << "testCv26FinishActualStatuses: " << error.what() << "\n";
        return 2;
    }
    try {
        testCv26RenewedLeaseCompletion(pathRoot);
    } catch (const std::exception &error) {
        std::cerr << "testCv26RenewedLeaseCompletion: " << error.what() << "\n";
        return 2;
    }
    try {
        testCv26CompetingClaimAndStaleCompletion(pathRoot);
    } catch (const std::exception &error) {
        std::cerr << "testCv26CompetingClaimAndStaleCompletion: " << error.what() << "\n";
        return 2;
    }
    try {
        testCv26ImportActions(pathRoot);
    } catch (const std::exception &error) {
        std::cerr << "testCv26ImportActions: " << error.what() << "\n";
        return 2;
    }
    testCv26ExecutionEntryVersions();
    try {
        testCv26FinishRejectsBadMapping(pathRoot);
    } catch (const std::exception &error) {
        std::cerr << "testCv26FinishRejectsBadMapping: " << error.what() << "\n";
        return 2;
    }
    try {
        testCv26ConflictResolveScopedIdem(pathRoot);
    } catch (const std::exception &error) {
        std::cerr << "testCv26ConflictResolveScopedIdem: " << error.what() << "\n";
        return 2;
    }
    try {
        testImportSweepMinimumAgeBoundary(pathRoot);
    } catch (const std::exception &error) {
        std::cerr << "testImportSweepMinimumAgeBoundary: " << error.what() << "\n";
        return 2;
    }
    testLineageReviewScanRotation();
    testLineageOutboxScanRotation();
    std::cout << "血缘导入计划：" << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures
              << " 项\n";
    return g_nEngineFailures == 0 ? 0 : 1;
}
