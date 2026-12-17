/**
 * @file engine_lineage_report_publish_unit.cpp
 * @brief PUBLISH RawWrite 规划器的私有链接单测（真实临时 RocksDB 8.9.1 基线）。
 *
 * 只验证本切片：不写文件、不跑运行时端点、不 GC。覆盖 happy path、报告幂等/墓碑/冲突、
 * 精确 stage/hold/chunkgen/chunk record/副本证明、staging/quota 原子释放、可选反向索引、
 * 可选幂等回执、apply 失败重试、legacy purge、溢出与形状错误。
 */

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <unistd.h>

#include "common/config.h"
#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/keycodec.h"
#include "engine/lineage_report_ownership.h"
#include "engine/lineage_report_publish.h"
#include "engine/lineage_report_stage.h"
#include "engine/metastate.h"

namespace {

using namespace sp;
using namespace sp::engine;
using namespace sp::engine::lineage_report_ownership;
using namespace sp::engine::lineage_report_publish;
using namespace sp::engine::lineage_report_stage;
namespace ownership = sp::engine::lineage_report_ownership;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

std::string hex32(uint32_t u32Value) {
    static const char kHex[] = "0123456789abcdef";
    std::string strOut(32, '0');
    for (int nShift = 0; nShift < 8; ++nShift) {
        strOut[31 - static_cast<std::size_t>(nShift)] =
            kHex[(u32Value >> (nShift * 4)) & 0xFu];
    }
    return strOut;
}

std::string hex64(uint32_t u32Value) {
    return hex32(u32Value) + hex32(u32Value + 1);
}

struct Fixture {
    std::string m_strProject;
    std::string m_strQuery;
    std::string m_strBlob;
    std::string m_strReportSha;
    std::string m_strChunkId;
    uint64_t m_u64SizeBytes = 1024;
    uint64_t m_u64StageGeneration = 7;

    StageBuildRequest stageRequest(uint64_t u64ApplyIndex = 42, uint64_t u64Quota = 0,
                                   bool bGateEnabled = true) const {
        StageBuildRequest request;
        request.m_identity.m_strProjectId = m_strProject;
        request.m_identity.m_strQueryId = m_strQuery;
        request.m_identity.m_strBlobId = m_strBlob;
        request.m_identity.m_strReportSha256 = m_strReportSha;
        request.m_identity.m_u64SizeBytes = m_u64SizeBytes;
        request.m_identity.m_u64Generation = m_u64StageGeneration;
        request.m_block.m_u32Index = 0;
        request.m_block.m_strChunkId = m_strChunkId;
        request.m_block.m_u64Length = m_u64SizeBytes;
        request.m_block.m_u64Reservation = 0;
        request.m_block.m_vTargetReplicas = {"node-a", "node-b"};
        request.m_u64ApplyIndex = u64ApplyIndex;
        request.m_u64ProjectReports = u64Quota;
        request.m_bGateEnabled = bGateEnabled;
        return request;
    }

