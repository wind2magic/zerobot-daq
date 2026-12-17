/**
 * @file engine_lineage_report_stage_unit.cpp
 * @brief STAGE RawWrite 规划器的私有链接单测（真实临时 RocksDB 基线）。
 *
 * 只验证本切片：不写文件、不发布、不 GC。每个用例使用独立项目/对象 ID 与临时库，
 * 覆盖 happy path、精确重放、配额/fence、碰撞、staging 计数、chunkgen 预约、索引门控与
 * apply 批失败不推进状态。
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
#include "engine/lineage_report_stage.h"
#include "engine/metastate.h"

namespace {

using namespace sp;
using namespace sp::engine;
using namespace sp::engine::lineage_report_ownership;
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

    StageBuildRequest request(uint64_t u64ApplyIndex = 42, uint64_t u64Quota = 0,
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

Config makeMetaConfig(const std::filesystem::path &pathRoot) {
    Config config;
    config.m_pathRoot = pathRoot;
    return config;
}

std::filesystem::path makeRoot(const std::string &strName) {
    return std::filesystem::path("/tmp/opencode") /
           ("sp-lineage-report-stage-" + strName + "-" +
            std::to_string(static_cast<long long>(::getpid())));
}

Json readJson(MetaState &meta, const std::string &strCf, const std::string &strKey,
              const std::string &strWhat) {
    const std::optional<std::string> optRaw = meta.getGeneric(strCf, strKey);
    if (!optRaw.has_value()) {
        check(false, strWhat + ": 键不存在");
        return Json::object();
    }
    try {
        return parseJsonStrict(*optRaw, strWhat);
    } catch (const std::exception &) {
        check(false, strWhat + ": 不是合法 JSON");
        return Json::object();
    }
}

Json readStaging(MetaState &meta, const Fixture &fixture) {
    return readJson(meta, MetaState::cfMeta(), ownership::stagingKey(fixture.m_strProject),
                    "staging 计数");
}

Json readGeneration(MetaState &meta, const Fixture &fixture) {
    return readJson(meta, MetaState::cfChunks(),
                    MetaState::keyChunkGeneration(fixture.m_strChunkId), "chunkgen 水位");
}

void checkNoStageAdvance(MetaState &meta, const Fixture &fixture,
                         const StageBuildResult &result, const std::string &strLabel,
                         bool bExpectStagingAbsent = true,
                         bool bExpectChunkGenAbsent = true) {
    check(result.m_vWrites.empty(), strLabel + ": 失败不返回写入");
    check(!meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(fixture.m_strBlob))
               .has_value(),
          strLabel + ": 不写 stage");
    check(!meta.getGeneric(MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 0))
               .has_value(),
          strLabel + ": 不写 hold");
    if (bExpectChunkGenAbsent) {
        check(!meta.getGeneric(MetaState::cfChunks(),
                               MetaState::keyChunkGeneration(fixture.m_strChunkId))
                   .has_value(),
              strLabel + ": 不写 chunkgen");
    }
    if (bExpectStagingAbsent) {
        check(!meta.getGeneric(MetaState::cfMeta(),
                               ownership::stagingKey(fixture.m_strProject))
                   .has_value(),
              strLabel + ": 不写 staging 计数");
    }
}

void testHappyPathAndReplay() {
    const std::filesystem::path pathRoot = makeRoot("happy");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot), "node-1");
        meta.open();

        const Fixture fixture = makeFixture(10);
        const StageBuildRequest request = fixture.request();
        const StageBuildResult ready = buildStageWrites(meta, request);
        check(ready.m_eStatus == StageBuildStatus::kReady,
              "happy: kReady: " + ready.m_strReason);
        check(ready.m_vWrites.size() == 4, "happy: 默认四类写入");
        check(ready.m_stage.m_block.m_u64Reservation == 1, "happy: 首次 chunk 代际为 1");
        check(ready.m_stage.m_block.m_vTargetReplicas ==
                  std::vector<std::string>({"node-a", "node-b"}),
              "happy: 冻结目标副本");
        check(!meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(fixture.m_strBlob))
                   .has_value(),
              "happy: builder 本身不落盘");
        check(meta.applyBatch(ready.m_vWrites), "happy: apply 成功");

        std::string strReason;
        const auto optStage = ownership::decodeStageRecord(
            *meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(fixture.m_strBlob)),
            &strReason);
        check(optStage.has_value(), "happy: stage 可解码: " + strReason);
        if (optStage.has_value()) {
            check(optStage->m_block.m_u64Reservation == 1, "happy: stage 预约已填");
            check(optStage->m_identity.m_u64Generation == fixture.m_u64StageGeneration,
                  "happy: stage epoch");
            check(optStage->m_block.m_strChunkId == fixture.m_strChunkId,
                  "happy: 块内容摘要");
        }

        const Json jsHold =
            readJson(meta, MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 0), "hold");
        check(jsHold.value("index", 1U) == 0, "happy: hold index 0");
        check(jsHold.value("chunk_id", std::string()) == fixture.m_strChunkId,
              "happy: hold chunk_id");
        check(jsHold.value("length", uint64_t{0}) == fixture.m_u64SizeBytes,
              "happy: hold length");
        check(jsHold.value("generation", uint64_t{0}) == 1, "happy: hold generation");
        check(jsHold.value("stage_epoch", uint64_t{0}) == fixture.m_u64StageGeneration,
              "happy: hold stage_epoch");
        check(jsHold.value("target_replicas", std::vector<std::string>()) ==
                  std::vector<std::string>({"node-a", "node-b"}),
              "happy: hold 冻结目标副本");

        const Json jsGeneration = readGeneration(meta, fixture);
        check(jsGeneration.value("generation", uint64_t{0}) == 1, "happy: chunkgen generation");
        check(jsGeneration.value("last_index", uint64_t{0}) == 42, "happy: chunkgen last_index");
        check(jsGeneration.value("max_gc", uint64_t{1}) == 0, "happy: chunkgen max_gc 保留");

        const Json jsStaging = readStaging(meta, fixture);
        check(jsStaging.value("count", uint64_t{0}) == 1, "happy: staging count");
        check(jsStaging.value("bytes", uint64_t{0}) == fixture.m_u64SizeBytes,
              "happy: staging bytes");

        check(!meta.getGeneric(MetaState::cfMeta(), keyObject(fixture.m_strBlob)).has_value(),
              "happy: 不写对象记录");
        check(!meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob))
                   .has_value(),
              "happy: 不写 owner");
        check(!meta.getGeneric(MetaState::cfMeta(), reportRecordKey(fixture)).has_value(),
              "happy: 不写报告记录");
        check(!meta.getGeneric(MetaState::cfMeta(),
                               "lineage/quota/" + encodeSegment(fixture.m_strProject))
                   .has_value(),
              "happy: 不写配额");

        // - 模拟文件写入后对象记录出现；同一 stage 重试仍必须复用既有记录。
        check(meta.putGeneric(MetaState::cfMeta(), keyObject(fixture.m_strBlob), "{}"),
              "happy: 模拟对象记录");
        const StageBuildResult replay = buildStageWrites(meta, request);
        check(replay.m_eStatus == StageBuildStatus::kReplayExisting, "replay: 既有 stage");
        check(replay.m_vWrites.empty(), "replay: 不返回写入");
        check(replay.m_stage.m_block.m_u64Reservation == 1, "replay: 复用既有预约");
        check(readStaging(meta, fixture).value("count", uint64_t{0}) == 1,
              "replay: 不重复计数");
        check(readGeneration(meta, fixture).value("generation", uint64_t{0}) == 1,
              "replay: 不推进代际");

        // - 目标副本变化不覆盖既有冻结集合。
        StageBuildRequest reqOtherNodes = request;
        reqOtherNodes.m_block.m_vTargetReplicas = {"node-c"};
        const StageBuildResult replayNodes = buildStageWrites(meta, reqOtherNodes);
        check(replayNodes.m_eStatus == StageBuildStatus::kReplayExisting,
              "replay: 副本差异不冲突");
        check(replayNodes.m_stage.m_block.m_vTargetReplicas ==
                  std::vector<std::string>({"node-a", "node-b"}),
              "replay: 既有目标副本获胜");

        // - 同 stage 身份、不同报告摘要/块摘要 => 冲突，不覆盖。
        StageBuildRequest reqConflict = request;
        reqConflict.m_identity.m_strReportSha256 = hex64(90);
        const StageBuildResult conflictSha = buildStageWrites(meta, reqConflict);
        check(conflictSha.m_eStatus == StageBuildStatus::kStageConflict,
              "conflict: 报告摘要不同");
        check(conflictSha.m_vWrites.empty(), "conflict: 不返回写入");
        StageBuildRequest reqBlock = request;
        reqBlock.m_block.m_strChunkId = hex64(91);
        check(buildStageWrites(meta, reqBlock).m_eStatus == StageBuildStatus::kStageConflict,
              "conflict: 块摘要不同");

        // - 输入拒绝：预约必须由本层填、索引必须非 0、身份必须 32hex、正文有界。
        StageBuildRequest reqInvalid = request;
        reqInvalid.m_block.m_u64Reservation = 1;
        check(buildStageWrites(meta, reqInvalid).m_eStatus ==
                  StageBuildStatus::kInvalidRequest,
              "invalid: 预填预约拒绝");
        reqInvalid = request;
        reqInvalid.m_u64ApplyIndex = 0;
        check(buildStageWrites(meta, reqInvalid).m_eStatus ==
                  StageBuildStatus::kInvalidRequest,
              "invalid: index 0 拒绝");
        reqInvalid = request;
        reqInvalid.m_identity.m_strBlobId = "report-" + fixture.m_strBlob;
        check(buildStageWrites(meta, reqInvalid).m_eStatus ==
                  StageBuildStatus::kInvalidRequest,
              "invalid: report- 前缀拒绝");
        reqInvalid = request;
        reqInvalid.m_identity.m_u64SizeBytes = kReportMaxBytes + 1;
        reqInvalid.m_block.m_u64Length = kReportMaxBytes + 1;
        check(buildStageWrites(meta, reqInvalid).m_eStatus ==
                  StageBuildStatus::kInvalidRequest,
              "invalid: 超过 16MiB 拒绝");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testCollisionsAndGuards() {
    const std::filesystem::path pathRoot = makeRoot("collisions");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot), "node-1");
        meta.open();

        Fixture fixture = makeFixture(20);
        checkNoStageAdvance(meta, fixture,
                            buildStageWrites(meta, fixture.request(42, 0, false)),
                            "gate disabled");
        fixture = makeFixture(21);
        checkNoStageAdvance(meta, fixture,
                            buildStageWrites(meta, fixture.request(42, kMaxReportsPerProject,
                                                                   true)),
                            "quota exceeded");

        fixture = makeFixture(22);
        check(meta.putGeneric(MetaState::cfMeta(), reportRecordKey(fixture),
                              dumpJson({{"purged", false},
                                        {"report_sha256", fixture.m_strReportSha}})),
              "seed visible report");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "already received");
        check(buildStageWrites(meta, fixture.request(42, kMaxReportsPerProject, true))
                      .m_eStatus == StageBuildStatus::kAlreadyReceived,
              "already received: 配额满仍幂等");

        fixture = makeFixture(23);
        check(meta.putGeneric(MetaState::cfMeta(), reportRecordKey(fixture),
                              dumpJson({{"purged", true}})),
              "seed tombstone");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "already purged");

        fixture = makeFixture(24);
        check(meta.putGeneric(MetaState::cfMeta(), reportRecordKey(fixture),
                              dumpJson({{"purged", false},
                                        {"report_sha256", hex64(200)}})),
              "seed conflicting report");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "query conflict");

        fixture = makeFixture(25);
        check(meta.putGeneric(MetaState::cfMeta(), reportRecordKey(fixture), "{not json"),
              "seed corrupt report");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "corrupt report");

        fixture = makeFixture(26);
        check(meta.putGeneric(MetaState::cfMeta(), keyObject(fixture.m_strBlob), "{}"),
              "seed object");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "object collision");

        fixture = makeFixture(27);
        check(meta.putGeneric(MetaState::cfMeta(), MetaState::keyBlobOwner(fixture.m_strBlob),
                              "{}"),
              "seed blob owner");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "blob owner collision");

        fixture = makeFixture(28);
        check(meta.putGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob),
                              "{}"),
              "seed report owner");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "report owner collision");

        fixture = makeFixture(29);
        check(meta.putGeneric(MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 0), "{}"),
              "seed hold 0");
        const StageBuildResult hold0 = buildStageWrites(meta, fixture.request());
        check(hold0.m_eStatus == StageBuildStatus::kHoldCollision, "hold 0 collision");
        check(hold0.m_vWrites.empty(), "hold 0 collision: 不返回写入");
        check(!meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(fixture.m_strBlob))
                   .has_value(),
              "hold 0 collision: 不写 stage");
        check(!meta.getGeneric(MetaState::cfChunks(),
                               MetaState::keyChunkGeneration(fixture.m_strChunkId))
                   .has_value(),
              "hold 0 collision: 不写 chunkgen");
        check(meta.getGeneric(MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 0))
                      .value_or("") == "{}",
              "hold 0 collision: 既有 hold 不变");

        fixture = makeFixture(30);
        check(meta.putGeneric(MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 1), "{}"),
              "seed hold 1");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "hold prefix collision");

        fixture = makeFixture(31);
        check(meta.putGeneric(MetaState::cfMeta(), ownership::stageKey(fixture.m_strBlob),
                              "{not json"),
              "seed corrupt stage");
        const StageBuildResult corruptStage = buildStageWrites(meta, fixture.request());
        check(corruptStage.m_eStatus == StageBuildStatus::kRecordCorrupt,
              "corrupt stage: fail closed");
        check(corruptStage.m_vWrites.empty(), "corrupt stage: 不返回写入");
        check(meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(fixture.m_strBlob))
                      .value_or("") == "{not json",
              "corrupt stage: 原始值不变");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testCountersAndGeneration() {
    const std::filesystem::path pathRoot = makeRoot("counters");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot), "node-1");
        meta.open();

        Fixture fixture = makeFixture(40);
        check(meta.putGeneric(MetaState::cfMeta(), ownership::stagingKey(fixture.m_strProject),
                              dumpJson({{"count", kStagingMaxCountPerProject},
                                        {"bytes", 0}})),
              "seed count limit");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "staging count limit", false);
        check(readStaging(meta, fixture).value("count", uint64_t{0}) ==
                  kStagingMaxCountPerProject,
              "staging count limit: 计数不推进");

        fixture = makeFixture(41);
        check(meta.putGeneric(MetaState::cfMeta(), ownership::stagingKey(fixture.m_strProject),
                              dumpJson({{"count", 0},
                                        {"bytes", kStagingMaxBytesPerProject - 1}})),
              "seed bytes limit");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "staging bytes limit", false);
        check(readStaging(meta, fixture).value("bytes", uint64_t{0}) ==
                  kStagingMaxBytesPerProject - 1,
              "staging bytes limit: 计数不推进");

        fixture = makeFixture(42);
        check(meta.putGeneric(MetaState::cfMeta(), ownership::stagingKey(fixture.m_strProject),
                              "{not json"),
              "seed corrupt counter");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "corrupt counter", false);

        fixture = makeFixture(43);
        check(meta.putGeneric(MetaState::cfMeta(), ownership::stagingKey(fixture.m_strProject),
                              dumpJson({{"count", kStagingMaxCountPerProject - 1},
                                        {"bytes", 0}})),
              "seed count boundary");
        const StageBuildResult boundary = buildStageWrites(meta, fixture.request());
        check(boundary.m_eStatus == StageBuildStatus::kReady, "count boundary: ready");
        check(meta.applyBatch(boundary.m_vWrites), "count boundary: apply");
        const Json jsBoundary = readStaging(meta, fixture);
        check(jsBoundary.value("count", uint64_t{0}) == kStagingMaxCountPerProject,
              "count boundary: 恰好到上限");
        check(jsBoundary.value("bytes", uint64_t{0}) == fixture.m_u64SizeBytes,
              "count boundary: bytes 递增");

        fixture = makeFixture(44);
        check(meta.putGeneric(MetaState::cfChunks(),
                              MetaState::keyChunkGeneration(fixture.m_strChunkId),
                              dumpJson({{"generation", 5}, {"last_index", 7}, {"max_gc", 3}})),
              "seed chunkgen");
        const StageBuildResult gen = buildStageWrites(meta, fixture.request());
        check(gen.m_eStatus == StageBuildStatus::kReady, "chunkgen: ready");
        check(gen.m_stage.m_block.m_u64Reservation == 6, "chunkgen: floor+1");
        check(meta.applyBatch(gen.m_vWrites), "chunkgen: apply");
        const Json jsGen = readGeneration(meta, fixture);
        check(jsGen.value("generation", uint64_t{0}) == 6, "chunkgen: generation 6");
        check(jsGen.value("last_index", uint64_t{0}) == 42, "chunkgen: last_index 42");
        check(jsGen.value("max_gc", uint64_t{0}) == 3, "chunkgen: max_gc 保留 3");

        fixture = makeFixture(45);
        check(meta.putGeneric(MetaState::cfChunks(),
                              MetaState::keyChunkGeneration(fixture.m_strChunkId),
                              dumpJson({{"generation", 1}, {"last_index", 42}})),
              "seed replay chunkgen");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "chunkgen index conflict", true, false);
        check(readGeneration(meta, fixture).value("last_index", uint64_t{0}) == 42,
              "chunkgen index conflict: 水位不变");

        fixture = makeFixture(46);
        check(meta.putGeneric(MetaState::cfChunks(),
                              MetaState::keyChunkGeneration(fixture.m_strChunkId),
                              dumpJson({{"generation",
                                         std::numeric_limits<uint64_t>::max()}})),
              "seed exhausted chunkgen");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "chunkgen exhausted", true, false);
        check(readGeneration(meta, fixture).value("generation", uint64_t{0}) ==
                  std::numeric_limits<uint64_t>::max(),
              "chunkgen exhausted: 水位不变");

        fixture = makeFixture(47);
        check(meta.putGeneric(MetaState::cfChunks(),
                              MetaState::keyChunkGeneration(fixture.m_strChunkId),
                              "{\"generation\":\"x\"}"),
              "seed corrupt chunkgen");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "chunkgen corrupt", true, false);
        check(meta.getGeneric(MetaState::cfChunks(),
                              MetaState::keyChunkGeneration(fixture.m_strChunkId))
                      .value_or("") == "{\"generation\":\"x\"}",
              "chunkgen corrupt: 原始值不变");

        fixture = makeFixture(48);
        check(meta.putGeneric(MetaState::cfMeta(), ownership::stagingKey(fixture.m_strProject),
                              dumpJson({{"count", 0},
                                        {"bytes", std::numeric_limits<uint64_t>::max()}})),
              "seed overflow bytes");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "staging bytes overflow", false);
        check(readStaging(meta, fixture).value("bytes", uint64_t{0}) ==
                  std::numeric_limits<uint64_t>::max(),
              "staging bytes overflow: 计数不推进");

        fixture = makeFixture(49);
        check(meta.putGeneric(MetaState::cfChunks(),
                              MetaState::keyChunkGeneration(fixture.m_strChunkId),
                              dumpJson({{"generation", 5}, {"max_gc", 10}})),
              "seed stale max_gc");
        checkNoStageAdvance(meta, fixture, buildStageWrites(meta, fixture.request()),
                            "stale reservation", true, false);
        check(readGeneration(meta, fixture).value("max_gc", uint64_t{0}) == 10,
              "stale reservation: 水位不变");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testReverseIndexEnabled() {
    const std::filesystem::path pathRoot = makeRoot("chunkref");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot), "node-1");
        meta.open();
        check(meta.setChunkRefIndexFlag(true, true), "chunkref: 启用标记");

        const Fixture fixture = makeFixture(60);
        const StageBuildResult ready = buildStageWrites(meta, fixture.request());
        check(ready.m_eStatus == StageBuildStatus::kReady, "chunkref: ready");
        check(ready.m_vWrites.size() == 5, "chunkref: 多一个反向索引写入");
        check(meta.applyBatch(ready.m_vWrites), "chunkref: apply");

        const Json jsRef = readJson(
            meta, MetaState::cfChunkRefs(),
            keyChunkRefObject(fixture.m_strChunkId, fixture.m_strBlob, 0), "chunkref");
        check(jsRef.value("owner_kind", std::string()) == kChunkRefOwnerObject,
              "chunkref: owner_kind o");
        check(jsRef.value("owner_id", std::string()) == fixture.m_strBlob,
              "chunkref: owner_id");
        check(jsRef.value("index", 1U) == 0, "chunkref: index 0");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testApplyFailureLeavesNoState() {
    const std::filesystem::path pathRoot = makeRoot("apply-failure");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot), "node-1");
        meta.open();

        const Fixture fixture = makeFixture(70);
        const StageBuildResult ready = buildStageWrites(meta, fixture.request());
        check(ready.m_eStatus == StageBuildStatus::kReady, "apply-failure: ready");
        meta.failNextBatchForTest();
        check(!meta.applyBatch(ready.m_vWrites), "apply-failure: 批次失败");
        checkNoStageAdvance(meta, fixture, StageBuildResult(), "apply-failure");

        const StageBuildResult retry = buildStageWrites(meta, fixture.request());
        check(retry.m_eStatus == StageBuildStatus::kReady, "apply-failure: 重试仍是新 stage");
        check(meta.applyBatch(retry.m_vWrites), "apply-failure: 重试 apply");
        check(readStaging(meta, fixture).value("count", uint64_t{0}) == 1,
              "apply-failure: 仅成功后计数");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

}  // namespace

int main() {
    testHappyPathAndReplay();
    testCollisionsAndGuards();
    testCountersAndGeneration();
    testReverseIndexEnabled();
    testApplyFailureLeavesNoState();
    if (g_nFailures != 0) {
        std::cerr << g_nFailures << "/" << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "engine_lineage_report_stage_unit: " << g_nChecks << " checks passed\n";
    return 0;
}
