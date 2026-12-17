/**
 * @file engine_lineage_report_blob_unit.cpp
 * @brief CV47 report Blob 运行时核心的有界集成单测。
 *
 * 使用真实 MetaState（临时 RocksDB）、真实 ChunkStore（临时数据目录）和真实 loopback
 * HTTP Server。覆盖 STAGE/精确代际本地写提交/PUBLISH/purge、placement pause/fence、
 * receipt/quota、Phase B 缺 fresh 证明时不写且不物理删除、成功交换与完成。
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "common/config.h"
#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "engine/chunkstore.h"
#include "engine/keycodec.h"
#include "engine/lineage_report_blob.h"
#include "engine/lineage_report_ownership.h"
#include "engine/lineage_report_retire.h"
#include "engine/metastate.h"
#include "engine/placement.h"
#include "http/router.h"
#include "http/server.h"

namespace {

using namespace sp;
using namespace sp::engine;
namespace blob = sp::engine::lineage_report_blob;
namespace retire = sp::engine::lineage_report_retire;
namespace ownership = sp::engine::lineage_report_ownership;
namespace rp = sp::engine::lineage_report_publish;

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

std::filesystem::path makeRoot(const std::string &strName) {
    return std::filesystem::path("/tmp/opencode") /
           ("sp-lineage-report-blob-" + strName + "-" +
            std::to_string(static_cast<long long>(::getpid())));
}

Config makeMetaConfig(const std::filesystem::path &pathRoot) {
    Config config;
    config.m_pathRoot = pathRoot;
    return config;
}

Config makeStoreConfig(const std::filesystem::path &pathRoot) {
    Config config;
    config.m_pathRoot = pathRoot;
    config.m_dMinFreeRatio = 0.0;
    return config;
}

struct Fixture {
    std::string m_strProject;
    std::string m_strQuery;
    std::string m_strBlob;
    std::string m_strBody;
    std::string m_strReportSha;
    std::string m_strChunkId;

    void finish() {
        m_strReportSha = sha256Hex(m_strBody);
        m_strChunkId = m_strReportSha;
    }

    ownership::StageIdentity identity(uint64_t u64Generation) const {
        ownership::StageIdentity identity;
        identity.m_strProjectId = m_strProject;
        identity.m_strQueryId = m_strQuery;
        identity.m_strBlobId = m_strBlob;
        identity.m_strReportSha256 = m_strReportSha;
        identity.m_u64SizeBytes = m_strBody.size();
        identity.m_u64Generation = u64Generation;
        return identity;
    }

    ownership::BlockHold block() const {
        ownership::BlockHold block;
        block.m_u32Index = 0;
        block.m_strChunkId = m_strChunkId;
        block.m_u64Length = m_strBody.size();
        block.m_u64Reservation = 0;
        block.m_vTargetReplicas = {"node-1"};
        return block;
    }
};

Fixture makeFixture(uint32_t u32Base) {
    Fixture fixture;
    fixture.m_strProject = hex32(u32Base);
    fixture.m_strQuery = hex32(u32Base + 1);
    fixture.m_strBlob = hex32(u32Base + 2);
    fixture.m_strBody = R"({"query_id":")" + fixture.m_strQuery + R"(","nodes":[],"edges":[]})";
    fixture.finish();
    return fixture;
}

blob::PlacementFence goodFence() {
    blob::PlacementFence fence;
    fence.m_u64Epoch = 1;
    fence.m_strState = "IDLE";
    fence.m_vFrozenTargets = {"node-1"};
    return fence;
}

blob::RequestAuthorization authorized(const std::string &strProject) {
    blob::RequestAuthorization auth;
    auth.m_strProjectId = strProject;
    auth.m_bCanWrite = true;
    return auth;
}

void seedGate(MetaState &meta) {
    check(meta.putGeneric(MetaState::cfMeta(), blob::kReportBlobGateFeatureKey,
                          dumpJson({{"enabled", true}})),
          "seed report_blob_gate");
}

blob::StageRequest stageRequest(const Fixture &fixture) {
    blob::StageRequest request;
    request.m_identity = fixture.identity(0);
    request.m_block = fixture.block();
    request.m_fence = goodFence();
    request.m_u64PgId = 1;
    request.m_u64ApplyIndex = 42;
    request.m_bReadProjectReports = true;
    request.m_strObservedAt = "2026-12-07T00:00:00Z";
    request.m_u64AsOfRegistrationSeq = 1234;
    request.m_auth = authorized(fixture.m_strProject);
    return request;
}

struct Flow {
    ownership::StageRecord m_stage;
    std::vector<MetaState::RawWrite> m_vWrites;
};

Flow stageAndWrite(MetaState &meta, ChunkStore &store, const Fixture &fixture) {
    Flow flow;
    const blob::StageOutcome staged = blob::stage(meta, stageRequest(fixture));
    check(staged.m_eStatus == blob::BlobStatus::kOk,
          "stage: ok: " + staged.m_strReason);
    check(staged.m_stage.m_block.m_u64Reservation > 0, "stage: reservation assigned");
    flow.m_stage = staged.m_stage;

    blob::ExactChunkWriteRequest writeRequest;
    writeRequest.m_strProjectId = fixture.m_strProject;
    writeRequest.m_strBlobId = fixture.m_strBlob;
    writeRequest.m_strChunkId = fixture.m_strChunkId;
    writeRequest.m_strLocalNodeId = "node-1";
    writeRequest.m_pData = fixture.m_strBody.data();
    writeRequest.m_u64Length = fixture.m_strBody.size();
    writeRequest.m_u64Reservation = staged.m_stage.m_block.m_u64Reservation;
    writeRequest.m_u64ApplyIndex = 42;
    writeRequest.m_i64NowMs = 1700000000000;
    writeRequest.m_strRequestId = "req-" + fixture.m_strBlob;
    writeRequest.m_bTestOnlyLocalUnreplicatedCommit = true;
    writeRequest.m_fence = goodFence();
    writeRequest.m_auth = authorized(fixture.m_strProject);
    const blob::ExactChunkWriteOutcome written =
        blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest);
    check(written.m_eStatus == blob::BlobStatus::kOk,
          "write: exact commit: " + written.m_strReason);
    check(!written.m_bFreshCreationProven,
          "write: normal writeChunk is not fresh proof");
    check(store.hasChunk(fixture.m_strChunkId), "write: physical file exists");
    check(store.readChunkTag(fixture.m_strChunkId).value_or(0) ==
              staged.m_stage.m_block.m_u64Reservation,
          "write: physical tag equals reservation");
    const std::optional<ChunkRecord> optChunk = meta.getChunk(fixture.m_strChunkId);
    check(optChunk.has_value(), "write: chunk record exists");
    if (optChunk.has_value()) {
        check(optChunk->m_u64Generation == staged.m_stage.m_block.m_u64Reservation,
              "write: chunk record generation exact reservation");
    }
    return flow;
}

blob::PublishRequest publishRequest(const Fixture &fixture, const ownership::StageRecord &stage) {
    blob::PublishRequest request;
    request.m_publish.m_identity = stage.m_identity;
    request.m_publish.m_fileEvidence.m_block = stage.m_block;
    request.m_publish.m_fileEvidence.m_vDurablyVerifiedReplicas = {"node-1"};
    request.m_publish.m_jsHeader =
        Json{{"query_id", fixture.m_strQuery}, {"nodes", Json::array()}};
    request.m_publish.m_strObservedAt = "2026-12-07T00:00:00Z";
    request.m_publish.m_u64ApplyIndex = 43;
    request.m_publish.m_bGateEnabled = true;
    request.m_publish.m_i64CreatedAtMs = 1700000000000;
    request.m_fence = goodFence();
    request.m_auth = authorized(fixture.m_strProject);
    return request;
}

void testStageWritePublishPurge() {
    const std::filesystem::path pathRoot = makeRoot("flow");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot / "meta"), "node-1");
        meta.open();
        seedGate(meta);
        ChunkStore store(makeStoreConfig(pathRoot / "data"));
        store.prepare();

        const Fixture fixture = makeFixture(10);
        const Flow flow = stageAndWrite(meta, store, fixture);

        // STAGE fence / generation counter.
        const std::optional<std::string> optFence = meta.getGeneric(
            MetaState::cfMeta(), blob::stageFenceKey(fixture.m_strBlob));
        check(optFence.has_value(), "stage: fence exists");
        const std::optional<std::string> optGen = meta.getGeneric(
            MetaState::cfMeta(), blob::stageGenerationKey(fixture.m_strProject));
        check(optGen.has_value(), "stage: generation counter exists");

        blob::PublishRequest publishReq = publishRequest(fixture, flow.m_stage);
        blob::PublishRequest movedPublish = publishReq;
        movedPublish.m_fence.m_u64Epoch = 2;
        const blob::PublishOutcome moved = blob::publish(meta, movedPublish);
        check(moved.m_eStatus == blob::BlobStatus::kPlacementFenceConflict,
              "publish: changed placement epoch refused");
        check(moved.m_vWrites.empty(), "publish: changed epoch no writes");

        const blob::PublishOutcome published = blob::publish(meta, publishReq);
        check(published.m_eStatus == blob::BlobStatus::kOk,
              "publish: ok: " + published.m_strReason);
        check(meta.getObject(fixture.m_strBlob).has_value(), "publish: object committed");
        check(meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob))
                  .has_value(),
              "publish: typed owner exists");
        check(!meta.getGeneric(MetaState::cfMeta(), blob::stageFenceKey(fixture.m_strBlob))
                   .has_value(),
              "publish: stage fence deleted same batch");
        const std::optional<Json> jsQuota = [&]() -> std::optional<Json> {
            const std::optional<std::string> opt = meta.getGeneric(
                MetaState::cfMeta(),
                "lineage/quota/" + encodeSegment(fixture.m_strProject));
            if (!opt.has_value()) {
                return std::nullopt;
            }
            return parseJsonStrict(*opt, "quota");
        }();
        check(jsQuota.has_value() && jsQuota->value("reports", uint64_t{0}) == 1,
              "publish: live receipt quota reports=1");

        blob::PurgeRequest purge;
        purge.m_strProjectId = fixture.m_strProject;
        purge.m_strQueryId = fixture.m_strQuery;
        purge.m_u64ExpectedRevision = 1;
        purge.m_strPurgedAt = "2026-12-07T00:00:01Z";
        purge.m_strReason = "test purge";
        purge.m_u64ApplyIndex = 44;
        purge.m_auth = authorized(fixture.m_strProject);
        const blob::PurgeOutcome purged = blob::purgeLogical(meta, purge);
        check(purged.m_eStatus == blob::BlobStatus::kOk,
              "purge: ok: " + purged.m_strReason);
        const std::optional<Json> jsQuotaAfter = [&]() -> std::optional<Json> {
            const std::optional<std::string> opt = meta.getGeneric(
                MetaState::cfMeta(),
                "lineage/quota/" + encodeSegment(fixture.m_strProject));
            if (!opt.has_value()) {
                return std::nullopt;
            }
            return parseJsonStrict(*opt, "quota");
        }();
        check(jsQuotaAfter.has_value() &&
                  jsQuotaAfter->value("reports", uint64_t{0}) == 0,
              "purge: quota reports decremented");
        check(store.hasChunk(fixture.m_strChunkId), "purge: no physical delete");
        const std::optional<std::string> optOwnerRaw =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob));
        check(optOwnerRaw.has_value(), "purge: owner remains");
        if (optOwnerRaw.has_value()) {
            const Json jsOwner = parseJsonStrict(*optOwnerRaw, "owner");
            check(jsOwner.value("state", std::string()) == ownership::kOwnerStatePurged,
                  "purge: owner PURGED");
            check(jsOwner.value("gc_eligible", false), "purge: owner gc_eligible");
        }

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testPlacementPauseAndFence() {
    const std::filesystem::path pathRoot = makeRoot("placement");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot / "meta"), "node-1");
        meta.open();
        seedGate(meta);
        ChunkStore store(makeStoreConfig(pathRoot / "data"));
        store.prepare();
        const Fixture fixture = makeFixture(20);

        blob::StageRequest paused = stageRequest(fixture);
        paused.m_fence.m_strState = "PLANNING";
        const blob::StageOutcome pausedOutcome = blob::stage(meta, paused);
        check(pausedOutcome.m_eStatus == blob::BlobStatus::kPlacementPaused,
              "placement: PLANNING stage refused");
        check(pausedOutcome.m_vWrites.empty(), "placement: paused stage no writes");

        blob::StageRequest targetMismatch = stageRequest(fixture);
        targetMismatch.m_fence.m_vFrozenTargets = {"node-2"};
        const blob::StageOutcome targetMismatchOutcome =
            blob::stage(meta, targetMismatch);
        check(targetMismatchOutcome.m_eStatus == blob::BlobStatus::kInvalidRequest,
              "placement: stage targets must equal fence targets");
        check(targetMismatchOutcome.m_vWrites.empty(),
              "placement: target mismatch no writes");

        const Flow flow = stageAndWrite(meta, store, fixture);
        blob::ExactChunkWriteRequest writeRequest;
        writeRequest.m_strProjectId = fixture.m_strProject;
        writeRequest.m_strBlobId = fixture.m_strBlob;
        writeRequest.m_strChunkId = fixture.m_strChunkId;
        writeRequest.m_strLocalNodeId = "node-1";
        writeRequest.m_pData = fixture.m_strBody.data();
        writeRequest.m_u64Length = fixture.m_strBody.size();
        writeRequest.m_u64Reservation = flow.m_stage.m_block.m_u64Reservation;
        writeRequest.m_u64ApplyIndex = 42;
        writeRequest.m_i64NowMs = 1700000000000;
        writeRequest.m_strRequestId = "req-paused";
        writeRequest.m_bTestOnlyLocalUnreplicatedCommit = true;
        writeRequest.m_fence = goodFence();
        writeRequest.m_auth = authorized(fixture.m_strProject);
        writeRequest.m_fence.m_strState = "RUNNING";
        const blob::ExactChunkWriteOutcome running =
            blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest);
        check(running.m_eStatus == blob::BlobStatus::kPlacementPaused,
              "placement: RUNNING write refused");

        writeRequest.m_fence = goodFence();
        writeRequest.m_fence.m_u64Epoch = 2;
        const blob::ExactChunkWriteOutcome moved =
            blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest);
        check(moved.m_eStatus == blob::BlobStatus::kPlacementFenceConflict,
              "placement: epoch change refused");

        // 原 fence 下的本地提交仍然成功。
        writeRequest.m_fence = goodFence();
        const blob::ExactChunkWriteOutcome ok =
            blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest);
        check(ok.m_eStatus == blob::BlobStatus::kReplayExisting,
              "placement: frozen fence replay ok");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testRetryDiscoveryAcrossRestart() {
    const std::filesystem::path pathRoot = makeRoot("retry");
    std::filesystem::remove_all(pathRoot);
    const std::filesystem::path metaRoot = pathRoot / "meta";
    const std::filesystem::path dataRoot = pathRoot / "data";

    const std::string strDerivedA =
        blob::deriveBlobId(hex32(700), hex32(701), hex32(702) + hex32(703));
    const std::string strDerivedB =
        blob::deriveBlobId(hex32(700), hex32(701), hex32(702) + hex32(703));
    check(strDerivedA.size() == 32, "retry: derived blob is 32hex");
    check(strDerivedA == strDerivedB, "retry: derived blob is deterministic");
    check(blob::deriveBlobId(hex32(704), hex32(701),
                             hex32(702) + hex32(703)) != strDerivedA,
          "retry: derived blob is domain separated by project");

    const Fixture fixture = makeFixture(60);
    ownership::StageRecord originalStage;
    {
        MetaState meta(makeMetaConfig(metaRoot), "node-1");
        meta.open();
        seedGate(meta);
        ChunkStore store(makeStoreConfig(dataRoot));
        store.prepare();
        const blob::StageOutcome first = blob::stage(meta, stageRequest(fixture));
        check(first.m_eStatus == blob::BlobStatus::kOk,
              "retry: first stage ok: " + first.m_strReason);
        originalStage = first.m_stage;
        blob::ExactChunkWriteRequest writeRequest;
        writeRequest.m_strProjectId = fixture.m_strProject;
        writeRequest.m_strBlobId = fixture.m_strBlob;
        writeRequest.m_strChunkId = fixture.m_strChunkId;
        writeRequest.m_strLocalNodeId = "node-1";
        writeRequest.m_pData = fixture.m_strBody.data();
        writeRequest.m_u64Length = fixture.m_strBody.size();
        writeRequest.m_u64Reservation = first.m_stage.m_block.m_u64Reservation;
        writeRequest.m_u64ApplyIndex = 42;
        writeRequest.m_i64NowMs = 1700000000000;
        writeRequest.m_strRequestId = "req-retry-first";
        writeRequest.m_bTestOnlyLocalUnreplicatedCommit = true;
        writeRequest.m_fence = goodFence();
        writeRequest.m_auth = authorized(fixture.m_strProject);
        check(blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest).m_eStatus ==
                  blob::BlobStatus::kOk,
              "retry: first exact write ok");
        meta.close();
    }
    {
        MetaState meta(makeMetaConfig(metaRoot), "node-1");
        meta.open();
        ChunkStore store(makeStoreConfig(dataRoot));
        store.prepare();

        // 不同随机 blob_id、无可见 v2 报告：必须由 point index 发现并恢复原 stage。
        Fixture retryFixture = fixture;
        retryFixture.m_strBlob = hex32(600);
        const blob::StageOutcome resumed =
            blob::stage(meta, stageRequest(retryFixture));
        check(resumed.m_eStatus == blob::BlobStatus::kReplayExisting,
              "retry: different blob resumes existing stage: " + resumed.m_strReason);
        check(resumed.m_stage.m_identity.m_strBlobId == fixture.m_strBlob,
              "retry: original blob id wins");
        check(resumed.m_stage.m_identity.m_u64Generation ==
                  originalStage.m_identity.m_u64Generation,
              "retry: original stage generation wins");
        check(!meta.getGeneric(MetaState::cfMeta(),
                               ownership::stageKey(retryFixture.m_strBlob))
                   .has_value(),
              "retry: no second stage for new blob");
        const std::optional<std::string> optIndex = meta.getGeneric(
            MetaState::cfMeta(),
            blob::stageIndexKey(fixture.m_strProject, fixture.m_strQuery));
        check(optIndex.has_value(), "retry: point index exists");
        const std::optional<std::string> optCounter = meta.getGeneric(
            MetaState::cfMeta(), blob::stageGenerationKey(fixture.m_strProject));
        check(optCounter.has_value(), "retry: generation counter exists");
        if (optCounter.has_value()) {
            const Json jsCounter = parseJsonStrict(*optCounter, "counter");
            check(jsCounter.value("generation", uint64_t{0}) ==
                      originalStage.m_identity.m_u64Generation,
                  "retry: no new stage generation allocated");
        }

        // 恢复后仍按持久 reservation 重放，不合成新的 freshness。
        blob::ExactChunkWriteRequest writeRequest;
        writeRequest.m_strProjectId = fixture.m_strProject;
        writeRequest.m_strBlobId = fixture.m_strBlob;
        writeRequest.m_strChunkId = fixture.m_strChunkId;
        writeRequest.m_strLocalNodeId = "node-1";
        writeRequest.m_pData = fixture.m_strBody.data();
        writeRequest.m_u64Length = fixture.m_strBody.size();
        writeRequest.m_u64Reservation = originalStage.m_block.m_u64Reservation;
        writeRequest.m_u64ApplyIndex = 42;
        writeRequest.m_i64NowMs = 1700000000000;
        writeRequest.m_strRequestId = "req-retry-replay";
        writeRequest.m_bTestOnlyLocalUnreplicatedCommit = true;
        writeRequest.m_fence = goodFence();
        writeRequest.m_auth = authorized(fixture.m_strProject);
        const blob::ExactChunkWriteOutcome replay =
            blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest);
        check(replay.m_eStatus == blob::BlobStatus::kReplayExisting,
              "retry: write replays persisted reservation");
        check(!replay.m_bFreshCreationProven,
              "retry: replay never becomes fresh proof");

        // 同 query 不同摘要：安全保留旧 stage，不覆盖。
        Fixture conflictFixture = fixture;
        conflictFixture.m_strBlob = hex32(601);
        blob::StageRequest conflictRequest = stageRequest(conflictFixture);
        conflictRequest.m_identity.m_strReportSha256 = std::string(64, 'a');
        const blob::StageOutcome conflict = blob::stage(meta, conflictRequest);
        check(conflict.m_eStatus == blob::BlobStatus::kStageConflict,
              "retry: same query different digest refused");
        check(conflict.m_vWrites.empty(), "retry: digest conflict no writes");
        check(meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(fixture.m_strBlob))
                  .has_value(),
              "retry: old stage retained on digest conflict");

        // placement epoch 改变：安全保留旧 stage。
        Fixture movedFixture = fixture;
        movedFixture.m_strBlob = hex32(602);
        blob::StageRequest movedRequest = stageRequest(movedFixture);
        movedRequest.m_fence.m_u64Epoch = 2;
        const blob::StageOutcome moved = blob::stage(meta, movedRequest);
        check(moved.m_eStatus == blob::BlobStatus::kPlacementFenceConflict,
              "retry: changed placement epoch refused");
        check(moved.m_vWrites.empty(), "retry: placement conflict no writes");

        // 墓碑先于 index/新建。
        const Fixture tombFixture = makeFixture(61);
        check(blob::stage(meta, stageRequest(tombFixture)).m_eStatus ==
                  blob::BlobStatus::kOk,
              "retry: tombstone fixture stage ok");
        check(meta.putGeneric(
                  MetaState::cfMeta(),
                  "lineage/query/" + encodeSegment(tombFixture.m_strProject) + "/" +
                      tombFixture.m_strQuery,
                  dumpJson({{"schema_version", 1},
                            {"query_id", tombFixture.m_strQuery},
                            {"revision", 2},
                            {"purged", true}})),
              "retry: seed tombstone");
        Fixture tombRetry = tombFixture;
        tombRetry.m_strBlob = hex32(610);
        const blob::StageOutcome tomb = blob::stage(meta, stageRequest(tombRetry));
        check(tomb.m_eStatus == blob::BlobStatus::kAlreadyPurged,
              "retry: tombstone wins over new blob");
        check(tomb.m_vWrites.empty(), "retry: tombstone no writes");

        // 幂等回执：先落 stage + receipt，再跨重启用不同 blob 重试。
        const Fixture idemFixture = makeFixture(62);
        blob::StageRequest idemRequest = stageRequest(idemFixture);
        idemRequest.m_idempotency.m_strTenant = "lineage";
        idemRequest.m_idempotency.m_strKey = "stage-idem-62";
        idemRequest.m_idempotency.m_strFingerprint = std::string(64, 'b');
        const blob::StageOutcome idemFirst = blob::stage(meta, idemRequest);
        check(idemFirst.m_eStatus == blob::BlobStatus::kOk,
              "retry: idempotent stage first ok: " + idemFirst.m_strReason);
        meta.close();
    }
    {
        MetaState meta(makeMetaConfig(metaRoot), "node-1");
        meta.open();
        const Fixture idemFixture = makeFixture(62);
        Fixture idemRetry = idemFixture;
        idemRetry.m_strBlob = hex32(620);
        blob::StageRequest idemRequest = stageRequest(idemRetry);
        idemRequest.m_idempotency.m_strTenant = "lineage";
        idemRequest.m_idempotency.m_strKey = "stage-idem-62";
        idemRequest.m_idempotency.m_strFingerprint = std::string(64, 'b');
        const blob::StageOutcome replayed = blob::stage(meta, idemRequest);
        check(replayed.m_eStatus == blob::BlobStatus::kReplayExisting,
              "retry: idempotency receipt replayed after restart");
        check(replayed.m_jsResponse.value("blob_id", std::string()) ==
                  idemFixture.m_strBlob,
              "retry: idempotency response keeps original blob");
        check(replayed.m_vWrites.empty(), "retry: idempotency replay no writes");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

ownership::StageRecord stagedRecordForTest(MetaState &meta, const Fixture &fixture) {
    const std::optional<std::string> opt =
        meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(fixture.m_strBlob));
    if (!opt.has_value()) {
        return ownership::StageRecord();
    }
    std::string strReason;
    const std::optional<ownership::StageRecord> optStage =
        ownership::decodeStageRecord(*opt, &strReason);
    return optStage.value_or(ownership::StageRecord());
}

void testStageRetryBindingLookup() {
    const std::filesystem::path pathRoot = makeRoot("stage-binding");
    std::filesystem::remove_all(pathRoot);
    const std::filesystem::path metaRoot = pathRoot / "meta";
    const std::filesystem::path dataRoot = pathRoot / "data";
    const Fixture fixture = makeFixture(63);
    rp::PublishIdempotency idem;
    idem.m_strTenant = "lineage";
    idem.m_strKey = "stage-bind-63";
    idem.m_strFingerprint = std::string(64, 'c');
    {
        MetaState meta(makeMetaConfig(metaRoot), "node-1");
        meta.open();
        seedGate(meta);
        ChunkStore store(makeStoreConfig(dataRoot));
        store.prepare();
        blob::StageRequest request = stageRequest(fixture);
        request.m_idempotency = idem;
        const blob::StageOutcome staged = blob::stage(meta, request);
        check(staged.m_eStatus == blob::BlobStatus::kOk,
              "binding: stage ok: " + staged.m_strReason);
        const blob::StageRetryLookupOutcome lookup =
            blob::lookupStageRetry(meta, fixture.m_strProject, idem);
        check(lookup.m_eStatus == blob::StageRetryLookupStatus::kReady,
              "binding: lookup ready before restart");
        check(lookup.m_binding.m_strObservedAt == request.m_strObservedAt,
              "binding: frozen observed_at");
        check(lookup.m_binding.m_u64AsOfRegistrationSeq ==
                  request.m_u64AsOfRegistrationSeq,
              "binding: frozen as_of");
        check(blob::verifyFrozenReportMatch(lookup.m_binding, fixture.m_strBody),
              "binding: recomputed bytes match");
        meta.close();
    }
    {
        MetaState meta(makeMetaConfig(metaRoot), "node-1");
        meta.open();
        ChunkStore store(makeStoreConfig(dataRoot));
        store.prepare();
        const blob::StageRetryLookupOutcome lookup =
            blob::lookupStageRetry(meta, fixture.m_strProject, idem);
        check(lookup.m_eStatus == blob::StageRetryLookupStatus::kReady,
              "binding: lookup ready after restart");
        check(lookup.m_binding.m_strBlobId == fixture.m_strBlob,
              "binding: original blob");
        check(lookup.m_binding.m_strQueryId == fixture.m_strQuery,
              "binding: original query");
        std::string strReason;
        check(blob::verifyFrozenReportMatch(lookup.m_binding, fixture.m_strBody,
                                            &strReason),
              "binding: bytes verified");
        std::string strLonger = fixture.m_strBody + "x";
        check(!blob::verifyFrozenReportMatch(lookup.m_binding, strLonger, &strReason),
              "binding: longer recompute refused");
        check(strReason == "report_length_mismatch", "binding: length reason");
        std::string strChanged = fixture.m_strBody;
        strChanged[strChanged.size() - 2] =
            strChanged[strChanged.size() - 2] == '}' ? ']' : '}';
        if (strChanged == fixture.m_strBody) {
            strChanged[0] = '{';
        }
        check(!blob::verifyFrozenReportMatch(lookup.m_binding, strChanged, &strReason),
              "binding: changed digest refused");

        // 走完发布/清理后，lookup 先回 published receipt/tombstone，不重新 stage。
        const ownership::StageRecord stage = stagedRecordForTest(meta, fixture);
        blob::ExactChunkWriteRequest writeRequest;
        writeRequest.m_strProjectId = fixture.m_strProject;
        writeRequest.m_strBlobId = fixture.m_strBlob;
        writeRequest.m_strChunkId = fixture.m_strChunkId;
        writeRequest.m_strLocalNodeId = "node-1";
        writeRequest.m_pData = fixture.m_strBody.data();
        writeRequest.m_u64Length = fixture.m_strBody.size();
        writeRequest.m_u64Reservation = stage.m_block.m_u64Reservation;
        writeRequest.m_u64ApplyIndex = 42;
        writeRequest.m_i64NowMs = 1700000000000;
        writeRequest.m_strRequestId = "req-binding";
        writeRequest.m_bTestOnlyLocalUnreplicatedCommit = true;
        writeRequest.m_fence = goodFence();
        writeRequest.m_auth = authorized(fixture.m_strProject);
        check(blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest).m_eStatus ==
                  blob::BlobStatus::kOk,
              "binding: exact write ok");
        const blob::PublishOutcome published =
            blob::publish(meta, publishRequest(fixture, stage));
        check(published.m_eStatus == blob::BlobStatus::kOk,
              "binding: publish ok");
        const blob::StageRetryLookupOutcome publishedLookup =
            blob::lookupStageRetry(meta, fixture.m_strProject, idem);
        check(publishedLookup.m_eStatus ==
                  blob::StageRetryLookupStatus::kAlreadyReceived,
              "binding: lookup returns published receipt");
        blob::PurgeRequest purge;
        purge.m_strProjectId = fixture.m_strProject;
        purge.m_strQueryId = fixture.m_strQuery;
        purge.m_u64ExpectedRevision = 1;
        purge.m_strPurgedAt = "2026-12-07T00:00:01Z";
        purge.m_strReason = "binding purge";
        purge.m_u64ApplyIndex = 44;
        purge.m_auth = authorized(fixture.m_strProject);
        check(blob::purgeLogical(meta, purge).m_eStatus == blob::BlobStatus::kOk,
              "binding: purge ok");
        const blob::StageRetryLookupOutcome purgedLookup =
            blob::lookupStageRetry(meta, fixture.m_strProject, idem);
        check(purgedLookup.m_eStatus ==
                  blob::StageRetryLookupStatus::kAlreadyPurged,
              "binding: lookup returns tombstone");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}


uint64_t reportsForTest(MetaState &meta, const std::string &strProject) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(),
                                        "lineage/quota/" + encodeSegment(strProject));
    if (!optRaw.has_value()) {
        return 0;
    }
    try {
        return parseJsonStrict(*optRaw, "quota").value("reports", uint64_t{0});
    } catch (const std::exception &) {
        return 0;
    }
}

void testScopedKeyStageBinding() {
    const std::filesystem::path pathRoot = makeRoot("scoped-key-binding");
    std::filesystem::remove_all(pathRoot);
    MetaState meta(makeMetaConfig(pathRoot / "meta"), "node-1");
    meta.open();
    seedGate(meta);
    ChunkStore store(makeStoreConfig(pathRoot / "data"));
    store.prepare();

    // --- A) second key binds to an existing exact stage (no publish). ---
    const Fixture fixture = makeFixture(80);
    rp::PublishIdempotency idem1;
    idem1.m_strTenant = "lineage";
    idem1.m_strKey = "scoped-key-stage-1";
    idem1.m_strFingerprint = std::string(64, 'a');
    blob::StageRequest request1 = stageRequest(fixture);
    request1.m_idempotency = idem1;
    const uint64_t u64ReportsBefore = reportsForTest(meta, fixture.m_strProject);
    const blob::StageOutcome staged1 = blob::stage(meta, request1);
    check(staged1.m_eStatus == blob::BlobStatus::kOk,
          "scoped: stage1 ok: " + staged1.m_strReason);

    rp::PublishIdempotency idem2 = idem1;
    idem2.m_strKey = "scoped-key-stage-2";
    blob::StageRequest request2 = stageRequest(fixture);
    request2.m_idempotency = idem2;
    const blob::StageOutcome staged2 = blob::stage(meta, request2);
    check(staged2.m_eStatus == blob::BlobStatus::kReplayExisting,
          "scoped: second key replays existing stage");
    check(staged2.m_vWrites.size() == 1,
          "scoped: second key writes exactly one binding receipt");
    check(meta.getIdempotencyRecord(idem2.m_strTenant, idem2.m_strKey).has_value(),
          "scoped: second key receipt persisted");
    const blob::StageRetryLookupOutcome lookup2 =
        blob::lookupStageRetry(meta, fixture.m_strProject, idem2);
    check(lookup2.m_eStatus == blob::StageRetryLookupStatus::kReady,
          "scoped: second key lookup ready");
    check(lookup2.m_binding.m_strQueryId == fixture.m_strQuery &&
              lookup2.m_binding.m_strBlobId == fixture.m_strBlob,
          "scoped: second key recovers frozen query/blob");
    check(lookup2.m_binding.m_strObservedAt == request1.m_strObservedAt &&
              lookup2.m_binding.m_u64AsOfRegistrationSeq ==
                  request1.m_u64AsOfRegistrationSeq,
          "scoped: second key recovers frozen observed_at/as_of");
    check(reportsForTest(meta, fixture.m_strProject) == u64ReportsBefore,
          "scoped: no renewed quota on stage binding");
    const blob::StageOutcome staged2Again = blob::stage(meta, request2);
    check(staged2Again.m_eStatus == blob::BlobStatus::kReplayExisting &&
              staged2Again.m_vWrites.empty(),
          "scoped: second key retry is pure receipt replay");

    // --- B) second key binds to an already-published report (alias receipt). ---
    const Fixture fixturePub = makeFixture(90);
    rp::PublishIdempotency idemPub = idem1;
    idemPub.m_strKey = "scoped-key-pub-1";
    blob::StageRequest requestPub = stageRequest(fixturePub);
    requestPub.m_idempotency = idemPub;
    const blob::StageOutcome stagedPub = blob::stage(meta, requestPub);
    check(stagedPub.m_eStatus == blob::BlobStatus::kOk, "scoped: pub stage ok");
    blob::ExactChunkWriteRequest writeRequest;
    writeRequest.m_strProjectId = fixturePub.m_strProject;
    writeRequest.m_strBlobId = fixturePub.m_strBlob;
    writeRequest.m_strChunkId = fixturePub.m_strChunkId;
    writeRequest.m_strLocalNodeId = "node-1";
    writeRequest.m_pData = fixturePub.m_strBody.data();
    writeRequest.m_u64Length = fixturePub.m_strBody.size();
    writeRequest.m_u64Reservation = stagedPub.m_stage.m_block.m_u64Reservation;
    writeRequest.m_u64ApplyIndex = 43;
    writeRequest.m_i64NowMs = 1700000001000;
    writeRequest.m_strRequestId = "req-scoped-pub";
    writeRequest.m_bTestOnlyLocalUnreplicatedCommit = true;
    writeRequest.m_fence = goodFence();
    writeRequest.m_auth = authorized(fixturePub.m_strProject);
    check(blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest).m_eStatus ==
              blob::BlobStatus::kOk,
          "scoped: pub exact write");
    check(blob::publish(meta, publishRequest(fixturePub, stagedPub.m_stage)).m_eStatus ==
              blob::BlobStatus::kOk,
          "scoped: pub publish");
    const uint64_t u64PubReports = reportsForTest(meta, fixturePub.m_strProject);
    rp::PublishIdempotency idemPub2 = idemPub;
    idemPub2.m_strKey = "scoped-key-pub-2";
    blob::StageRequest requestPub2 = stageRequest(fixturePub);
    requestPub2.m_idempotency = idemPub2;
    const blob::StageOutcome stagedPub2 = blob::stage(meta, requestPub2);
    check(stagedPub2.m_eStatus == blob::BlobStatus::kAlreadyReceived,
          "scoped: published alias already_received");
    check(stagedPub2.m_vWrites.size() == 1,
          "scoped: published alias writes exactly one receipt");
    const blob::StageRetryLookupOutcome lookupPub2 =
        blob::lookupStageRetry(meta, fixturePub.m_strProject, idemPub2);
    check(lookupPub2.m_eStatus == blob::StageRetryLookupStatus::kAlreadyReceived,
          "scoped: published alias lookup already_received");
    check(reportsForTest(meta, fixturePub.m_strProject) == u64PubReports,
          "scoped: no renewed quota on published alias");
    check(!meta.getGeneric(MetaState::cfMeta(),
                           ownership::stageKey(fixturePub.m_strBlob))
               .has_value(),
          "scoped: published alias did not resurrect stage");

    // --- C) same key, concurrent different timestamps/query ids: one stage only. ---
    const Fixture fixtureA = makeFixture(100);
    rp::PublishIdempotency idemSame;
    idemSame.m_strTenant = "lineage";
    idemSame.m_strKey = "scoped-key-same";
    idemSame.m_strFingerprint = std::string(64, 'b');
    blob::StageRequest requestA = stageRequest(fixtureA);
    requestA.m_idempotency = idemSame;
    requestA.m_strObservedAt = "2026-12-07T00:00:10Z";
    check(blob::stage(meta, requestA).m_eStatus == blob::BlobStatus::kOk,
          "scoped: same-key first stage");
    Fixture fixtureB = fixtureA;
    fixtureB.m_strQuery = hex32(111);
    fixtureB.m_strBlob = hex32(112);
    fixtureB.m_strBody = R"({"query_id":")" + fixtureB.m_strQuery +
                         R"(","nodes":[],"edges":[{"changed":true}]})";
    fixtureB.finish();
    blob::StageRequest requestB = stageRequest(fixtureB);
    requestB.m_idempotency = idemSame;
    requestB.m_strObservedAt = "2026-12-07T00:00:11Z";
    const blob::StageOutcome stagedB = blob::stage(meta, requestB);
    check(stagedB.m_eStatus == blob::BlobStatus::kIdempotencyConflict,
          "scoped: same-key different identity cannot return second result");
    check(stagedB.m_vWrites.empty(), "scoped: same-key loser writes nothing");
    check(!meta.getGeneric(MetaState::cfMeta(),
                           ownership::stageKey(fixtureB.m_strBlob))
               .has_value(),
          "scoped: same-key loser did not open second stage");
    const blob::StageRetryLookupOutcome lookupSame =
        blob::lookupStageRetry(meta, fixtureA.m_strProject, idemSame);
    check(lookupSame.m_eStatus == blob::StageRetryLookupStatus::kReady &&
              lookupSame.m_binding.m_strQueryId == fixtureA.m_strQuery,
          "scoped: retry recovers committed original");
    // The original identity with the same key is a pure replay, not a new stage.
    blob::StageRequest requestAReplay = requestA;
    const blob::StageOutcome stagedAReplay = blob::stage(meta, requestAReplay);
    check(stagedAReplay.m_eStatus == blob::BlobStatus::kReplayExisting &&
              stagedAReplay.m_vWrites.empty(),
          "scoped: original identity retry replays receipt only");

    // --- D) same key, different fingerprint: deterministic conflict, no write. ---
    rp::PublishIdempotency idemBad = idemSame;
    idemBad.m_strFingerprint = std::string(64, 'c');
    blob::StageRequest requestBad = stageRequest(makeFixture(120));
    requestBad.m_idempotency = idemBad;
    const blob::StageOutcome stagedBad = blob::stage(meta, requestBad);
    check(stagedBad.m_eStatus == blob::BlobStatus::kIdempotencyConflict,
          "scoped: same key different fingerprint conflicts");
    check(stagedBad.m_vWrites.empty(), "scoped: conflict writes nothing");

    meta.close();
    std::filesystem::remove_all(pathRoot);
}

void testDefaultPlacementEpochZero() {
    const std::filesystem::path pathRoot = makeRoot("epoch-zero");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot / "meta"), "node-1");
        meta.open();
        seedGate(meta);
        check(meta.setChunkGcV2Flag(true), "epoch0: enable chunk_gc_v2");
        check(meta.putGeneric(
                  MetaState::cfMeta(), retire::kReportBlobRetireGateFeatureKey,
                  retire::encodeReportBlobRetireGateMarker(
                      1700000000000, std::string(32, 'a'), std::string(64, 'b'))),
              "epoch0: enable retire gate");
        ChunkStore store(makeStoreConfig(pathRoot / "data"));
        store.prepare();

        // 真实 seeded default placement：epoch 0、IDLE、节点集合来自 replicated placement
        // 记录；不是把 epoch 伪造成 1。
        const Json jsSeedPlacement = {{"epoch", 0},
                                      {"state", "IDLE"},
                                      {"nodes", std::vector<std::string>{"node-1"}}};
        check(meta.putGeneric("placement", "state/placement_v1",
                              dumpJson(jsSeedPlacement)),
              "epoch0: seed default placement");
        const std::optional<std::string> optPlacement =
            meta.getGeneric("placement", "state/placement_v1");
        check(optPlacement.has_value(), "epoch0: read placement state");
        Json jsPlacement = Json::object();
        if (optPlacement.has_value()) {
            jsPlacement = parseJsonStrict(*optPlacement, "placement state");
        }
        check(jsPlacement.value("epoch", uint64_t{1}) == 0,
              "epoch0: seeded epoch is unsigned 0");
        const uint64_t u64PlacementEpoch = jsPlacement.value("epoch", uint64_t{0});
        const std::string strPlacementState =
            jsPlacement.value("state", std::string("IDLE"));
        Placement placement;
        placement.setNodes(jsPlacement.value("nodes", std::vector<std::string>()));
        const Fixture fixture = makeFixture(64);
        const uint32_t u32PgId = placement.pgForObject(fixture.m_strBlob);
        const std::vector<std::string> vTargets =
            placement.replicasForObject(fixture.m_strBlob);
        check(!vTargets.empty(), "epoch0: placement targets exist");
        check(vTargets == std::vector<std::string>({"node-1"}),
              "epoch0: real placement target");

        blob::StageRequest stageRequestValue = stageRequest(fixture);
        stageRequestValue.m_fence.m_u64Epoch = u64PlacementEpoch;
        stageRequestValue.m_fence.m_strState = strPlacementState;
        stageRequestValue.m_fence.m_vFrozenTargets = vTargets;
        stageRequestValue.m_block.m_vTargetReplicas = vTargets;
        stageRequestValue.m_u64PgId = u32PgId;
        stageRequestValue.m_idempotency.m_strTenant = "lineage";
        stageRequestValue.m_idempotency.m_strKey = "epoch0-stage-64";
        stageRequestValue.m_idempotency.m_strFingerprint = std::string(64, 'e');
        const blob::StageOutcome staged = blob::stage(meta, stageRequestValue);
        check(staged.m_eStatus == blob::BlobStatus::kOk,
              "epoch0: stage ok: " + staged.m_strReason);
        const std::optional<std::string> optFence =
            meta.getGeneric(MetaState::cfMeta(), blob::stageFenceKey(fixture.m_strBlob));
        check(optFence.has_value(), "epoch0: fence persisted");
        if (optFence.has_value()) {
            const std::optional<blob::StageFenceRecord> optRecord =
                blob::decodeStageFenceRecord(*optFence);
            check(optRecord.has_value() && optRecord->m_u64PlacementEpoch == 0,
                  "epoch0: fence keeps unsigned epoch 0");
        }

        const blob::StageRetryLookupOutcome lookup = blob::lookupStageRetry(
            meta, fixture.m_strProject, stageRequestValue.m_idempotency);
        check(lookup.m_eStatus == blob::StageRetryLookupStatus::kReady,
              "epoch0: retry lookup ready");
        check(lookup.m_binding.m_u64PlacementEpoch == 0,
              "epoch0: lookup keeps unsigned epoch 0");

        blob::ExactChunkWriteRequest writeRequest;
        writeRequest.m_strProjectId = fixture.m_strProject;
        writeRequest.m_strBlobId = fixture.m_strBlob;
        writeRequest.m_strChunkId = fixture.m_strChunkId;
        writeRequest.m_strLocalNodeId = "node-1";
        writeRequest.m_pData = fixture.m_strBody.data();
        writeRequest.m_u64Length = fixture.m_strBody.size();
        writeRequest.m_u64Reservation = staged.m_stage.m_block.m_u64Reservation;
        writeRequest.m_u64ApplyIndex = 42;
        writeRequest.m_i64NowMs = 1700000000000;
        writeRequest.m_strRequestId = "req-epoch0";
        writeRequest.m_bTestOnlyLocalUnreplicatedCommit = true;
        writeRequest.m_fence = stageRequestValue.m_fence;
        writeRequest.m_auth = authorized(fixture.m_strProject);
        check(blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest).m_eStatus ==
                  blob::BlobStatus::kOk,
              "epoch0: exact write ok");

        blob::PublishRequest publish = publishRequest(fixture, staged.m_stage);
        publish.m_fence = stageRequestValue.m_fence;
        publish.m_publish.m_fileEvidence.m_vDurablyVerifiedReplicas = vTargets;
        const blob::PublishOutcome published = blob::publish(meta, publish);
        check(published.m_eStatus == blob::BlobStatus::kOk,
              "epoch0: publish ok: " + published.m_strReason);

        blob::PurgeRequest purge;
        purge.m_strProjectId = fixture.m_strProject;
        purge.m_strQueryId = fixture.m_strQuery;
        purge.m_u64ExpectedRevision = 1;
        purge.m_strPurgedAt = "2026-12-07T00:00:01Z";
        purge.m_strReason = "epoch0 purge";
        purge.m_u64ApplyIndex = 44;
        purge.m_auth = authorized(fixture.m_strProject);
        check(blob::purgeLogical(meta, purge).m_eStatus == blob::BlobStatus::kOk,
              "epoch0: purge ok");

        const std::optional<std::string> optOwner =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob));
        check(optOwner.has_value(), "epoch0: owner exists");
        retire::RetireRequest retireRequest;
        retireRequest.m_strProjectId = fixture.m_strProject;
        retireRequest.m_strQueryId = fixture.m_strQuery;
        retireRequest.m_strBlobId = fixture.m_strBlob;
        retireRequest.m_u64ApplyIndex = 45;
        retireRequest.m_i64NowMs = 1700000000000;
        retireRequest.m_strExpectedOwnerValue = optOwner.value_or(std::string());
        retireRequest.m_auth.m_strProjectId = fixture.m_strProject;
        retireRequest.m_auth.m_bCanWrite = true;
        retire::FreshReplicaProof proof;
        proof.m_strProjectId = fixture.m_strProject;
        proof.m_strQueryId = fixture.m_strQuery;
        proof.m_strBlobId = fixture.m_strBlob;
        proof.m_strReplica = "node-1";
        proof.m_strChunkId = fixture.m_strChunkId;
        proof.m_u64StageGeneration = staged.m_stage.m_identity.m_u64Generation;
        proof.m_u64Generation = staged.m_stage.m_block.m_u64Reservation;
        proof.m_u64Length = fixture.m_strBody.size();
        proof.m_bObservedUnderPhysicalLock = true;
        proof.m_bNoExistingFileOrTagBeforeCreate = true;
        proof.m_bFreshCreate = true;
        proof.m_bBytesVerified = true;
        const retire::FreshProofWriteOutcome proofPlan =
            retire::planFreshProofWrite(meta, proof);
        check(proofPlan.m_eStatus == retire::FreshProofWriteStatus::kReady,
              "epoch0: proof plan ready");
        check(meta.applyBatch({proofPlan.m_write}), "epoch0: proof persisted");
        const retire::RetireOutcome retired = retire::retire(meta, retireRequest);
        check(retired.m_eStatus == retire::RetireStatus::kOk,
              "epoch0: retire ok: " + retired.m_strReason);
        check(store.hasChunk(fixture.m_strChunkId),
              "epoch0: no physical delete");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testInsufficientStorageMapping() {
    const std::filesystem::path pathRoot = makeRoot("insufficient");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot / "meta"), "node-1");
        meta.open();
        seedGate(meta);
        Config storeConfig = makeStoreConfig(pathRoot / "data");
        storeConfig.m_dMinFreeRatio = 1.0;
        ChunkStore store(storeConfig);
        store.prepare();
        const Fixture fixture = makeFixture(25);
        const blob::StageOutcome staged = blob::stage(meta, stageRequest(fixture));
        check(staged.m_eStatus == blob::BlobStatus::kOk, "insufficient: stage ok");
        blob::ExactChunkWriteRequest writeRequest;
        writeRequest.m_strProjectId = fixture.m_strProject;
        writeRequest.m_strBlobId = fixture.m_strBlob;
        writeRequest.m_strChunkId = fixture.m_strChunkId;
        writeRequest.m_strLocalNodeId = "node-1";
        writeRequest.m_pData = fixture.m_strBody.data();
        writeRequest.m_u64Length = fixture.m_strBody.size();
        writeRequest.m_u64Reservation = staged.m_stage.m_block.m_u64Reservation;
        writeRequest.m_u64ApplyIndex = 42;
        writeRequest.m_i64NowMs = 1700000000000;
        writeRequest.m_strRequestId = "req-insufficient";
        writeRequest.m_bTestOnlyLocalUnreplicatedCommit = true;
        writeRequest.m_fence = goodFence();
        writeRequest.m_auth = authorized(fixture.m_strProject);
        const blob::ExactChunkWriteOutcome outcome =
            blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest);
        check(outcome.m_eStatus == blob::BlobStatus::kInsufficientStorage,
              "insufficient: maps to 507 status");
        check(!meta.getChunk(fixture.m_strChunkId).has_value(),
              "insufficient: no chunk record");
        check(!store.hasChunk(fixture.m_strChunkId),
              "insufficient: no physical file");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testRetireAmbiguousAndComplete() {
    const std::filesystem::path pathRoot = makeRoot("retire");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot / "meta"), "node-1");
        meta.open();
        seedGate(meta);
        check(meta.setChunkGcV2Flag(true), "retire: enable chunk_gc_v2");
        ChunkStore store(makeStoreConfig(pathRoot / "data"));
        store.prepare();

        const Fixture fixture = makeFixture(30);
        const Flow flow = stageAndWrite(meta, store, fixture);
        const blob::PublishOutcome published =
            blob::publish(meta, publishRequest(fixture, flow.m_stage));
        check(published.m_eStatus == blob::BlobStatus::kOk, "retire: publish ok");

        blob::PurgeRequest purge;
        purge.m_strProjectId = fixture.m_strProject;
        purge.m_strQueryId = fixture.m_strQuery;
        purge.m_u64ExpectedRevision = 1;
        purge.m_strPurgedAt = "2026-12-07T00:00:01Z";
        purge.m_strReason = "retire test";
        purge.m_u64ApplyIndex = 44;
        purge.m_auth = authorized(fixture.m_strProject);
        check(blob::purgeLogical(meta, purge).m_eStatus == blob::BlobStatus::kOk,
              "retire: purge ok");

        const std::optional<std::string> optOwnerRaw =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob));
        check(optOwnerRaw.has_value(), "retire: owner raw exists");

        retire::RetireRequest request;
        request.m_strProjectId = fixture.m_strProject;
        request.m_strQueryId = fixture.m_strQuery;
        request.m_strBlobId = fixture.m_strBlob;
        request.m_u64ApplyIndex = 45;
        request.m_i64NowMs = 1700000000000;
        request.m_strExpectedOwnerValue = optOwnerRaw.value_or(std::string());
        request.m_auth.m_strProjectId = fixture.m_strProject;
        request.m_auth.m_bCanWrite = true;

        // Phase B gate 尚未启用：预门禁拒绝且不写/不删除，保留 legacy 保护。
        const retire::RetireOutcome preGate = retire::retire(meta, request);
        check(preGate.m_eStatus == retire::RetireStatus::kNotEligible &&
                  preGate.m_strReason == "cv47_retire_gate_disabled",
              "retire: pre-gate rejection");
        check(preGate.m_vWrites.empty(), "retire: pre-gate no writes");
        check(store.hasChunk(fixture.m_strChunkId),
              "retire: pre-gate keeps physical file");

        // 真实 Phase B 前置 marker：schema/activation_id/fingerprint 全部合法。
        check(meta.putGeneric(
                  MetaState::cfMeta(), retire::kReportBlobRetireGateFeatureKey,
                  retire::encodeReportBlobRetireGateMarker(
                      1700000000000, std::string(32, 'a'), std::string(64, 'b'))),
              "retire: enable retire gate");

        // 不可读的权威 object 行：apply 内枚举必须 fail closed。
        const std::string strBadRefBlob = hex32(990);
        check(meta.putGeneric(MetaState::cfMeta(),
                              keyObjectChunk(strBadRefBlob, 0), "{not json"),
              "retire: seed unreadable authority row");
        const retire::RetireOutcome unreadable = retire::retire(meta, request);
        check(unreadable.m_eStatus == retire::RetireStatus::kAuthorityIncomplete,
              "retire: unreadable authority row refused");
        check(unreadable.m_vWrites.empty(), "retire: unreadable authority no writes");
        check(meta.applyBatch({MetaState::rawDelete(
                  MetaState::cfMeta(), keyObjectChunk(strBadRefBlob, 0))}),
              "retire: remove unreadable authority row");

        // 另一个对象 manifest 引用同一内容块：只排除本报告自己的精确位置。
        ObjectRecord otherObject;
        otherObject.m_strObjectId = hex32(991);
        otherObject.m_strTenant = fixture.m_strProject;
        otherObject.m_u64Size = fixture.m_strBody.size();
        otherObject.m_u32ChunkCount = 1;
        otherObject.m_u64Version = 1;
        otherObject.m_eState = ObjectState::kCommitted;
        otherObject.m_strSha256 = fixture.m_strChunkId;
        otherObject.m_vChunks.push_back(
            ChunkRef{0, fixture.m_strChunkId, fixture.m_strBody.size()});
        check(meta.putObject(otherObject), "retire: seed other object ref");
        const retire::RetireOutcome otherRef = retire::retire(meta, request);
        check(otherRef.m_eStatus == retire::RetireStatus::kChunkRefConflict,
              "retire: other object ref refused");
        check(otherRef.m_vWrites.empty(), "retire: other object ref no writes");
        check(meta.applyBatch({MetaState::rawDelete(
                  MetaState::cfMeta(), keyObject(otherObject.m_strObjectId))}),
              "retire: remove other object ref");

        // 权威扫描预算触顶：fail closed，不把“没扫完”当成“没有其它引用”。
        retire::RetireRequest tightBudget = request;
        tightBudget.m_u64AuthorityMaxEntries = 1;
        const retire::RetireOutcome budget = retire::retire(meta, tightBudget);
        check(budget.m_eStatus == retire::RetireStatus::kAuthorityIncomplete,
              "retire: authority budget exhaustion refused");
        check(budget.m_vWrites.empty(), "retire: authority budget no writes");

        // 缺 durable fresh 证明：不写、不物理删除。
        const retire::RetireOutcome ambiguous = retire::retire(meta, request);
        check(ambiguous.m_eStatus == retire::RetireStatus::kFreshProofMissing,
              "retire: missing fresh proof refused");
        check(ambiguous.m_vWrites.empty(), "retire: missing fresh proof no writes");
        check(store.hasChunk(fixture.m_strChunkId),
              "retire: missing fresh proof keeps physical file");
        check(meta.getChunk(fixture.m_strChunkId).has_value(),
              "retire: missing fresh proof keeps chunk record");
        check(meta.getObject(fixture.m_strBlob).has_value(),
              "retire: missing fresh proof keeps object");
        check(meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob))
                  .has_value(),
              "retire: missing fresh proof keeps owner");

        retire::FreshReplicaProof proof;
        proof.m_strProjectId = fixture.m_strProject;
        proof.m_strQueryId = fixture.m_strQuery;
        proof.m_strBlobId = fixture.m_strBlob;
        proof.m_strReplica = "node-1";
        proof.m_strChunkId = fixture.m_strChunkId;
        proof.m_u64StageGeneration = flow.m_stage.m_identity.m_u64Generation;
        proof.m_u64Generation = flow.m_stage.m_block.m_u64Reservation;
        proof.m_u64Length = fixture.m_strBody.size();
        proof.m_bObservedUnderPhysicalLock = true;
        proof.m_bNoExistingFileOrTagBeforeCreate = true;
        proof.m_bFreshCreate = true;
        proof.m_bBytesVerified = true;
        const retire::FreshProofWriteOutcome proofPlan =
            retire::planFreshProofWrite(meta, proof);
        check(proofPlan.m_eStatus == retire::FreshProofWriteStatus::kReady,
              "retire: proof write plan ready");
        check(meta.applyBatch({proofPlan.m_write}),
              "retire: persist durable fresh proof");
        const retire::FreshProofWriteOutcome proofSame =
            retire::planFreshProofWrite(meta, proof);
        check(proofSame.m_eStatus == retire::FreshProofWriteStatus::kExistingSame,
              "retire: proof retry is idempotent, not reconstructed");
        retire::FreshReplicaProof alteredProof = proof;
        alteredProof.m_bBytesVerified = false;
        const retire::FreshProofWriteOutcome proofConflict =
            retire::planFreshProofWrite(meta, alteredProof);
        check(proofConflict.m_eStatus == retire::FreshProofWriteStatus::kConflict,
              "retire: proof retry cannot overwrite with different value");
        const retire::RetireOutcome retired = retire::retire(meta, request);
        check(retired.m_eStatus == retire::RetireStatus::kOk,
              "retire: exchange ok: " + retired.m_strReason);
        check(store.hasChunk(fixture.m_strChunkId),
              "retire: exchange does not physically delete file");
        check(!meta.getChunk(fixture.m_strChunkId).has_value(),
              "retire: chunk record deleted");
        check(!meta.getObject(fixture.m_strBlob).has_value(),
              "retire: object record deleted");
        check(!meta.getGeneric(MetaState::cfMeta(),
                               retire::freshProofKey(fixture.m_strBlob,
                                                     proof.m_u64Generation, "node-1"))
                   .has_value(),
              "retire: fresh proof consumed/deleted in exchange");
        const std::string strRetireRaw =
            meta.getGeneric(MetaState::cfMeta(), retire::retireKey(fixture.m_strBlob))
                .value_or(std::string());
        check(!strRetireRaw.empty(), "retire: retire record exists");
        const std::optional<Json> jsRetireRetiring = [&]() -> std::optional<Json> {
            if (strRetireRaw.empty()) {
                return std::nullopt;
            }
            return parseJsonStrict(strRetireRaw, "retire record");
        }();
        check(jsRetireRetiring.has_value() &&
                  jsRetireRetiring->value("state", std::string()) ==
                      retire::kOwnerStateRetiring,
              "retire: retire record RETIRING");
        const std::string strOwnerRaw =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob))
                .value_or(std::string());
        const std::optional<Json> jsOwnerRetiring = [&]() -> std::optional<Json> {
            if (strOwnerRaw.empty()) {
                return std::nullopt;
            }
            return parseJsonStrict(strOwnerRaw, "owner");
        }();
        check(jsOwnerRetiring.has_value() &&
                  jsOwnerRetiring->value("state", std::string()) ==
                      retire::kOwnerStateRetiring,
              "retire: owner RETIRING");

        // Completion：完整值 CAS；pending 仍存在时同批原子删除并完成，不依赖 pending absent。
        retire::RetireCompletionRequest completion;
        completion.m_strProjectId = fixture.m_strProject;
        completion.m_strBlobId = fixture.m_strBlob;
        completion.m_strChunkId = fixture.m_strChunkId;
        completion.m_u64ChunkGeneration = flow.m_stage.m_block.m_u64Reservation;
        completion.m_u64OwnerGeneration = flow.m_stage.m_identity.m_u64Generation;
        completion.m_strExpectedRetireValue = strRetireRaw;
        completion.m_strExpectedOwnerValue = strOwnerRaw;
        retire::ReplicaRetireOutcome completionOutcome;
        completionOutcome.m_strReplica = "node-1";
        completionOutcome.m_u64Generation = flow.m_stage.m_block.m_u64Reservation;
        completionOutcome.m_eOutcome = ChunkRetireOutcome::kDeleted;
        completion.m_vReplicaOutcomes = {completionOutcome};

        retire::RetireCompletionRequest wrongCas = completion;
        wrongCas.m_strExpectedRetireValue = "{not the value}";
        const retire::RetireCompletionOutcome badCas =
            retire::completeRetire(meta, wrongCas);
        check(badCas.m_eStatus == retire::RetireStatus::kOwnerConflict,
              "retire: completion full-value CAS refuses stale value");
        check(badCas.m_vWrites.empty(), "retire: completion CAS no writes");

        const retire::RetireCompletionOutcome done =
            retire::completeRetire(meta, completion);
        check(done.m_eStatus == retire::RetireStatus::kOk,
              "retire: completion ok: " + done.m_strReason);
        check(!meta.getGeneric(MetaState::cfMeta(),
                               keyChunkGcPending(
                                   fixture.m_strChunkId,
                                   flow.m_stage.m_block.m_u64Reservation))
                   .has_value(),
              "retire: completion atomically removed exact pending");
        const std::optional<Json> jsRetireDone = [&]() -> std::optional<Json> {
            const std::optional<std::string> opt = meta.getGeneric(
                MetaState::cfMeta(), retire::retireKey(fixture.m_strBlob));
            if (!opt.has_value()) {
                return std::nullopt;
            }
            return parseJsonStrict(*opt, "retire record");
        }();
        check(jsRetireDone.has_value() &&
                  jsRetireDone->value("state", std::string()) ==
                      retire::kOwnerStateRetired,
              "retire: retire record RETIRED");
        check(store.hasChunk(fixture.m_strChunkId),
              "retire: completion remains physical-delete-free");

        // 第二个对象：pending 已被 generic 流程删除后仍可完成（不 stranding RETIRING）。
        const Fixture fixture2 = makeFixture(31);
        const Flow flow2 = stageAndWrite(meta, store, fixture2);
        check(blob::publish(meta, publishRequest(fixture2, flow2.m_stage)).m_eStatus ==
                  blob::BlobStatus::kOk,
              "retire: second publish ok");
        blob::PurgeRequest purge2 = purge;
        purge2.m_strProjectId = fixture2.m_strProject;
        purge2.m_strQueryId = fixture2.m_strQuery;
        purge2.m_strReason = "retire second";
        purge2.m_auth = authorized(fixture2.m_strProject);
        check(blob::purgeLogical(meta, purge2).m_eStatus == blob::BlobStatus::kOk,
              "retire: second purge ok");
        const std::optional<std::string> optOwner2 =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture2.m_strBlob));
        check(optOwner2.has_value(), "retire: second owner exists");
        retire::RetireRequest request2 = request;
        request2.m_strProjectId = fixture2.m_strProject;
        request2.m_strQueryId = fixture2.m_strQuery;
        request2.m_strBlobId = fixture2.m_strBlob;
        request2.m_strExpectedOwnerValue = optOwner2.value_or(std::string());
        request2.m_auth.m_strProjectId = fixture2.m_strProject;
        request2.m_auth.m_bCanWrite = true;
        retire::FreshReplicaProof proof2 = proof;
        proof2.m_strProjectId = fixture2.m_strProject;
        proof2.m_strQueryId = fixture2.m_strQuery;
        proof2.m_strBlobId = fixture2.m_strBlob;
        proof2.m_strChunkId = fixture2.m_strChunkId;
        proof2.m_u64StageGeneration = flow2.m_stage.m_identity.m_u64Generation;
        proof2.m_u64Generation = flow2.m_stage.m_block.m_u64Reservation;
        proof2.m_u64Length = fixture2.m_strBody.size();
        const retire::FreshProofWriteOutcome proof2Plan =
            retire::planFreshProofWrite(meta, proof2);
        check(proof2Plan.m_eStatus == retire::FreshProofWriteStatus::kReady,
              "retire: second proof plan ready");
        check(meta.applyBatch({proof2Plan.m_write}),
              "retire: second proof persisted");
        const retire::RetireOutcome retired2 = retire::retire(meta, request2);
        check(retired2.m_eStatus == retire::RetireStatus::kOk,
              "retire: second exchange ok");
        check(meta.deleteChunkGcPending(fixture2.m_strChunkId,
                                        flow2.m_stage.m_block.m_u64Reservation),
              "retire: simulate generic pending deletion");
        retire::RetireCompletionRequest completion2;
        completion2.m_strProjectId = fixture2.m_strProject;
        completion2.m_strBlobId = fixture2.m_strBlob;
        completion2.m_strChunkId = fixture2.m_strChunkId;
        completion2.m_u64ChunkGeneration = flow2.m_stage.m_block.m_u64Reservation;
        completion2.m_u64OwnerGeneration = flow2.m_stage.m_identity.m_u64Generation;
        completion2.m_strExpectedRetireValue =
            meta.getGeneric(MetaState::cfMeta(), retire::retireKey(fixture2.m_strBlob))
                .value_or(std::string());
        completion2.m_strExpectedOwnerValue =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture2.m_strBlob))
                .value_or(std::string());
        retire::ReplicaRetireOutcome outcome2;
        outcome2.m_strReplica = "node-1";
        outcome2.m_u64Generation = flow2.m_stage.m_block.m_u64Reservation;
        outcome2.m_eOutcome = ChunkRetireOutcome::kAlreadyAbsent;
        completion2.m_vReplicaOutcomes = {outcome2};
        const retire::RetireCompletionOutcome done2 =
            retire::completeRetire(meta, completion2);
        check(done2.m_eStatus == retire::RetireStatus::kOk,
              "retire: completion works after pending deletion: " + done2.m_strReason);

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

int pickFreePort() {
    const int hFd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (hFd < 0) {
        return -1;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(hFd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
        ::close(hFd);
        return -1;
    }
    socklen_t nLength = sizeof(address);
    if (::getsockname(hFd, reinterpret_cast<sockaddr *>(&address), &nLength) != 0) {
        ::close(hFd);
        return -1;
    }
    const int nPort = ntohs(address.sin_port);
    ::close(hFd);
    return nPort;
}

int connectTo(int nPort) {
    const int hFd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (hFd < 0) {
        return -1;
    }
    timeval timeout{};
    timeout.tv_sec = 5;
    ::setsockopt(hFd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<uint16_t>(nPort));
    if (::connect(hFd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
        ::close(hFd);
        return -1;
    }
    return hFd;
}

std::string readUntilClose(int hFd) {
    std::string strOut;
    char buffer[4096];
    while (true) {
        const ssize_t nRead = ::read(hFd, buffer, sizeof(buffer));
        if (nRead <= 0) {
            break;
        }
        strOut.append(buffer, static_cast<std::size_t>(nRead));
    }
    return strOut;
}

class ReportPipeline final : public RequestPipeline {
public:
    explicit ReportPipeline(std::function<Response(RequestContext &)> fnHandler)
        : m_fnHandler(std::move(fnHandler)) {}
    void authenticate(RequestContext &ctxRequest) override {
        ctxRequest.m_strProjectId = m_strProjectId;
        ctxRequest.m_bCanWrite = true;
    }
    void acquirePermit(RequestContext &) override {}
    void releasePermit(RequestContext &) override {}
    void handle(RequestContext &ctxRequest) override {
        ctxRequest.m_resResponse = m_fnHandler(ctxRequest);
    }
    void finish(const RequestContext &, double, int) override {}

    std::string m_strProjectId;

private:
    std::function<Response(RequestContext &)> m_fnHandler;
};

void testRealHttpPublish() {
    const std::filesystem::path pathRoot = makeRoot("http");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot / "meta"), "node-1");
        meta.open();
        seedGate(meta);
        ChunkStore store(makeStoreConfig(pathRoot / "data"));
        store.prepare();
        const Fixture fixture = makeFixture(40);
        const Flow flow = stageAndWrite(meta, store, fixture);
        const blob::PublishRequest publishReq = publishRequest(fixture, flow.m_stage);

        ReportPipeline pipeline([&](RequestContext &ctxRequest) {
            const Json jsBody = ctxRequest.parseBodyJson("publish");
            if (jsBody.value("query_id", std::string()) != fixture.m_strQuery) {
                return Response::json(400, {{"code", "bad_query"}});
            }
            blob::PublishRequest request = publishReq;
            request.m_auth.m_strProjectId = ctxRequest.m_strProjectId;
            request.m_auth.m_bCanWrite = ctxRequest.m_bCanWrite;
            const blob::PublishOutcome outcome = blob::publish(meta, request);
            if (outcome.m_eStatus != blob::BlobStatus::kOk) {
                return Response::json(409, {{"code", outcome.m_strReason}});
            }
            return Response::json(200, {{"query_id", fixture.m_strQuery},
                                        {"report_sha256", fixture.m_strReportSha}});
        });
        pipeline.m_strProjectId = fixture.m_strProject;

        Router router;
        Route route;
        route.m_strMethod = "POST";
        route.m_strPattern = "/v1/lineage/report/publish";
        route.m_strName = "POST /v1/lineage/report/publish";
        route.m_bRequireAuth = true;
        route.m_eAuthMode = AuthMode::kLegacyOrSession;
        route.m_eBodyMode = BodyMode::kBuffered;
        route.m_fnHandler = [](RequestContext &ctxRequest) {
            ctxRequest.m_resResponse = Response::json(500, {{"code", "unwired"}});
        };
        router.add(std::move(route));

        Config config = makeMetaConfig(pathRoot / "http");
        config.m_strListenAddress = "127.0.0.1";
        config.m_nConnectionLimit = 4;
        config.m_nMaxConnectionsPerIp = 4;
        config.m_nHeaderTimeoutSeconds = 5;
        config.m_nResponseTimeoutSeconds = 5;
        config.m_nIdleTimeoutSeconds = 10;
        config.m_nShutdownGraceSeconds = 1;
        config.m_nReceiveTimeoutSeconds = 30;
        int nPort = pickFreePort();
        check(nPort > 0, "http: free port");
        config.m_nPort = nPort;
        std::unique_ptr<Server> upServer;
        std::thread serverThread;
        bool bStarted = false;
        try {
            upServer = std::make_unique<Server>(config, router, pipeline);
            upServer->start();
            serverThread = std::thread([&] { upServer->run(); });
            bStarted = true;
        } catch (const std::exception &) {
            check(false, "http: server start");
        }
        if (bStarted) {
            const int hFd = connectTo(nPort);
            check(hFd >= 0, "http: connect");
            if (hFd >= 0) {
                const std::string strBody =
                    dumpJson({{"query_id", fixture.m_strQuery}});
                const std::string strRequest =
                    "POST /v1/lineage/report/publish HTTP/1.1\r\nHost: x\r\n"
                    "Content-Type: application/json\r\nConnection: close\r\n"
                    "Content-Length: " + std::to_string(strBody.size()) + "\r\n\r\n" +
                    strBody;
                check(::send(hFd, strRequest.data(), strRequest.size(), 0) ==
                          static_cast<ssize_t>(strRequest.size()),
                      "http: send request");
                const std::string strResponse = readUntilClose(hFd);
                check(strResponse.find("HTTP/1.1 200") != std::string::npos,
                      "http: real loopback publish 200");
                check(strResponse.find(fixture.m_strReportSha) != std::string::npos,
                      "http: response carries report sha");
                ::close(hFd);
            }
            upServer->stop();
            if (serverThread.joinable()) {
                serverThread.join();
            }
            check(meta.getObject(fixture.m_strBlob).has_value(),
                  "http: publish applied object");
        }
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

}  // namespace


void testPurgeScopedKeyReplay() {
    using namespace sp;
    using namespace sp::engine;
    namespace blob = sp::engine::lineage_report_blob;
    namespace rp = sp::engine::lineage_report_publish;
    const std::filesystem::path pathRoot = makeRoot("purge-scoped-replay");
    std::filesystem::remove_all(pathRoot);
    MetaState meta(makeMetaConfig(pathRoot / "meta"), "node-1");
    meta.open();
    seedGate(meta);
    ChunkStore store(makeStoreConfig(pathRoot / "data"));
    store.prepare();

    const Fixture fixture = makeFixture(130);
    const blob::StageOutcome staged = blob::stage(meta, stageRequest(fixture));
    check(staged.m_eStatus == blob::BlobStatus::kOk, "purge replay: stage");
    blob::ExactChunkWriteRequest writeRequest;
    writeRequest.m_strProjectId = fixture.m_strProject;
    writeRequest.m_strBlobId = fixture.m_strBlob;
    writeRequest.m_strChunkId = fixture.m_strChunkId;
    writeRequest.m_strLocalNodeId = "node-1";
    writeRequest.m_pData = fixture.m_strBody.data();
    writeRequest.m_u64Length = fixture.m_strBody.size();
    writeRequest.m_u64Reservation = staged.m_stage.m_block.m_u64Reservation;
    writeRequest.m_u64ApplyIndex = 50;
    writeRequest.m_i64NowMs = 1700000002000;
    writeRequest.m_strRequestId = "req-purge-replay";
    writeRequest.m_bTestOnlyLocalUnreplicatedCommit = true;
    writeRequest.m_fence = goodFence();
    writeRequest.m_auth = authorized(fixture.m_strProject);
    check(blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest).m_eStatus ==
              blob::BlobStatus::kOk,
          "purge replay: exact write");
    check(blob::publish(meta, publishRequest(fixture, staged.m_stage)).m_eStatus ==
              blob::BlobStatus::kOk,
          "purge replay: publish");

    rp::PublishIdempotency idem;
    idem.m_strTenant = "lineage";
    idem.m_strKey = "purge-scoped-1";
    idem.m_strFingerprint = std::string(64, 'f');
    blob::PurgeRequest purge;
    purge.m_strProjectId = fixture.m_strProject;
    purge.m_strQueryId = fixture.m_strQuery;
    purge.m_u64ExpectedRevision = 1;
    purge.m_strPurgedAt = "2026-12-07T00:00:03Z";
    purge.m_strReason = "purge replay";
    purge.m_u64ApplyIndex = 51;
    purge.m_idempotency = idem;
    purge.m_auth = authorized(fixture.m_strProject);
    const blob::PurgeOutcome first = blob::purgeLogical(meta, purge);
    check(first.m_eStatus == blob::BlobStatus::kOk, "purge replay: first ok");
    const auto quotaReports = [&]() {
        const auto optRaw = meta.getGeneric(
            MetaState::cfMeta(), "lineage/quota/" + encodeSegment(fixture.m_strProject));
        return optRaw.has_value()
                   ? parseJsonStrict(*optRaw, "quota").value("reports", uint64_t{0})
                   : uint64_t{0};
    };
    check(quotaReports() == 0, "purge replay: decremented once");
    const blob::PurgeOutcome replay = blob::purgeLogical(meta, purge);
    check(replay.m_eStatus == blob::BlobStatus::kOk,
          "purge replay: same scoped key returns 200");
    check(replay.m_vWrites.empty(), "purge replay: no second write");
    check(quotaReports() == 0, "purge replay: no second decrement");
    check(dumpJson(replay.m_jsTombstone) == dumpJson(first.m_jsTombstone),
          "purge replay: original tombstone returned");

    blob::PurgeRequest other = purge;
    other.m_idempotency.m_strKey = "purge-scoped-2";
    const blob::PurgeOutcome otherKey = blob::purgeLogical(meta, other);
    check(otherKey.m_eStatus == blob::BlobStatus::kAlreadyPurged,
          "purge replay: different key sees purged 410");
    check(otherKey.m_u64CurrentRevision == 2,
          "purge replay: purged revision exposed");

    blob::PurgeRequest missing = purge;
    missing.m_strQueryId = hex32(999);
    missing.m_idempotency.m_strKey = "purge-scoped-missing";
    const blob::PurgeOutcome missingReport = blob::purgeLogical(meta, missing);
    check(missingReport.m_eStatus == blob::BlobStatus::kNotFound,
          "purge replay: missing report 404 status");

    const Fixture conflictFixture = makeFixture(140);
    const blob::StageOutcome conflictStage =
        blob::stage(meta, stageRequest(conflictFixture));
    check(conflictStage.m_eStatus == blob::BlobStatus::kOk,
          "purge replay: conflict fixture stage");
    blob::ExactChunkWriteRequest conflictWrite = writeRequest;
    conflictWrite.m_strProjectId = conflictFixture.m_strProject;
    conflictWrite.m_strBlobId = conflictFixture.m_strBlob;
    conflictWrite.m_strChunkId = conflictFixture.m_strChunkId;
    conflictWrite.m_pData = conflictFixture.m_strBody.data();
    conflictWrite.m_u64Length = conflictFixture.m_strBody.size();
    conflictWrite.m_u64Reservation =
        conflictStage.m_stage.m_block.m_u64Reservation;
    conflictWrite.m_strRequestId = "req-purge-conflict";
    conflictWrite.m_auth = authorized(conflictFixture.m_strProject);
    check(blob::writeAndCommitLocalChunkForTest(meta, store, conflictWrite).m_eStatus ==
              blob::BlobStatus::kOk,
          "purge replay: conflict write");
    check(blob::publish(meta, publishRequest(conflictFixture, conflictStage.m_stage))
                  .m_eStatus == blob::BlobStatus::kOk,
          "purge replay: conflict publish");
    blob::PurgeRequest conflict = purge;
    conflict.m_strProjectId = conflictFixture.m_strProject;
    conflict.m_strQueryId = conflictFixture.m_strQuery;
    conflict.m_u64ExpectedRevision = 99;
    conflict.m_auth = authorized(conflictFixture.m_strProject);
    conflict.m_idempotency.m_strKey = "purge-scoped-3";
    const blob::PurgeOutcome revisionConflict = blob::purgeLogical(meta, conflict);
    check(revisionConflict.m_eStatus == blob::BlobStatus::kRevisionConflict,
          "purge replay: revision conflict status");
    check(revisionConflict.m_u64CurrentRevision == 1,
          "purge replay: revision conflict current revision");

    meta.close();
    std::filesystem::remove_all(pathRoot);
}

void testReadStorageFailurePropagates() {
    using namespace sp;
    using namespace sp::engine;
    namespace blob = sp::engine::lineage_report_blob;
    namespace rp = sp::engine::lineage_report_publish;
    const std::filesystem::path pathRoot = makeRoot("read-storage-failure");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeMetaConfig(pathRoot / "meta"), "node-1");
        meta.open();
        seedGate(meta);
        const Fixture fixture = makeFixture(210);

        // 1) STAGE: query read failure & gate read failure & generation/quota/staging read failures.
        blob::StageRequest stageReq = stageRequest(fixture);
        stageReq.m_idempotency.m_strTenant = "lineage_report_blob";
        stageReq.m_idempotency.m_strKey = "read-fail-stage-1";
        stageReq.m_idempotency.m_strFingerprint = std::string(64, 'a');

        meta.failNextReadForTest("lineage/query/");
        check(blob::planStage(meta, stageReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: stage report read -> kStorageFailure");

        meta.failNextReadForTest(blob::kReportBlobGateFeatureKey);
        check(blob::planStage(meta, stageReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: stage gate read -> kStorageFailure");

        meta.failNextReadForTest("lineage/report-blob/stage-gen/");
        check(blob::planStage(meta, stageReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: stage generation read -> kStorageFailure");

        meta.failNextReadForTest("lineage/quota/");
        check(blob::planStage(meta, stageReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: stage quota read -> kStorageFailure");

        meta.failNextReadForTest("lineage/report-blob/staging/");
        check(blob::planStage(meta, stageReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: stage staging counter read -> kStorageFailure");

        meta.failNextReadForTest("chunk-generation/");
        check(blob::planStage(meta, stageReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: stage chunk generation read -> kStorageFailure");

        const blob::StageOutcome staged = blob::stage(meta, stageReq);
        check(staged.m_eStatus == blob::BlobStatus::kOk,
              "read-fail: stage recovers once readable: " + staged.m_strReason);

        meta.failNextReadForTest("lineage/report-blob/fence/");
        const blob::StageRetryLookupOutcome retryFail =
            blob::lookupStageRetry(meta, fixture.m_strProject, stageReq.m_idempotency);
        check(retryFail.m_eStatus == blob::StageRetryLookupStatus::kStorageFailure,
              "read-fail: lookupStageRetry fence read -> kStorageFailure");

        // 2) CHUNK-COMMIT: stage & fence read failures -> kStorageFailure.
        blob::ChunkCommitRequest ccReq;
        ccReq.m_strProjectId = fixture.m_strProject;
        ccReq.m_strBlobId = fixture.m_strBlob;
        ccReq.m_strChunkId = fixture.m_strChunkId;
        ccReq.m_u64Length = fixture.m_strBody.size();
        ccReq.m_u64Reservation = staged.m_stage.m_block.m_u64Reservation;
        ccReq.m_u64PgId = 1;
        ccReq.m_i64CreatedAtMs = 1700000000000;
        ccReq.m_vDurableReplicas = {"node-1"};
        blob::ReplicaProof proof;
        proof.m_strNodeId = "node-1";
        proof.m_strChunkId = fixture.m_strChunkId;
        proof.m_u64Generation = ccReq.m_u64Reservation;
        proof.m_u64Length = ccReq.m_u64Length;
        proof.m_bDurable = true;
        proof.m_bBytesVerified = true;
        ccReq.m_vReplicaProofs = {proof};
        ccReq.m_fence = goodFence();
        ccReq.m_auth = authorized(fixture.m_strProject);

        meta.failNextReadForTest("lineage/report-blob/stage/");
        check(blob::planChunkCommit(meta, ccReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: chunk-commit stage read -> kStorageFailure");

        meta.failNextReadForTest("lineage/report-blob/fence/");
        check(blob::planChunkCommit(meta, ccReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: chunk-commit fence read -> kStorageFailure");

        // Complete chunk commit via exact writer so publish can run cleanly.
        ChunkStore store(makeStoreConfig(pathRoot / "data"));
        store.prepare();
        blob::ExactChunkWriteRequest writeRequest;
        writeRequest.m_strProjectId = fixture.m_strProject;
        writeRequest.m_strBlobId = fixture.m_strBlob;
        writeRequest.m_strChunkId = fixture.m_strChunkId;
        writeRequest.m_strLocalNodeId = "node-1";
        writeRequest.m_pData = fixture.m_strBody.data();
        writeRequest.m_u64Length = fixture.m_strBody.size();
        writeRequest.m_u64Reservation = staged.m_stage.m_block.m_u64Reservation;
        writeRequest.m_u64ApplyIndex = 42;
        writeRequest.m_i64NowMs = 1700000000000;
        writeRequest.m_strRequestId = "req-read-fail-write";
        writeRequest.m_bTestOnlyLocalUnreplicatedCommit = true;
        writeRequest.m_fence = goodFence();
        writeRequest.m_auth = authorized(fixture.m_strProject);
        check(blob::writeAndCommitLocalChunkForTest(meta, store, writeRequest).m_eStatus ==
                  blob::BlobStatus::kOk,
              "read-fail: exact write ok");

        // 3) PUBLISH: fence, gate, staging counter, quota read failures -> kStorageFailure.
        const blob::PublishRequest pubReq = publishRequest(fixture, staged.m_stage);
        meta.failNextReadForTest("lineage/report-blob/fence/");
        check(blob::planPublish(meta, pubReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: publish fence read -> kStorageFailure");

        meta.failNextReadForTest(blob::kReportBlobGateFeatureKey);
        check(blob::planPublish(meta, pubReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: publish gate read -> kStorageFailure");

        meta.failNextReadForTest("lineage/report-blob/staging/");
        check(blob::planPublish(meta, pubReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: publish staging read -> kStorageFailure");

        meta.failNextReadForTest("lineage/quota/");
        check(blob::planPublish(meta, pubReq).m_eStatus == blob::BlobStatus::kStorageFailure,
              "read-fail: publish quota read -> kStorageFailure");

        check(blob::publish(meta, pubReq).m_eStatus == blob::BlobStatus::kOk,
              "read-fail: publish recovers once readable");

        // 4) PURGE: gate, idempotency, query, quota, owner read failures -> kStorageFailure.
        blob::PurgeRequest purgeReq;
        purgeReq.m_strProjectId = fixture.m_strProject;
        purgeReq.m_strQueryId = fixture.m_strQuery;
        purgeReq.m_u64ExpectedRevision = 1;
        purgeReq.m_strPurgedAt = "2026-12-14T00:00:00Z";
        purgeReq.m_strReason = "read fail test";
        purgeReq.m_u64ApplyIndex = 44;
        purgeReq.m_idempotency.m_strTenant = "lineage_report_blob";
        purgeReq.m_idempotency.m_strKey = "read-fail-purge-1";
        purgeReq.m_idempotency.m_strFingerprint = std::string(64, 'b');
        purgeReq.m_auth = authorized(fixture.m_strProject);

        meta.failNextReadForTest(blob::kReportBlobGateFeatureKey);
        check(blob::planPurgeLogical(meta, purgeReq).m_eStatus ==
                  blob::BlobStatus::kStorageFailure,
              "read-fail: purge gate read -> kStorageFailure");

        meta.failNextReadForTest("idem/");
        check(blob::planPurgeLogical(meta, purgeReq).m_eStatus ==
                  blob::BlobStatus::kStorageFailure,
              "read-fail: purge idempotency read -> kStorageFailure");

        meta.failNextReadForTest("lineage/query/");
        check(blob::planPurgeLogical(meta, purgeReq).m_eStatus ==
                  blob::BlobStatus::kStorageFailure,
              "read-fail: purge query read -> kStorageFailure");

        meta.failNextReadForTest("lineage/quota/");
        check(blob::planPurgeLogical(meta, purgeReq).m_eStatus ==
                  blob::BlobStatus::kStorageFailure,
              "read-fail: purge quota read -> kStorageFailure");

        meta.failNextReadForTest("lineage/report-blob/owner/");
        check(blob::planPurgeLogical(meta, purgeReq).m_eStatus ==
                  blob::BlobStatus::kStorageFailure,
              "read-fail: purge owner read -> kStorageFailure");

        check(blob::purgeLogical(meta, purgeReq).m_eStatus == blob::BlobStatus::kOk,
              "read-fail: purge recovers once readable");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

int main() {
    testStageWritePublishPurge();
    testReadStorageFailurePropagates();
    testPlacementPauseAndFence();
    testRetryDiscoveryAcrossRestart();
    testStageRetryBindingLookup();
    testScopedKeyStageBinding();
    testPurgeScopedKeyReplay();
    testDefaultPlacementEpochZero();
    testInsufficientStorageMapping();
    testRetireAmbiguousAndComplete();
    testRealHttpPublish();
    if (g_nFailures != 0) {
        std::cerr << g_nFailures << "/" << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "engine_lineage_report_blob_unit: " << g_nChecks << " checks passed\n";
    return 0;
}