    PublishBuildRequest publishRequest(const StageRecord &stage,
                                       uint64_t u64ApplyIndex = 43) const {
        PublishBuildRequest request;
        request.m_identity = stage.m_identity;
        request.m_fileEvidence.m_block = stage.m_block;
        request.m_fileEvidence.m_vDurablyVerifiedReplicas = {"node-a", "node-b"};
        request.m_jsHeader = Json{{"nodes", Json::array()}, {"edges", Json::array()}};
        request.m_strObservedAt = "2026-12-07T00:00:00Z";
        request.m_u64ApplyIndex = u64ApplyIndex;
        request.m_bGateEnabled = true;
        request.m_i64CreatedAtMs = 1700000000000;
        return request;
    }
};

Fixture makeFixture(uint32_t u32Base) {
    Fixture fixture;
    fixture.m_strProject = hex32(u32Base);
    fixture.m_strQuery = hex32(u32Base + 1);
    fixture.m_strBlob = hex32(u32Base + 2);
    fixture.m_strReportSha = hex64(u32Base + 3);
    fixture.m_strChunkId = hex64(u32Base + 10);
    return fixture;
}

std::string reportRecordKey(const Fixture &fixture) {
    return "lineage/query/" + encodeSegment(fixture.m_strProject) + "/" +
           fixture.m_strQuery;
}

std::string quotaKey(const Fixture &fixture) {
    return "lineage/quota/" + encodeSegment(fixture.m_strProject);
}

Config makeMetaConfig(const std::filesystem::path &pathRoot) {
    Config config;
    config.m_pathRoot = pathRoot;
    return config;
}

std::filesystem::path makeRoot(const std::string &strName) {
    return std::filesystem::path("/tmp/opencode") /
           ("sp-lineage-report-publish-" + strName + "-" +
            std::to_string(static_cast<long long>(::getpid())));
}

std::optional<Json> readJson(MetaState &meta, const std::string &strCf,
                             const std::string &strKey) {
    const std::optional<std::string> optRaw = meta.getGeneric(strCf, strKey);
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    try {
        return parseJsonStrict(*optRaw, "test json");
    } catch (const std::exception &) {
        return Json::object();
    }
}

void deleteKey(MetaState &meta, const std::string &strCf, const std::string &strKey) {
    check(meta.applyBatch({MetaState::rawDelete(strCf, strKey)}), "delete key");
}

StageRecord seedStage(MetaState &meta, const Fixture &fixture,
                      uint64_t u64ApplyIndex = 42) {
    const StageBuildResult result = buildStageWrites(meta, fixture.stageRequest(u64ApplyIndex));
    check(result.m_eStatus == StageBuildStatus::kReady,
          "seed stage ready: " + result.m_strReason);
    check(meta.applyBatch(result.m_vWrites), "seed stage apply");
    return result.m_stage;
}

void seedChunkAtGeneration(MetaState &meta, const StageRecord &stage, uint64_t u64Generation,
                           bool bCommitted,
                           const std::vector<std::string> &vDurableReplicas = {}) {
    ChunkRecord chunk;
    chunk.m_strChunkId = stage.m_block.m_strChunkId;
    chunk.m_u64Length = stage.m_block.m_u64Length;
    chunk.m_strSha256 = stage.m_block.m_strChunkId;
    chunk.m_u32PgId = 1;
    chunk.m_nDesiredReplicas = 2;
    chunk.m_vReplicaNodes =
        vDurableReplicas.empty() ? stage.m_block.m_vTargetReplicas : vDurableReplicas;
    chunk.m_u64Generation = u64Generation;
    chunk.m_i64CreatedAtMs = 1700000000000;
    chunk.m_eState = bCommitted ? ChunkState::kCommitted : ChunkState::kDurable;
    check(meta.putChunk(chunk), "seed chunk record");
}

void seedChunk(MetaState &meta, const Fixture &fixture, const StageRecord &stage,
               bool bCommitted = true,
               const std::vector<std::string> &vDurableReplicas = {}) {
    static_cast<void>(fixture);
    // 精确 replicated generation：chunk record 必须与 stage reservation 完全相等。
    seedChunkAtGeneration(meta, stage, stage.m_block.m_u64Reservation, bCommitted,
                          vDurableReplicas);
}

void setStaging(MetaState &meta, const Fixture &fixture, uint64_t u64Count, uint64_t u64Bytes) {
    check(meta.putGeneric(MetaState::cfMeta(), ownership::stagingKey(fixture.m_strProject),
                          dumpJson({{"count", u64Count}, {"bytes", u64Bytes}})),
          "set staging");
}

void setQuota(MetaState &meta, const Fixture &fixture, uint64_t u64Reports,
              uint64_t u64ActiveImports = 0) {
    check(meta.putGeneric(MetaState::cfMeta(), quotaKey(fixture),
                          dumpJson({{"reports", u64Reports},
                                    {"active_imports", u64ActiveImports}})),
          "set quota");
}

void seedIdempotency(MetaState &meta, const Fixture &fixture, const std::string &strKey,
                     const std::string &strFingerprint) {
    check(meta.applyBatch({MetaState::rawPut(
              MetaState::cfIdempotency(), keyIdempotency("lineage", strKey),
              dumpJson({{"status", 200},
                        {"response", dumpJson(Json{{"query_id", fixture.m_strQuery}})},
                        {"fingerprint", strFingerprint},
                        {"created_at_ms", 0},
                        {"tenant", "lineage"},
                        {"key", strKey}}))}),
          "seed idempotency");
}

uint64_t stagingCount(MetaState &meta, const Fixture &fixture) {
    const std::optional<Json> js = readJson(
        meta, MetaState::cfMeta(), ownership::stagingKey(fixture.m_strProject));
    return js.has_value() ? js->value("count", uint64_t{0}) : 0;
}

uint64_t stagingBytes(MetaState &meta, const Fixture &fixture) {
    const std::optional<Json> js = readJson(
        meta, MetaState::cfMeta(), ownership::stagingKey(fixture.m_strProject));
    return js.has_value() ? js->value("bytes", uint64_t{0}) : 0;
}

void expectReject(MetaState &meta, const PublishBuildRequest &request,
                  PublishBuildStatus eExpected, const std::string &strLabel) {
    const PublishBuildResult result = buildPublishWrites(meta, request);
    check(result.m_eStatus == eExpected,
          strLabel + ": 期望状态 " + std::to_string(static_cast<int>(eExpected)) +
              "，实际 " + std::to_string(static_cast<int>(result.m_eStatus)) + " " +
              result.m_strReason);
    check(result.m_vWrites.empty(), strLabel + ": 失败不返回写入");
    check(result.m_jsReceipt.empty(), strLabel + ": 失败不返回回执");
}

void checkNoPublishedState(MetaState &meta, const Fixture &fixture,
                           const std::string &strLabel) {
    check(!meta.getGeneric(MetaState::cfMeta(), keyObject(fixture.m_strBlob)).has_value(),
          strLabel + ": 不写对象记录");
    check(!meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob))
               .has_value(),
          strLabel + ": 不写 typed owner");
    check(!meta.getGeneric(MetaState::cfMeta(), reportRecordKey(fixture)).has_value(),
          strLabel + ": 不写报告记录");
    check(!meta.getGeneric(MetaState::cfMeta(), quotaKey(fixture)).has_value(),
          strLabel + ": 不写配额");
}

void testHappyPathAndIdempotency() {
    const std::filesystem::path pathRoot = makeRoot("happy");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot), "node-1");
        meta.open();

        const Fixture fixture = makeFixture(10);
        const StageRecord stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);

        PublishBuildRequest request = fixture.publishRequest(stage);
        request.m_idempotency.m_strTenant = "lineage";
        request.m_idempotency.m_strKey = "publish-1";
        request.m_idempotency.m_strFingerprint = hex64(500);
        const PublishBuildResult ready = buildPublishWrites(meta, request);
        check(ready.m_eStatus == PublishBuildStatus::kReady,
              "happy: kReady: " + ready.m_strReason);
        check(ready.m_vWrites.size() == 8, "happy: 七类发布写入加幂等回执");
        check(ready.m_jsReceipt.value("query_id", std::string()) == fixture.m_strQuery,
              "happy: 回执 query_id");
        check(ready.m_jsReceipt.value("report_sha256", std::string()) == fixture.m_strReportSha,
              "happy: 回执摘要");
        check(!meta.getGeneric(MetaState::cfMeta(), keyObject(fixture.m_strBlob)).has_value(),
              "happy: builder 本身不落盘");
        check(meta.applyBatch(ready.m_vWrites), "happy: apply 成功");

        // 对象记录：COMMITTED、单块、内容身份绑定。
        const std::optional<ObjectRecord> optObject = meta.getObject(fixture.m_strBlob);
        check(optObject.has_value(), "happy: 对象记录存在");
        if (optObject.has_value()) {
            check(optObject->m_eState == ObjectState::kCommitted, "happy: COMMITTED");
            check(optObject->m_strTenant == fixture.m_strProject, "happy: 对象 tenant");
            check(optObject->m_u64Size == fixture.m_u64SizeBytes, "happy: 对象大小");
            check(optObject->m_u32ChunkCount == 1, "happy: chunk_count 1");
            check(optObject->m_strSha256 == fixture.m_strChunkId, "happy: 对象内容摘要");
            check(optObject->m_u64CommitIndex == 43, "happy: commit_index");
            check(optObject->m_vChunks.size() == 1, "happy: 一个块引用");
            if (optObject->m_vChunks.size() == 1) {
                check(optObject->m_vChunks[0].m_strChunkId == fixture.m_strChunkId,
                      "happy: 块引用 chunk_id");
                check(optObject->m_vChunks[0].m_u64Length == fixture.m_u64SizeBytes,
                      "happy: 块引用长度");
            }
        }

        // 最终 hold：同键覆盖，保留 stage epoch/generation/目标副本。
        const std::optional<Json> jsHold = readJson(
            meta, MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 0));
        check(jsHold.has_value(), "happy: hold 存在");
        if (jsHold.has_value()) {
            check(jsHold->value("generation", uint64_t{0}) ==
                      stage.m_block.m_u64Reservation,
                  "happy: hold 精确预约代际");
            check(jsHold->value("stage_epoch", uint64_t{0}) == fixture.m_u64StageGeneration,
                  "happy: hold stage epoch");
            check(jsHold->value("target_replicas", std::vector<std::string>()) ==
                      std::vector<std::string>({"node-a", "node-b"}),
                  "happy: hold 目标副本");
        }

        // typed owner：HELD、非 adopted、非 gc_eligible、generation 绑定 stage。
        const std::optional<std::string> optOwnerRaw =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob));
        check(optOwnerRaw.has_value(), "happy: owner 存在");
        if (optOwnerRaw.has_value()) {
            std::string strReason;
            const std::optional<OwnerRecord> optOwner =
                decodeOwnerRecord(*optOwnerRaw, &strReason);
            check(optOwner.has_value(), "happy: owner 可解码: " + strReason);
            if (optOwner.has_value()) {
                check(optOwner->m_strState == ownership::kOwnerStateHeld,
                      "happy: owner HELD");
                check(!optOwner->m_bAdopted, "happy: owner 非 adopted");
                // provenance：普通 durable replica quorum、adopted=false 与精确 hold/chunkgen
                // 都不推导 owned-fresh；PUBLISH 只写 HELD/gc_eligible=false。
                check(!optOwner->m_bGcEligible, "happy: owner 非 gc_eligible");
                check(ownerMatchesPublishedStage(*optOwner, stage.m_identity),
                      "happy: owner 精确匹配 stage");
            }
        }

        // v2 receipt：不新增字段，保留既有 schema_version=2 形状。
        const std::optional<Json> jsReport =
            readJson(meta, MetaState::cfMeta(), reportRecordKey(fixture));
        check(jsReport.has_value(), "happy: v2 receipt 存在");
        if (jsReport.has_value()) {
            check(jsReport->value("schema_version", 0) == 2, "happy: receipt schema 2");
            check(jsReport->value("report_blob_id", std::string()) == fixture.m_strBlob,
                  "happy: receipt blob");
            check(jsReport->value("report_sha256", std::string()) == fixture.m_strReportSha,
                  "happy: receipt sha");
            check(jsReport->value("revision", 0) == 1, "happy: receipt revision");
            check(!jsReport->value("purged", true), "happy: receipt purged=false");
            check(jsReport->value("observed_at", std::string()) ==
                      "2026-12-07T00:00:00Z",
                  "happy: receipt observed_at");
            check(jsReport->contains("header") && (*jsReport)["header"].is_object(),
                  "happy: receipt header");
        }

        // STAGE 释放：stage 行删除，count/bytes 归零；quota reports+1。
        check(!meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(fixture.m_strBlob))
                   .has_value(),
              "happy: stage 行删除");
        check(stagingCount(meta, fixture) == 0, "happy: staging count 释放");
        check(stagingBytes(meta, fixture) == 0, "happy: staging bytes 释放");
        const std::optional<Json> jsQuota =
            readJson(meta, MetaState::cfMeta(), quotaKey(fixture));
        check(jsQuota.has_value() && jsQuota->value("reports", uint64_t{0}) == 1,
              "happy: quota reports+1");
        check(jsQuota.has_value() && jsQuota->value("active_imports", uint64_t{0}) == 0,
              "happy: quota 保留 active_imports");

        // chunkgen/chunk record 未被发布改写。
        const std::optional<Json> jsGen = readJson(
            meta, MetaState::cfChunks(), MetaState::keyChunkGeneration(fixture.m_strChunkId));
        check(jsGen.has_value() &&
                  jsGen->value("generation", uint64_t{0}) == stage.m_block.m_u64Reservation,
              "happy: chunkgen generation 不变");
        check(jsGen.has_value() && jsGen->value("last_index", uint64_t{0}) == 42,
              "happy: chunkgen last_index 不变");
        const std::optional<ChunkRecord> optChunk = meta.getChunk(fixture.m_strChunkId);
        check(optChunk.has_value() &&
                  optChunk->m_u64Generation == stage.m_block.m_u64Reservation,
              "happy: chunk record generation 精确等于 stage reservation");

        // 幂等回执：状态、指纹与响应。
        const std::optional<Json> jsIdem = readJson(
            meta, MetaState::cfIdempotency(), keyIdempotency("lineage", "publish-1"));
        check(jsIdem.has_value(), "happy: 幂等回执存在");
        if (jsIdem.has_value()) {
            check(jsIdem->value("fingerprint", std::string()) == hex64(500),
                  "happy: 幂等指纹");
            check(jsIdem->value("status", 0) == 200, "happy: 幂等状态");
            check(jsIdem->value("response", std::string()).find(fixture.m_strReportSha) !=
                      std::string::npos,
                  "happy: 幂等响应含摘要");
        }

        // 成功重试：幂等键命中且报告可见同摘要 => 回放既有回执，不写。
        const PublishBuildResult replay = buildPublishWrites(meta, request);
        check(replay.m_eStatus == PublishBuildStatus::kReplayExisting,
              "retry: idempotency replay: " + replay.m_strReason);
        check(replay.m_vWrites.empty(), "retry: 不写");
        check(replay.m_jsReceipt.value("report_sha256", std::string()) ==
                  fixture.m_strReportSha,
              "retry: 返回既有回执");

        // 无幂等键的可见同摘要重试：仍是幂等成功，不写。
        PublishBuildRequest noIdempotency = request;
        noIdempotency.m_idempotency = PublishIdempotency();
        const PublishBuildResult visible = buildPublishWrites(meta, noIdempotency);
        check(visible.m_eStatus == PublishBuildStatus::kAlreadyReceived,
              "retry: already received: " + visible.m_strReason);
        check(visible.m_vWrites.empty(), "retry: already received 不写");

        // 已清理重试：墓碑优先，410 且不复活。
        check(meta.applyBatch({MetaState::rawPut(
                  MetaState::cfMeta(), reportRecordKey(fixture),
                  dumpJson({{"schema_version", 1},
                            {"query_id", fixture.m_strQuery},
                            {"revision", 2},
                            {"purged", true},
                            {"purged_at", "2026-12-07T00:00:01Z"},
                            {"reason", "test"}}))}),
              "purge: seed tombstone");
        const PublishBuildResult purged = buildPublishWrites(meta, request);
        check(purged.m_eStatus == PublishBuildStatus::kAlreadyPurged,
              "purge: already purged");
        check(purged.m_vWrites.empty(), "purge: 不写");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testConflictsAndGuards() {
    const std::filesystem::path pathRoot = makeRoot("conflicts");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot), "node-1");
        meta.open();

        // gate disabled：stage 存在但 gate 关闭。
        Fixture fixture = makeFixture(20);
        StageRecord stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        PublishBuildRequest request = fixture.publishRequest(stage);
        request.m_bGateEnabled = false;
        expectReject(meta, request, PublishBuildStatus::kGateDisabled, "gate disabled");
        checkNoPublishedState(meta, fixture, "gate disabled");

        // 无 stage、无报告。
        fixture = makeFixture(21);
        request = fixture.publishRequest(stage);
        request.m_identity = StageIdentity{fixture.m_strProject, fixture.m_strQuery,
                                           fixture.m_strBlob, fixture.m_strReportSha,
                                           fixture.m_u64SizeBytes, fixture.m_u64StageGeneration};
        request.m_fileEvidence.m_block.m_strChunkId = fixture.m_strChunkId;
        request.m_fileEvidence.m_block.m_u64Length = fixture.m_u64SizeBytes;
        request.m_fileEvidence.m_block.m_u64Reservation = 1;
        request.m_fileEvidence.m_block.m_vTargetReplicas = {"node-a", "node-b"};
        expectReject(meta, request, PublishBuildStatus::kStageMissing, "stage missing");

        // stage 损坏。
        fixture = makeFixture(22);
        check(meta.putGeneric(MetaState::cfMeta(), ownership::stageKey(fixture.m_strBlob),
                              "{not json"),
              "seed corrupt stage");
        request = fixture.publishRequest(stage);
        request.m_identity = StageIdentity{fixture.m_strProject, fixture.m_strQuery,
                                           fixture.m_strBlob, fixture.m_strReportSha,
                                           fixture.m_u64SizeBytes, fixture.m_u64StageGeneration};
        expectReject(meta, request, PublishBuildStatus::kStageCorrupt, "stage corrupt");

        // stage 身份冲突。
        fixture = makeFixture(23);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        request = fixture.publishRequest(stage);
        request.m_identity.m_strQueryId = hex32(900);
        expectReject(meta, request, PublishBuildStatus::kStageConflict, "stage conflict");

        // 文件证明未核验。
        fixture = makeFixture(24);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        request = fixture.publishRequest(stage);
        request.m_fileEvidence.m_vDurablyVerifiedReplicas.clear();
        expectReject(meta, request, PublishBuildStatus::kFileEvidenceUnverified,
                     "file evidence unverified");

        // 文件证明使用别的代际（latest chunk 不能冒充 stage 预约）。
        fixture = makeFixture(25);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        request = fixture.publishRequest(stage);
        request.m_fileEvidence.m_block.m_u64Reservation += 1;
        expectReject(meta, request, PublishBuildStatus::kFileEvidenceMismatch,
                     "file evidence latest generation");

        // hold 缺失。
        fixture = makeFixture(26);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        deleteKey(meta, MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 0));
        expectReject(meta, fixture.publishRequest(stage), PublishBuildStatus::kHoldMissing,
                     "hold missing");

        // hold 损坏。
        fixture = makeFixture(27);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 0),
                              "{not json"),
              "seed corrupt hold");
        expectReject(meta, fixture.publishRequest(stage), PublishBuildStatus::kHoldCorrupt,
                     "hold corrupt");

        // hold 代际不符。
        fixture = makeFixture(28);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(
                  MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 0),
                  dumpJson({{"index", 0},
                            {"chunk_id", fixture.m_strChunkId},
                            {"length", fixture.m_u64SizeBytes},
                            {"generation", stage.m_block.m_u64Reservation + 1},
                            {"stage_epoch", fixture.m_u64StageGeneration},
                            {"target_replicas", {"node-a", "node-b"}}})),
              "seed mismatched hold");
        expectReject(meta, fixture.publishRequest(stage), PublishBuildStatus::kHoldConflict,
                     "hold generation conflict");

        // chunkgen 缺失/损坏/代际不符/max_gc 越过预约。
        fixture = makeFixture(29);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        deleteKey(meta, MetaState::cfChunks(),
                  MetaState::keyChunkGeneration(fixture.m_strChunkId));
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kChunkGenerationMissing, "chunkgen missing");

        fixture = makeFixture(30);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(MetaState::cfChunks(),
                              MetaState::keyChunkGeneration(fixture.m_strChunkId),
                              "{not json"),
              "seed corrupt chunkgen");
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kChunkGenerationCorrupt, "chunkgen corrupt");

        fixture = makeFixture(31);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(
                  MetaState::cfChunks(), MetaState::keyChunkGeneration(fixture.m_strChunkId),
                  dumpJson({{"generation", stage.m_block.m_u64Reservation + 1},
                            {"last_index", 42},
                            {"max_gc", 0}})),
              "seed mismatched chunkgen");
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kChunkGenerationConflict, "chunkgen generation");

        fixture = makeFixture(32);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(
                  MetaState::cfChunks(), MetaState::keyChunkGeneration(fixture.m_strChunkId),
                  dumpJson({{"generation", stage.m_block.m_u64Reservation},
                            {"last_index", 42},
                            {"max_gc", stage.m_block.m_u64Reservation}})),
              "seed recycled chunkgen");
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kChunkGenerationConflict, "chunkgen recycled");

        // chunk record 缺失/冲突/未 COMMITTED。
        fixture = makeFixture(33);
        stage = seedStage(meta, fixture);
        expectReject(meta, fixture.publishRequest(stage), PublishBuildStatus::kChunkRecordMissing,
                     "chunk record missing");

        fixture = makeFixture(34);
        stage = seedStage(meta, fixture);
        {
            ChunkRecord chunk;
            chunk.m_strChunkId = fixture.m_strChunkId;
            chunk.m_u64Length = fixture.m_u64SizeBytes + 1;
            chunk.m_strSha256 = fixture.m_strChunkId;
            chunk.m_vReplicaNodes = {"node-a", "node-b"};
            chunk.m_u64Generation = stage.m_block.m_u64Reservation;
            chunk.m_eState = ChunkState::kCommitted;
            check(meta.putChunk(chunk), "seed mismatched chunk");
        }
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kChunkRecordConflict, "chunk record length");

        fixture = makeFixture(35);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage, false);
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kChunkStateNotCommitted, "chunk not committed");

        // 回归：chunkgen 恰好等于 stage reservation，但 chunk record 是一个更新的代际，
        // 必须拒绝；不能把“更新的块记录”当成精确 replicated generation 证据。
        fixture = makeFixture(49);
        stage = seedStage(meta, fixture);
        seedChunkAtGeneration(meta, stage, stage.m_block.m_u64Reservation + 1, true);
        {
            const PublishBuildResult newer = buildPublishWrites(
                meta, fixture.publishRequest(stage));
            check(newer.m_eStatus == PublishBuildStatus::kChunkRecordConflict,
                  "chunk record newer generation: conflict");
            check(newer.m_strReason == "chunk_record_generation_not_exact",
                  "chunk record newer generation: 明确原因");
            check(newer.m_vWrites.empty(), "chunk record newer generation: 不写");
        }
        const std::optional<Json> jsFloor = readJson(
            meta, MetaState::cfChunks(), MetaState::keyChunkGeneration(fixture.m_strChunkId));
        check(jsFloor.has_value() &&
                  jsFloor->value("generation", uint64_t{0}) == stage.m_block.m_u64Reservation,
              "chunk record newer generation: chunkgen 仍匹配 stage");

        // 对象/blob owner/typed owner 占用。
        fixture = makeFixture(36);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(MetaState::cfMeta(), keyObject(fixture.m_strBlob), "{}"),
              "seed object");
        expectReject(meta, fixture.publishRequest(stage), PublishBuildStatus::kObjectCollision,
                     "object collision");

        fixture = makeFixture(37);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(MetaState::cfMeta(), MetaState::keyBlobOwner(fixture.m_strBlob),
                              "{}"),
              "seed blob owner");
        expectReject(meta, fixture.publishRequest(stage), PublishBuildStatus::kOwnerCollision,
                     "blob owner collision");

        fixture = makeFixture(38);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob),
                              "{}"),
              "seed typed owner");
        expectReject(meta, fixture.publishRequest(stage), PublishBuildStatus::kOwnerCollision,
                     "typed owner collision");

        // 可见同摘要/异摘要/墓碑。
        fixture = makeFixture(39);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(MetaState::cfMeta(), reportRecordKey(fixture),
                              dumpJson({{"schema_version", 2},
                                        {"query_id", fixture.m_strQuery},
                                        {"revision", 3},
                                        {"report_sha256", fixture.m_strReportSha},
                                        {"purged", false}})),
              "seed visible same report");
        const PublishBuildResult same = buildPublishWrites(meta, fixture.publishRequest(stage));
        check(same.m_eStatus == PublishBuildStatus::kAlreadyReceived,
              "visible same: already received");
        check(same.m_vWrites.empty(), "visible same: 不写");

        fixture = makeFixture(40);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(MetaState::cfMeta(), reportRecordKey(fixture),
                              dumpJson({{"schema_version", 2},
                                        {"query_id", fixture.m_strQuery},
                                        {"revision", 1},
                                        {"report_sha256", hex64(800)},
                                        {"purged", false}})),
              "seed conflicting report");
        expectReject(meta, fixture.publishRequest(stage), PublishBuildStatus::kQueryConflict,
                     "report content conflict");

        fixture = makeFixture(41);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(MetaState::cfMeta(), reportRecordKey(fixture),
                              dumpJson({{"schema_version", 1},
                                        {"query_id", fixture.m_strQuery},
                                        {"revision", 2},
                                        {"purged", true}})),
              "seed legacy tombstone");
        expectReject(meta, fixture.publishRequest(stage), PublishBuildStatus::kAlreadyPurged,
                     "legacy purge");

        // 幂等：异指纹冲突；有回执但无报告/stage 歧义；stage 仍在但回执存在歧义。
        fixture = makeFixture(42);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        request = fixture.publishRequest(stage);
        request.m_idempotency.m_strTenant = "lineage";
        request.m_idempotency.m_strKey = "publish-conflict";
        request.m_idempotency.m_strFingerprint = hex64(501);
        seedIdempotency(meta, fixture, "publish-conflict", hex64(502));
        expectReject(meta, request, PublishBuildStatus::kIdempotencyConflict,
                     "idempotency conflict");

        fixture = makeFixture(43);
        request = PublishBuildRequest();
        request.m_identity = StageIdentity{fixture.m_strProject, fixture.m_strQuery,
                                           fixture.m_strBlob, fixture.m_strReportSha,
                                           fixture.m_u64SizeBytes, fixture.m_u64StageGeneration};
        request.m_fileEvidence.m_block.m_u32Index = 0;
        request.m_fileEvidence.m_block.m_strChunkId = fixture.m_strChunkId;
        request.m_fileEvidence.m_block.m_u64Length = fixture.m_u64SizeBytes;
        request.m_fileEvidence.m_block.m_u64Reservation = 1;
        request.m_fileEvidence.m_block.m_vTargetReplicas = {"node-a", "node-b"};
        request.m_fileEvidence.m_vDurablyVerifiedReplicas = {"node-a", "node-b"};
        request.m_jsHeader = Json{{"nodes", Json::array()}};
        request.m_strObservedAt = "2026-12-07T00:00:00Z";
        request.m_u64ApplyIndex = 43;
        request.m_bGateEnabled = true;
        request.m_idempotency.m_strTenant = "lineage";
        request.m_idempotency.m_strKey = "publish-orphan";
        request.m_idempotency.m_strFingerprint = hex64(503);
        seedIdempotency(meta, fixture, "publish-orphan", hex64(503));
        expectReject(meta, request, PublishBuildStatus::kStateAmbiguous,
                     "idempotency without report");

        fixture = makeFixture(44);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        request = fixture.publishRequest(stage);
        request.m_idempotency.m_strTenant = "lineage";
        request.m_idempotency.m_strKey = "publish-pending";
        request.m_idempotency.m_strFingerprint = hex64(504);
        seedIdempotency(meta, fixture, "publish-pending", hex64(504));
        expectReject(meta, request, PublishBuildStatus::kStateAmbiguous,
                     "idempotency with pending stage");

        // 形状错误。
        fixture = makeFixture(45);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        request = fixture.publishRequest(stage);
        request.m_u64ApplyIndex = 0;
        expectReject(meta, request, PublishBuildStatus::kInvalidRequest, "apply index 0");

        request = fixture.publishRequest(stage);
        request.m_jsHeader = Json::array();
        expectReject(meta, request, PublishBuildStatus::kInvalidRequest, "header array");

        request = fixture.publishRequest(stage);
        request.m_strObservedAt = std::string(200, 'x');
        expectReject(meta, request, PublishBuildStatus::kInvalidRequest, "observed_at too long");

        // durable 证明必须只列 stage 冻结目标集合内的副本。
        fixture = makeFixture(46);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        request = fixture.publishRequest(stage);
        request.m_fileEvidence.m_vDurablyVerifiedReplicas = {"node-a", "node-c"};
        expectReject(meta, request, PublishBuildStatus::kFileEvidenceMismatch,
                     "durable proof replica not in stage targets");

        // 文件证明块本身仍必须与 stage 冻结集合完全一致。
        request = fixture.publishRequest(stage);
        request.m_fileEvidence.m_block.m_vTargetReplicas = {"node-a", "node-c"};
        expectReject(meta, request, PublishBuildStatus::kFileEvidenceMismatch,
                     "file evidence replica set");

        // chunk record 的副本证据必须与 stage 目标集合完全一致。
        fixture = makeFixture(47);
        stage = seedStage(meta, fixture);
        {
            ChunkRecord chunk;
            chunk.m_strChunkId = fixture.m_strChunkId;
            chunk.m_u64Length = fixture.m_u64SizeBytes;
            chunk.m_strSha256 = fixture.m_strChunkId;
            chunk.m_vReplicaNodes = {"node-a", "node-c"};
            chunk.m_u64Generation = stage.m_block.m_u64Reservation;
            chunk.m_eState = ChunkState::kCommitted;
            check(meta.putChunk(chunk), "seed chunk with wrong replicas");
        }
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kChunkRecordConflict, "chunk record replicas");

        // 配额字段类型错误 fail closed。
        fixture = makeFixture(48);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(MetaState::cfMeta(), quotaKey(fixture),
                              dumpJson({{"reports", "not-a-number"},
                                        {"active_imports", 0}})),
              "seed typed quota");
        expectReject(meta, fixture.publishRequest(stage), PublishBuildStatus::kQuotaCorrupt,
                     "quota type");

        // 三目标场景：证明 durable quorum（2/3）即可发布，不要求全部目标都新建成功。
        fixture = makeFixture(50);
        {
            StageBuildRequest stageRequest = fixture.stageRequest();
            stageRequest.m_block.m_vTargetReplicas = {"node-a", "node-b", "node-c"};
            const StageBuildResult stageResult = buildStageWrites(meta, stageRequest);
            check(stageResult.m_eStatus == StageBuildStatus::kReady,
                  "quorum: stage ready");
            check(meta.applyBatch(stageResult.m_vWrites), "quorum: stage apply");
            stage = stageResult.m_stage;
            seedChunk(meta, fixture, stage, true, {"node-a", "node-b"});
            request = fixture.publishRequest(stage);
            request.m_fileEvidence.m_vDurablyVerifiedReplicas = {"node-a", "node-b"};
            const PublishBuildResult quorum = buildPublishWrites(meta, request);
            check(quorum.m_eStatus == PublishBuildStatus::kReady,
                  "quorum: 2/3 ready: " + quorum.m_strReason);
            check(meta.applyBatch(quorum.m_vWrites), "quorum: apply");
            check(meta.getObject(fixture.m_strBlob).has_value(), "quorum: object committed");
        }

        // 三目标场景：chunk record 若声称全部冻结目标都已 durable，但 proof 只有 quorum，
        // 必须拒绝——记录不得把未确认的计划目标伪装成已确认副本。
        fixture = makeFixture(52);
        {
            StageBuildRequest stageRequest = fixture.stageRequest();
            stageRequest.m_block.m_vTargetReplicas = {"node-a", "node-b", "node-c"};
            const StageBuildResult stageResult = buildStageWrites(meta, stageRequest);
            check(stageResult.m_eStatus == StageBuildStatus::kReady,
                  "fictitious full record: stage ready");
            check(meta.applyBatch(stageResult.m_vWrites),
                  "fictitious full record: stage apply");
            stage = stageResult.m_stage;
            seedChunk(meta, fixture, stage);  // full 3-target record
            request = fixture.publishRequest(stage);
            request.m_fileEvidence.m_vDurablyVerifiedReplicas = {"node-a", "node-b"};
            const PublishBuildResult fictitious = buildPublishWrites(meta, request);
            check(fictitious.m_eStatus == PublishBuildStatus::kFileEvidenceMismatch,
                  "fictitious full record: proof must equal durable record");
            check(fictitious.m_vWrites.empty(), "fictitious full record: no writes");
        }

        // 三目标场景：只证明 1 个副本不足 durable quorum，拒绝。
        fixture = makeFixture(51);
        {
            StageBuildRequest stageRequest = fixture.stageRequest();
            stageRequest.m_block.m_vTargetReplicas = {"node-a", "node-b", "node-c"};
            const StageBuildResult stageResult = buildStageWrites(meta, stageRequest);
            check(stageResult.m_eStatus == StageBuildStatus::kReady,
                  "quorum reject: stage ready");
            check(meta.applyBatch(stageResult.m_vWrites), "quorum reject: stage apply");
            stage = stageResult.m_stage;
            seedChunk(meta, fixture, stage);
            request = fixture.publishRequest(stage);
            request.m_fileEvidence.m_vDurablyVerifiedReplicas = {"node-a"};
            expectReject(meta, request, PublishBuildStatus::kFileEvidenceUnverified,
                         "quorum reject: 1/3");
        }

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testCountersAndRetry() {
    const std::filesystem::path pathRoot = makeRoot("counters");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot), "node-1");
        meta.open();

        // staging 计数缺失/损坏/下溢。
        Fixture fixture = makeFixture(60);
        StageRecord stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        deleteKey(meta, MetaState::cfMeta(), ownership::stagingKey(fixture.m_strProject));
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kStagingCounterCorrupt, "staging missing");

        fixture = makeFixture(61);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(MetaState::cfMeta(), ownership::stagingKey(fixture.m_strProject),
                              "{not json"),
              "seed corrupt staging");
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kStagingCounterCorrupt, "staging corrupt");

        fixture = makeFixture(62);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        setStaging(meta, fixture, 0, fixture.m_u64SizeBytes);
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kStagingCounterCorrupt, "staging count underflow");

        fixture = makeFixture(63);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        setStaging(meta, fixture, 1, fixture.m_u64SizeBytes - 1);
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kStagingCounterCorrupt, "staging bytes underflow");

        // 配额损坏 / 溢出 / 边界。
        fixture = makeFixture(64);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        check(meta.putGeneric(MetaState::cfMeta(), quotaKey(fixture), "{not json"),
              "seed corrupt quota");
        expectReject(meta, fixture.publishRequest(stage), PublishBuildStatus::kQuotaCorrupt,
                     "quota corrupt");

        fixture = makeFixture(65);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        setQuota(meta, fixture, std::numeric_limits<uint64_t>::max());
        expectReject(meta, fixture.publishRequest(stage),
                     PublishBuildStatus::kReportQuotaExceeded, "quota overflow");

        fixture = makeFixture(66);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        setQuota(meta, fixture, 9999, 5);
        const PublishBuildResult boundary = buildPublishWrites(meta, fixture.publishRequest(stage));
        check(boundary.m_eStatus == PublishBuildStatus::kReady,
              "quota boundary: ready: " + boundary.m_strReason);
        check(meta.applyBatch(boundary.m_vWrites), "quota boundary: apply");
        const std::optional<Json> jsQuota =
            readJson(meta, MetaState::cfMeta(), quotaKey(fixture));
        check(jsQuota.has_value() && jsQuota->value("reports", uint64_t{0}) == 10000,
              "quota boundary: reports 10000");
        check(jsQuota.has_value() && jsQuota->value("active_imports", uint64_t{0}) == 5,
              "quota boundary: active_imports 保留");

        // apply 失败不落任何发布状态；同一 stage 重试成功。
        fixture = makeFixture(67);
        stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);
        PublishBuildRequest request = fixture.publishRequest(stage);
        request.m_idempotency.m_strTenant = "lineage";
        request.m_idempotency.m_strKey = "publish-retry";
        request.m_idempotency.m_strFingerprint = hex64(600);
        const PublishBuildResult ready = buildPublishWrites(meta, request);
        check(ready.m_eStatus == PublishBuildStatus::kReady, "retry: ready");
        meta.failNextBatchForTest();
        check(!meta.applyBatch(ready.m_vWrites), "retry: 首次批次失败");
        check(meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(fixture.m_strBlob))
                  .has_value(),
              "retry: stage 保留");
        check(meta.getGeneric(MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 0))
                  .has_value(),
              "retry: hold 保留");
        check(stagingCount(meta, fixture) == 1 && stagingBytes(meta, fixture) == fixture.m_u64SizeBytes,
              "retry: staging 计数不变");
        checkNoPublishedState(meta, fixture, "retry failure");
        check(!meta.getGeneric(MetaState::cfIdempotency(),
                               keyIdempotency("lineage", "publish-retry"))
                   .has_value(),
              "retry: 幂等回执未落盘");

        const PublishBuildResult retry = buildPublishWrites(meta, request);
        check(retry.m_eStatus == PublishBuildStatus::kReady,
              "retry: 可复用精确 stage: " + retry.m_strReason);
        check(meta.applyBatch(retry.m_vWrites), "retry: 重试成功");
        check(meta.getObject(fixture.m_strBlob).has_value(), "retry: 对象已提交");
        check(stagingCount(meta, fixture) == 0, "retry: staging 已释放");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testDigestVerification() {
    const std::string strCanonical = R"({"nodes":[],"query_id":"abc"})";
    const std::string strCanonicalSha = sha256Hex(strCanonical);
    const ReportByteDigestEvidence canonical =
        verifyReportByteDigests(strCanonical, strCanonicalSha, strCanonicalSha);
    check(canonical.m_bBytesParsed, "digest: canonical parses");
    check(canonical.m_bRawBytesMatchHold, "digest: canonical matches hold");
    check(canonical.m_bRawBytesMatchReportSha, "digest: canonical matches report sha");
    check(canonical.m_bCanonicalReportMatchesReportSha,
          "digest: canonical report sha matches");

    // 物理字节非规范（含空白）：hold 按原始字节摘要；逻辑摘要按 parse+canonical 重算。
    const std::string strPretty = R"({ "nodes" : [], "query_id" : "abc" })";
    const std::string strPrettySha = sha256Hex(strPretty);
    const ReportByteDigestEvidence typed =
        verifyReportByteDigests(strPretty, strPrettySha, strCanonicalSha);
    check(typed.m_bBytesParsed, "digest: pretty parses");
    check(typed.m_bRawBytesMatchHold, "digest: pretty raw bytes match hold");
    check(!typed.m_bRawBytesMatchReportSha, "digest: pretty raw bytes != report sha");
    check(typed.m_bCanonicalReportMatchesReportSha,
          "digest: pretty canonical report sha matches");

    const ReportByteDigestEvidence mismatch =
        verifyReportByteDigests(strPretty, strPrettySha, sha256Hex("other"));
    check(!mismatch.m_bRawBytesMatchReportSha &&
              !mismatch.m_bCanonicalReportMatchesReportSha,
          "digest: neither raw nor canonical matches other digest");

    const std::string strBad = "{not json";
    const ReportByteDigestEvidence malformed =
        verifyReportByteDigests(strBad, sha256Hex(strBad), strCanonicalSha);
    check(!malformed.m_bBytesParsed, "digest: malformed not parsed");
    check(!malformed.m_bCanonicalReportMatchesReportSha,
          "digest: malformed no logical match");

    // 未登记 body-sans-checksum 方案不得被猜中。
    const ReportByteDigestEvidence unregistered = verifyReportByteDigests(
        strCanonical, strCanonicalSha, sha256Hex(R"({"nodes":[]})"));
    check(!unregistered.m_bRawBytesMatchReportSha &&
              !unregistered.m_bCanonicalReportMatchesReportSha,
          "digest: body-sans-checksum is not inferred");
}

void testReverseIndexEnabled() {
    const std::filesystem::path pathRoot = makeRoot("chunkref");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot), "node-1");
        meta.open();
        check(meta.setChunkRefIndexFlag(true, true), "chunkref: 启用标记");

        const Fixture fixture = makeFixture(70);
        const StageRecord stage = seedStage(meta, fixture);
        seedChunk(meta, fixture, stage);

        // stage 已写同键反向索引；发布应接受并保留精确值。
        const PublishBuildResult ready = buildPublishWrites(meta, fixture.publishRequest(stage));
        check(ready.m_eStatus == PublishBuildStatus::kReady,
              "chunkref: ready: " + ready.m_strReason);
        check(meta.applyBatch(ready.m_vWrites), "chunkref: apply");
        const std::optional<Json> jsRef = readJson(
            meta, MetaState::cfChunkRefs(),
            keyChunkRefObject(fixture.m_strChunkId, fixture.m_strBlob, 0));
        check(jsRef.has_value(), "chunkref: 索引存在");
        if (jsRef.has_value()) {
            check(jsRef->value("owner_kind", std::string()) == kChunkRefOwnerObject,
                  "chunkref: owner_kind");
            check(jsRef->value("owner_id", std::string()) == fixture.m_strBlob,
                  "chunkref: owner_id");
        }

        // 同键异值必须冲突，不覆盖。
        const Fixture fixture2 = makeFixture(71);
        const StageRecord stage2 = seedStage(meta, fixture2);
        seedChunk(meta, fixture2, stage2);
        check(meta.putGeneric(
                  MetaState::cfChunkRefs(),
                  keyChunkRefObject(fixture2.m_strChunkId, fixture2.m_strBlob, 0),
                  dumpJson({{"owner_kind", kChunkRefOwnerObject},
                            {"owner_id", fixture2.m_strBlob},
                            {"index", 1}})),
              "chunkref: seed conflicting value");
        expectReject(meta, fixture2.publishRequest(stage2),
                     PublishBuildStatus::kChunkRefCollision, "chunkref collision");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

}  // namespace

int main() {
    testHappyPathAndIdempotency();
    testConflictsAndGuards();
    testCountersAndRetry();
    testDigestVerification();
    testReverseIndexEnabled();
    if (g_nFailures != 0) {
        std::cerr << g_nFailures << "/" << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "engine_lineage_report_publish_unit: " << g_nChecks << " checks passed\n";
    return 0;
}
