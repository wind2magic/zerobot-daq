/**
 * @file lineage_report_adoption_retire_wiring_unit.cpp
 * @brief Focused scratch test for CV47 bounded legacy adoption + PURGED candidate scan.
 */

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include <unistd.h>

#include "common/config.h"
#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/keycodec.h"
#include "engine/lineage_report_adoption.h"
#include "engine/lineage_report_blob.h"
#include "engine/lineage_report_ownership.h"
#include "engine/lineage_report_retire.h"
#include "engine/metastate.h"

namespace {

using namespace sp;
using namespace sp::engine;
namespace ownership = sp::engine::lineage_report_ownership;
namespace blob = sp::engine::lineage_report_blob;
namespace adoption = sp::engine::lineage_report_adoption;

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

std::filesystem::path makeRoot(const std::string &strName) {
    return std::filesystem::path("/tmp/opencode") /
           ("sp-cv47-adopt-" + strName + "-" +
            std::to_string(static_cast<long long>(::getpid())));
}

Config makeConfig(const std::filesystem::path &pathRoot) {
    Config config;
    config.m_pathRoot = pathRoot;
    return config;
}

std::string reportKey(const std::string &strProject, const std::string &strQuery) {
    return "lineage/query/" + encodeSegment(strProject) + "/" + strQuery;
}

struct Fixture {
    std::string m_strProject = hex32(10);
    std::string m_strQuery = hex32(11);
    std::string m_strBlob = hex32(12);
    std::string m_strSha = hex64(13);
    uint64_t m_u64Size = 64;
};

void seedReport(MetaState &meta, const Fixture &fixture, bool bWriteObject = true) {
    check(meta.putGeneric(
              MetaState::cfMeta(), reportKey(fixture.m_strProject, fixture.m_strQuery),
              dumpJson({{"schema_version", 2},
                        {"query_id", fixture.m_strQuery},
                        {"revision", 1},
                        {"report_blob_id", fixture.m_strBlob},
                        {"report_sha256", fixture.m_strSha},
                        {"purged", false}})),
          "seed report");
    if (!bWriteObject) {
        return;
    }
    ObjectRecord object;
    object.m_strObjectId = fixture.m_strBlob;
    object.m_strTenant = fixture.m_strProject;
    object.m_u64Size = fixture.m_u64Size;
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_eState = ObjectState::kCommitted;
    object.m_strSha256 = fixture.m_strSha;
    object.m_vChunks.push_back(
        ChunkRef{0, fixture.m_strSha, fixture.m_u64Size});
    check(meta.putObject(object), "seed object");
    check(meta.putGeneric(
              MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 0),
              dumpJson({{"index", 0},
                        {"chunk_id", fixture.m_strSha},
                        {"length", fixture.m_u64Size},
                        {"generation", 1},
                        {"stage_epoch", 7},
                        {"target_replicas", std::vector<std::string>{"node-1"}}})),
          "seed hold");
}

void testAdoptionExactAndAmbiguous() {
    const std::filesystem::path pathRoot = makeRoot("adopt");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "node-1");
        meta.open();
        Fixture fixture;
        seedReport(meta, fixture);
        const adoption::AdoptionPageResult page = adoption::scanAdoptionPage(meta, 16);
        check(page.m_eStatus == adoption::AdoptionStatus::kOk,
              "adopt: page ok: " + page.m_strReason);
        check(page.m_u64Adopted == 1, "adopt: one owner");
        check(page.m_u64Gaps == 0, "adopt: no gaps");
        check(meta.applyBatch(page.m_vWrites), "adopt: apply");
        const std::optional<std::string> optOwner =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob));
        check(optOwner.has_value(), "adopt: owner written");
        if (optOwner.has_value()) {
            std::string strReason;
            const std::optional<ownership::OwnerRecord> optRecord =
                ownership::decodeOwnerRecord(*optOwner, &strReason);
            check(optRecord.has_value(), "adopt: owner decodes: " + strReason);
            if (optRecord.has_value()) {
                check(optRecord->m_strState == ownership::kOwnerStateHeld,
                      "adopt: HELD");
                check(optRecord->m_bAdopted, "adopt: adopted=true");
                check(!optRecord->m_bGcEligible, "adopt: gc_eligible=false");
                check(optRecord->m_u64Generation == 7, "adopt: stage generation");
                check(optRecord->m_u64SizeBytes == fixture.m_u64Size,
                      "adopt: object size");
                check(optRecord->m_strReportSha256 == fixture.m_strSha,
                      "adopt: report digest");
            }
        }
        check(!meta.getGeneric(MetaState::cfMeta(), "lineage/quota/" +
                                encodeSegment(fixture.m_strProject)).has_value(),
              "adopt: no quota write");
        const std::optional<std::string> optReport =
            meta.getGeneric(MetaState::cfMeta(),
                            reportKey(fixture.m_strProject, fixture.m_strQuery));
        check(optReport.has_value() &&
                  parseJsonStrict(*optReport, "report").value("revision", 0) == 1,
              "adopt: report unchanged");

        // 第二次：已有 typed owner，不再 adoption。
        const adoption::AdoptionPageResult second =
            adoption::scanAdoptionPage(meta, 16);
        check(second.m_eStatus == adoption::AdoptionStatus::kOk,
              "adopt: second page ok");
        check(second.m_u64Adopted == 0, "adopt: owner already present");

        // 歧义：对象缺失 => gap，不写 owner。
        Fixture gapFixture;
        gapFixture.m_strProject = hex32(20);
        gapFixture.m_strQuery = hex32(21);
        gapFixture.m_strBlob = hex32(22);
        gapFixture.m_strSha = hex64(23);
        seedReport(meta, gapFixture, false);
        const adoption::AdoptionPageResult gapPage =
            adoption::scanAdoptionPage(meta, 16);
        check(gapPage.m_eStatus == adoption::AdoptionStatus::kOk,
              "adopt: gap page ok");
        check(gapPage.m_u64Gaps >= 1, "adopt: ambiguous gap counted");
        check(meta.applyBatch(gapPage.m_vWrites), "adopt: gap cursor apply");
        check(!meta.getGeneric(MetaState::cfMeta(),
                               ownership::ownerKey(gapFixture.m_strBlob))
                   .has_value(),
              "adopt: ambiguous no owner");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void seedCommitStage(MetaState &meta, const std::string &strProject,
                     const std::string &strQuery, const std::string &strBlob,
                     const std::string &strChunk, uint64_t u64StageGeneration,
                     uint64_t u64Reservation,
                     const std::vector<std::string> &vTargets) {
    ownership::StageRecord stage;
    stage.m_identity.m_strProjectId = strProject;
    stage.m_identity.m_strQueryId = strQuery;
    stage.m_identity.m_strBlobId = strBlob;
    stage.m_identity.m_strReportSha256 = strChunk;
    stage.m_identity.m_u64SizeBytes = 64;
    stage.m_identity.m_u64Generation = u64StageGeneration;
    stage.m_strState = ownership::kStageStateStaged;
    stage.m_block.m_u32Index = 0;
    stage.m_block.m_strChunkId = strChunk;
    stage.m_block.m_u64Length = 64;
    stage.m_block.m_u64Reservation = u64Reservation;
    stage.m_block.m_vTargetReplicas = vTargets;
    const std::string strStage = ownership::encodeStageRecord(stage);
    check(!strStage.empty(), "chunk commit: stage encodes");
    blob::StageFenceRecord fence;
    fence.m_strProjectId = strProject;
    fence.m_strQueryId = strQuery;
    fence.m_strBlobId = strBlob;
    fence.m_strReportSha256 = strChunk;
    fence.m_u64SizeBytes = 64;
    fence.m_u64StageGeneration = u64StageGeneration;
    fence.m_strObservedAt = "2026-12-07T00:00:00Z";
    fence.m_u64AsOfRegistrationSeq = 1234;
    fence.m_u64PlacementEpoch = 1;
    fence.m_u64PgId = 1;
    fence.m_strPlacementState = "IDLE";
    fence.m_vFrozenTargets = vTargets;
    const std::string strFence = blob::encodeStageFenceRecord(fence);
    check(!strFence.empty(), "chunk commit: fence encodes");
    check(meta.applyBatch({
              MetaState::rawPut(MetaState::cfMeta(), ownership::stageKey(strBlob), strStage),
              MetaState::rawPut(MetaState::cfMeta(), blob::stageFenceKey(strBlob), strFence),
              MetaState::rawPut(
                  MetaState::cfMeta(), keyObjectChunk(strBlob, 0),
                  dumpJson({{"index", 0},
                            {"chunk_id", strChunk},
                            {"length", 64},
                            {"generation", u64Reservation},
                            {"stage_epoch", u64StageGeneration},
                            {"target_replicas", vTargets}})),
              MetaState::rawPut(
                  MetaState::cfChunks(), MetaState::keyChunkGeneration(strChunk),
                  dumpJson({{"generation", u64Reservation},
                            {"last_index", 42},
                            {"max_gc", 0}}))}),
          "chunk commit: seed stage/fence/hold/gen");
}

void testChunkCommitPersistsFullFreshProofOnly() {
    const std::filesystem::path pathRoot = makeRoot("commit-proof");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "node-1");
        meta.open();
        const std::string strProject = hex32(30);
        const std::string strQuery = hex32(31);
        const std::string strBlob = hex32(32);
        const std::string strChunk = hex64(33);
        const std::vector<std::string> vTargets = {"node-1"};
        seedCommitStage(meta, strProject, strQuery, strBlob, strChunk, 7, 9, vTargets);

        blob::PlacementFence fence;
        fence.m_u64Epoch = 1;
        fence.m_strState = "IDLE";
        fence.m_vFrozenTargets = vTargets;
        blob::ReplicaProof proof;
        proof.m_strNodeId = "node-1";
        proof.m_strChunkId = strChunk;
        proof.m_u64Generation = 9;
        proof.m_u64Length = 64;
        proof.m_bDurable = true;
        proof.m_bFreshCreationProven = true;
        proof.m_bObservedUnderPhysicalLock = true;
        proof.m_bNoExistingFileOrTagBeforeCreate = true;
        proof.m_bFreshCreate = true;
        proof.m_bBytesVerified = true;
        blob::ChunkCommitRequest request;
        request.m_strProjectId = strProject;
        request.m_strBlobId = strBlob;
        request.m_strChunkId = strChunk;
        request.m_u64Length = 64;
        request.m_u64Reservation = 9;
        request.m_u64PgId = 1;
        request.m_i64CreatedAtMs = 1700000000000;
        request.m_fence = fence;
        request.m_vDurableReplicas = vTargets;
        request.m_vReplicaProofs = {proof};
        request.m_auth = {strProject, true};
        const blob::ChunkCommitOutcome outcome = blob::planChunkCommit(meta, request);
        check(outcome.m_eStatus == blob::BlobStatus::kOk,
              "chunk commit: full fresh ok: " + outcome.m_strReason);
        check(meta.applyBatch(outcome.m_vWrites), "chunk commit: apply");
        const std::optional<std::string> optProof = meta.getGeneric(
            MetaState::cfMeta(),
            lineage_report_retire::freshProofKey(strBlob, 9, "node-1"));
        check(optProof.has_value(), "chunk commit: full fresh proof persisted");
        if (optProof.has_value()) {
            std::string strReason;
            const auto optDecoded =
                lineage_report_retire::decodeFreshReplicaProof(*optProof, &strReason);
            check(optDecoded.has_value(), "chunk commit: proof decodes: " + strReason);
            if (optDecoded.has_value()) {
                check(optDecoded->m_u64StageGeneration == 7,
                      "chunk commit: proof stage generation");
                check(optDecoded->m_bFreshCreate && optDecoded->m_bBytesVerified,
                      "chunk commit: proof fresh");
            }
        }
        meta.close();
    }
    {
        // 3 frozen targets, durable quorum only: chunk commit succeeds, but no fresh proof
        // is persisted for any target. Existing/quorum-only is never Phase B collectible.
        MetaState meta(makeConfig(pathRoot / "quorum"), "node-1");
        meta.open();
        const std::string strProject = hex32(40);
        const std::string strQuery = hex32(41);
        const std::string strBlob = hex32(42);
        const std::string strChunk = hex64(43);
        const std::vector<std::string> vTargets = {"node-a", "node-b", "node-c"};
        seedCommitStage(meta, strProject, strQuery, strBlob, strChunk, 7, 9, vTargets);
        blob::PlacementFence fence;
        fence.m_u64Epoch = 1;
        fence.m_strState = "IDLE";
        fence.m_vFrozenTargets = vTargets;
        std::vector<blob::ReplicaProof> vProofs;
        for (const std::string strNode : {"node-a", "node-b"}) {
            blob::ReplicaProof proof;
            proof.m_strNodeId = strNode;
            proof.m_strChunkId = strChunk;
            proof.m_u64Generation = 9;
            proof.m_u64Length = 64;
            proof.m_bDurable = true;
            proof.m_bFreshCreationProven = true;
            proof.m_bObservedUnderPhysicalLock = true;
            proof.m_bNoExistingFileOrTagBeforeCreate = true;
            proof.m_bFreshCreate = true;
            proof.m_bBytesVerified = true;
            vProofs.push_back(proof);
        }
        blob::ChunkCommitRequest request;
        request.m_strProjectId = strProject;
        request.m_strBlobId = strBlob;
        request.m_strChunkId = strChunk;
        request.m_u64Length = 64;
        request.m_u64Reservation = 9;
        request.m_u64PgId = 1;
        request.m_i64CreatedAtMs = 1700000000000;
        request.m_fence = fence;
        request.m_vDurableReplicas = {"node-a", "node-b"};
        request.m_vReplicaProofs = vProofs;
        request.m_auth = {strProject, true};
        const blob::ChunkCommitOutcome outcome = blob::planChunkCommit(meta, request);
        check(outcome.m_eStatus == blob::BlobStatus::kOk,
              "chunk commit: quorum ok: " + outcome.m_strReason);
        check(meta.applyBatch(outcome.m_vWrites), "chunk commit: quorum apply");
        for (const std::string &strNode : vTargets) {
            check(!meta.getGeneric(
                       MetaState::cfMeta(),
                       lineage_report_retire::freshProofKey(strBlob, 9, strNode))
                       .has_value(),
                  "chunk commit: quorum-only no fresh proof for " + strNode);
        }
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testAdoptedPurgePreservesProtectionOnly() {
    const std::filesystem::path pathRoot = makeRoot("adopted-purge");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "node-1");
        meta.open();
        check(meta.putGeneric(MetaState::cfMeta(),
                              blob::kReportBlobGateFeatureKey,
                              dumpJson({{"enabled", true}})),
              "adopted purge: Phase A gate");
        const Fixture fixture;
        check(meta.putGeneric(
                  MetaState::cfMeta(), reportKey(fixture.m_strProject, fixture.m_strQuery),
                  dumpJson({{"schema_version", 2},
                            {"query_id", fixture.m_strQuery},
                            {"revision", 1},
                            {"report_blob_id", fixture.m_strBlob},
                            {"report_sha256", fixture.m_strSha},
                            {"purged", false}})),
              "adopted purge: report seed");
        ownership::OwnerRecord owner;
        owner.m_strProjectId = fixture.m_strProject;
        owner.m_strOwnerId = fixture.m_strQuery;
        owner.m_strBlobId = fixture.m_strBlob;
        owner.m_strReportSha256 = fixture.m_strSha;
        owner.m_u64SizeBytes = fixture.m_u64Size;
        owner.m_u64Generation = 7;
        owner.m_strState = ownership::kOwnerStateHeld;
        owner.m_bAdopted = true;
        owner.m_bGcEligible = false;
        owner.m_u64PurgedRevision = 0;
        const std::string strOwner = ownership::encodeOwnerRecord(owner);
        check(!strOwner.empty(), "adopted purge: owner encodes");
        check(meta.putGeneric(MetaState::cfMeta(),
                              ownership::ownerKey(fixture.m_strBlob), strOwner),
              "adopted purge: owner seed");
        blob::PurgeRequest purge;
        purge.m_strProjectId = fixture.m_strProject;
        purge.m_strQueryId = fixture.m_strQuery;
        purge.m_u64ExpectedRevision = 1;
        purge.m_strPurgedAt = "2026-12-07T00:00:01Z";
        purge.m_strReason = "adopted purge";
        purge.m_u64ApplyIndex = 44;
        purge.m_auth = {fixture.m_strProject, true};
        const blob::PurgeOutcome outcome = blob::planPurgeLogical(meta, purge);
        check(outcome.m_eStatus == blob::BlobStatus::kOk,
              "adopted purge: plan ok: " + outcome.m_strReason);
        check(meta.applyBatch(outcome.m_vWrites), "adopted purge: apply");
        const std::optional<std::string> optAfter =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(fixture.m_strBlob));
        check(optAfter.has_value(), "adopted purge: owner remains");
        if (optAfter.has_value()) {
            std::string strReason;
            const auto optDecoded = ownership::decodeOwnerRecord(*optAfter, &strReason);
            check(optDecoded.has_value(), "adopted purge: owner decodes: " + strReason);
            if (optDecoded.has_value()) {
                check(optDecoded->m_strState == ownership::kOwnerStatePurged,
                      "adopted purge: PURGED");
                check(optDecoded->m_bAdopted, "adopted purge: adoption provenance kept");
                check(!optDecoded->m_bGcEligible,
                      "adopted purge: not gc_eligible");
                check(optDecoded->m_u64PurgedRevision == 2,
                      "adopted purge: purged_revision");
            }
        }
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testPurgedCandidatePageAndRetireKey() {
    const std::filesystem::path pathRoot = makeRoot("purged");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "node-1");
        meta.open();
        const Fixture fixture;
        ownership::OwnerRecord owner;
        owner.m_strProjectId = fixture.m_strProject;
        owner.m_strOwnerId = fixture.m_strQuery;
        owner.m_strBlobId = fixture.m_strBlob;
        owner.m_strReportSha256 = fixture.m_strSha;
        owner.m_u64SizeBytes = fixture.m_u64Size;
        owner.m_u64Generation = 7;
        owner.m_strState = ownership::kOwnerStatePurged;
        owner.m_bAdopted = false;
        owner.m_bGcEligible = true;
        owner.m_u64PurgedRevision = 2;
        const std::string strOwner = ownership::encodeOwnerRecord(owner);
        check(!strOwner.empty(), "purged: owner encodes");
        check(meta.putGeneric(MetaState::cfMeta(),
                              ownership::ownerKey(fixture.m_strBlob), strOwner),
              "purged: owner seed");
        const adoption::PurgedCandidatePage page =
            adoption::scanPurgedCandidatesPage(meta, 16);
        check(page.m_eStatus == adoption::AdoptionStatus::kOk,
              "purged: page ok: " + page.m_strReason);
        check(page.m_vCandidates.size() == 1, "purged: one candidate");
        if (!page.m_vCandidates.empty()) {
            check(page.m_vCandidates[0].m_strBlobId == fixture.m_strBlob,
                  "purged: candidate blob");
            check(page.m_vCandidates[0].m_u64OwnerGeneration == 7,
                  "purged: candidate owner generation");
        }
        check(meta.applyBatch(page.m_vWrites), "purged: cursor apply");
        check(!lineage_report_retire::retireByChunkKey(fixture.m_strSha, 9).empty(),
              "purged: retire point key");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

struct RetireSeed {
    std::string m_strProject;
    std::string m_strQuery;
    std::string m_strBlob;
    std::string m_strChunk;
    uint64_t m_u64Size = 64;
    uint64_t m_u64StageGeneration = 7;
    uint64_t m_u64ChunkGeneration = 9;
    uint64_t m_u64PurgedRevision = 2;
    std::vector<std::string> m_vTargets;
    std::vector<std::string> m_vDurableNodes;
};

// 构造一个 PURGED/gc_eligible 的 typed owner，以及 planRetire 会读取的完整 owner/对象/
// hold/块记录/代际/报告墓碑；只有 vProofReplicas 中的目标带 affirmative fresh proof。
void seedRetireCandidate(MetaState &meta, const RetireSeed &seed,
                         const std::vector<std::string> &vProofReplicas,
                         const std::string &strTag) {
    ownership::OwnerRecord owner;
    owner.m_strProjectId = seed.m_strProject;
    owner.m_strOwnerId = seed.m_strQuery;
    owner.m_strBlobId = seed.m_strBlob;
    owner.m_strReportSha256 = seed.m_strChunk;
    owner.m_u64SizeBytes = seed.m_u64Size;
    owner.m_u64Generation = seed.m_u64StageGeneration;
    owner.m_strState = ownership::kOwnerStatePurged;
    owner.m_bAdopted = false;
    owner.m_bGcEligible = true;
    owner.m_u64PurgedRevision = seed.m_u64PurgedRevision;
    const std::string strOwner = ownership::encodeOwnerRecord(owner);
    check(!strOwner.empty(), strTag + ": owner encodes");
    check(meta.putGeneric(MetaState::cfMeta(),
                          ownership::ownerKey(seed.m_strBlob), strOwner),
          strTag + ": owner seed");
    check(meta.putGeneric(
              MetaState::cfMeta(), reportKey(seed.m_strProject, seed.m_strQuery),
              dumpJson({{"schema_version", 2},
                        {"query_id", seed.m_strQuery},
                        {"revision", seed.m_u64PurgedRevision},
                        {"report_blob_id", seed.m_strBlob},
                        {"report_sha256", seed.m_strChunk},
                        {"purged", true}})),
          strTag + ": report tombstone");
    ObjectRecord object;
    object.m_strObjectId = seed.m_strBlob;
    object.m_strTenant = seed.m_strProject;
    object.m_u64Size = seed.m_u64Size;
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_eState = ObjectState::kCommitted;
    object.m_strSha256 = seed.m_strChunk;
    object.m_vChunks.push_back(ChunkRef{0, seed.m_strChunk, seed.m_u64Size});
    check(meta.putObject(object), strTag + ": object seed");
    check(meta.putGeneric(
              MetaState::cfMeta(), keyObjectChunk(seed.m_strBlob, 0),
              dumpJson({{"index", 0},
                        {"chunk_id", seed.m_strChunk},
                        {"length", seed.m_u64Size},
                        {"generation", seed.m_u64ChunkGeneration},
                        {"stage_epoch", seed.m_u64StageGeneration},
                        {"target_replicas", seed.m_vTargets}})),
          strTag + ": hold seed");
    ChunkRecord chunk;
    chunk.m_strChunkId = seed.m_strChunk;
    chunk.m_u64Length = seed.m_u64Size;
    chunk.m_strSha256 = seed.m_strChunk;
    chunk.m_u32PgId = 1;
    chunk.m_vReplicaNodes = seed.m_vDurableNodes;
    chunk.m_u64Generation = seed.m_u64ChunkGeneration;
    chunk.m_u64Reservation = seed.m_u64ChunkGeneration;
    chunk.m_eState = ChunkState::kCommitted;
    chunk.m_i64CreatedAtMs = 1700000000000;
    check(meta.putChunk(chunk), strTag + ": chunk record");
    check(meta.applyBatch({MetaState::rawPut(
              MetaState::cfChunks(), MetaState::keyChunkGeneration(seed.m_strChunk),
              dumpJson({{"generation", seed.m_u64ChunkGeneration},
                        {"last_index", 42},
                        {"max_gc", 0}}))}),
          strTag + ": chunk generation");
    for (const std::string &strReplica : vProofReplicas) {
        lineage_report_retire::FreshReplicaProof proof;
        proof.m_strProjectId = seed.m_strProject;
        proof.m_strQueryId = seed.m_strQuery;
        proof.m_strBlobId = seed.m_strBlob;
        proof.m_strReplica = strReplica;
        proof.m_strChunkId = seed.m_strChunk;
        proof.m_u64StageGeneration = seed.m_u64StageGeneration;
        proof.m_u64Generation = seed.m_u64ChunkGeneration;
        proof.m_u64Length = seed.m_u64Size;
        proof.m_bObservedUnderPhysicalLock = true;
        proof.m_bNoExistingFileOrTagBeforeCreate = true;
        proof.m_bFreshCreate = true;
        proof.m_bBytesVerified = true;
        const lineage_report_retire::FreshProofWriteOutcome proofPlan =
            lineage_report_retire::planFreshProofWrite(meta, proof);
        check(proofPlan.m_eStatus ==
                  lineage_report_retire::FreshProofWriteStatus::kReady,
              strTag + ": fresh proof ready " + strReplica);
        check(meta.applyBatch({proofPlan.m_write}),
              strTag + ": fresh proof apply " + strReplica);
    }
}

// 回归：排序在前的 PURGED 候选永久缺第三目标 fresh proof（durable quorum-only），
// 排在它后面的 exact 候选不能被饿死。scan 每次只返回一个候选，游标停在尝试过的
// owner 之后；第一轮 A 保留、A 不变，第二轮从持久游标继续成功退役 B。
void testBlockedCandidateDoesNotStarveLaterExact() {
    const std::filesystem::path pathRoot = makeRoot("fairness");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "node-1");
        meta.open();
        check(meta.putGeneric(MetaState::cfMeta(), blob::kReportBlobGateFeatureKey,
                              dumpJson({{"enabled", true}})),
              "fairness: Phase A gate");
        check(meta.putGeneric(
                  MetaState::cfMeta(),
                  lineage_report_retire::kReportBlobRetireGateFeatureKey,
                  lineage_report_retire::encodeReportBlobRetireGateMarker(
                      1700000000000, std::string(32, 'a'), std::string(64, 'b'))),
              "fairness: Phase B gate");
        check(meta.setChunkGcV2Flag(true), "fairness: chunk gc v2");

        // A 排序在前：3 个冻结目标只有 2 个 durable 副本的 fresh proof，永久保留。
        RetireSeed blocked;
        blocked.m_strProject = hex32(60);
        blocked.m_strQuery = hex32(61);
        blocked.m_strBlob = hex32(50);
        blocked.m_strChunk = hex64(70);
        blocked.m_vTargets = {"node-a", "node-b", "node-c"};
        blocked.m_vDurableNodes = {"node-a", "node-b"};
        seedRetireCandidate(meta, blocked, {"node-a", "node-b"}, "fairness blocked");

        // B 排序在后：单目标完整 fresh proof，可 exact 退役。
        RetireSeed exact;
        exact.m_strProject = hex32(62);
        exact.m_strQuery = hex32(63);
        exact.m_strBlob = hex32(51);
        exact.m_strChunk = hex64(80);
        exact.m_vTargets = {"node-1"};
        exact.m_vDurableNodes = {"node-1"};
        seedRetireCandidate(meta, exact, {"node-1"}, "fairness exact");

        check(ownership::ownerKey(blocked.m_strBlob) <
                  ownership::ownerKey(exact.m_strBlob),
              "fairness: blocked owner sorts first");

        const Json jsCmd = {{"limit", 16}, {"now_ms", int64_t{1700000000000}}};
        const adoption::CommandApplyOutcome first =
            adoption::applyRetireScanCommand(meta, jsCmd, 100);
        check(first.m_bOk,
              "fairness: first apply ok: " + first.m_strCode + "/" + first.m_strMessage);
        check(first.m_jsResponse.value("candidates", uint64_t{99}) == 1,
              "fairness: scan returns one candidate");
        check(first.m_jsResponse.value("retired", uint64_t{99}) == 0,
              "fairness: blocked candidate not retired");
        check(first.m_jsResponse.value("retained", uint64_t{99}) == 1,
              "fairness: blocked candidate retained");

        // A 完全不变，且游标已越过 A、停在同页剩余行之前。
        std::optional<std::string> optBlockedOwner =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(blocked.m_strBlob));
        check(optBlockedOwner.has_value(), "fairness: blocked owner still present");
        if (optBlockedOwner.has_value()) {
            check(*optBlockedOwner == ownership::encodeOwnerRecord(ownership::OwnerRecord{
                                          blocked.m_strProject,
                                          blocked.m_strQuery,
                                          blocked.m_strBlob,
                                          blocked.m_strChunk,
                                          blocked.m_u64Size,
                                          blocked.m_u64StageGeneration,
                                          ownership::kOwnerStatePurged,
                                          false,
                                          true,
                                          blocked.m_u64PurgedRevision}),
                  "fairness: blocked owner unchanged");
        }
        const std::optional<std::string> optCursor =
            meta.getGeneric(MetaState::cfMeta(), adoption::kRetireCursorKey);
        check(optCursor.has_value(), "fairness: cursor persisted");
        if (optCursor.has_value()) {
            const Json jsCursor = parseJsonStrict(*optCursor, "retire cursor");
            check(jsCursor.value("after_key", std::string()) ==
                      ownership::ownerKey(blocked.m_strBlob),
                  "fairness: cursor resumes after attempted owner");
        }

        // 第二轮从持久游标继续，精确的 B 不再被永久阻塞的 A 饿死。
        const adoption::CommandApplyOutcome second =
            adoption::applyRetireScanCommand(meta, jsCmd, 101);
        check(second.m_bOk,
              "fairness: second apply ok: " + second.m_strCode + "/" +
                  second.m_strMessage);
        check(second.m_jsResponse.value("retired", uint64_t{99}) == 1,
              "fairness: later exact candidate retired");
        check(second.m_jsResponse.value("retained", uint64_t{99}) == 0,
              "fairness: later exact candidate not retained");
        check(meta.getGeneric(MetaState::cfMeta(),
                              lineage_report_retire::retireKey(exact.m_strBlob))
                  .has_value(),
              "fairness: exact retire record written");
        check(!meta.getGeneric(MetaState::cfMeta(), keyObject(exact.m_strBlob))
                   .has_value(),
              "fairness: exact object consumed");
        check(!meta.getGeneric(MetaState::cfMeta(),
                               keyObjectChunk(exact.m_strBlob, 0))
                   .has_value(),
              "fairness: exact hold consumed");

        // A 在整个过程中始终保留、未被 B 的退役路径改写。
        optBlockedOwner =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(blocked.m_strBlob));
        check(optBlockedOwner.has_value(), "fairness: blocked owner survives later retire");
        if (optBlockedOwner.has_value()) {
            std::string strReason;
            const std::optional<ownership::OwnerRecord> optDecoded =
                ownership::decodeOwnerRecord(*optBlockedOwner, &strReason);
            check(optDecoded.has_value(),
                  "fairness: blocked owner decodes: " + strReason);
            if (optDecoded.has_value()) {
                check(optDecoded->m_strState == ownership::kOwnerStatePurged,
                      "fairness: blocked owner remains PURGED");
                check(optDecoded->m_u64PurgedRevision == blocked.m_u64PurgedRevision,
                      "fairness: blocked owner revision unchanged");
                check(optDecoded->m_bGcEligible,
                      "fairness: blocked owner still candidate");
            }
        }
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void enableCv47Gates(MetaState &meta, const std::string &strTag) {
    check(meta.putGeneric(MetaState::cfMeta(), blob::kReportBlobGateFeatureKey,
                          dumpJson({{"enabled", true}})),
          strTag + ": Phase A gate");
    check(meta.putGeneric(MetaState::cfMeta(),
                          lineage_report_retire::kReportBlobRetireGateFeatureKey,
                          lineage_report_retire::encodeReportBlobRetireGateMarker(
                              1700000000000, std::string(32, 'a'), std::string(64, 'b'))),
          strTag + ": Phase B gate");
    check(meta.setChunkGcV2Flag(true), strTag + ": chunk gc v2");
}

void testRetireAndAdoptScanReplayIdempotent() {
    const std::filesystem::path pathRoot = makeRoot("replay-idempotent");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "node-1");
        meta.open();
        enableCv47Gates(meta, "replay");

        RetireSeed blocked;
        blocked.m_strProject = hex32(160);
        blocked.m_strQuery = hex32(161);
        blocked.m_strBlob = hex32(150);
        blocked.m_strChunk = hex64(170);
        blocked.m_vTargets = {"node-a", "node-b", "node-c"};
        blocked.m_vDurableNodes = {"node-a", "node-b"};
        seedRetireCandidate(meta, blocked, {"node-a", "node-b"}, "replay blocked");

        RetireSeed exact;
        exact.m_strProject = hex32(162);
        exact.m_strQuery = hex32(163);
        exact.m_strBlob = hex32(151);
        exact.m_strChunk = hex64(180);
        exact.m_vTargets = {"node-1"};
        exact.m_vDurableNodes = {"node-1"};
        seedRetireCandidate(meta, exact, {"node-1"}, "replay exact");

        const Json jsCmd = {{"limit", 16}, {"now_ms", int64_t{1700000000000}}};
        const adoption::CommandApplyOutcome first =
            adoption::applyRetireScanCommand(meta, jsCmd, 100);
        check(first.m_bOk && first.m_jsResponse.value("retained", uint64_t{99}) == 1 &&
                  first.m_jsResponse.value("retired", uint64_t{99}) == 0,
              "replay: first apply retains blocked");

        // 重放相同 Raft index=100：必须返回首次精确响应，不得扫描下一候选并将其退役。
        const adoption::CommandApplyOutcome replay =
            adoption::applyRetireScanCommand(meta, jsCmd, 100);
        check(replay.m_bOk && !replay.m_bStorageFailure, "replay: same index succeeds");
        check(replay.m_jsResponse == first.m_jsResponse,
              "replay: response identical to first execution");
        check(meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(exact.m_strBlob))
                  .has_value(),
              "replay: exact owner NOT retired on same-index replay");
        check(!meta.getGeneric(MetaState::cfMeta(),
                               lineage_report_retire::retireKey(exact.m_strBlob))
                   .has_value(),
              "replay: no retire tombstone on same-index replay");

        // 下一 Raft index=101 才继续推进并退役 exact。
        const adoption::CommandApplyOutcome next =
            adoption::applyRetireScanCommand(meta, jsCmd, 101);
        check(next.m_bOk && next.m_jsResponse.value("retired", uint64_t{99}) == 1,
              "replay: next index retires exact");

        // applyRetireCommand 同索引重放也必须幂等成功（即使 owner 已变为 RETIRING）。
        RetireSeed direct;
        direct.m_strProject = hex32(164);
        direct.m_strQuery = hex32(165);
        direct.m_strBlob = hex32(152);
        direct.m_strChunk = hex64(190);
        direct.m_vTargets = {"node-1"};
        direct.m_vDurableNodes = {"node-1"};
        seedRetireCandidate(meta, direct, {"node-1"}, "replay direct");
        const Json jsRetireCmd = {{"project_id", direct.m_strProject},
                                  {"query_id", direct.m_strQuery},
                                  {"blob_id", direct.m_strBlob},
                                  {"now_ms", int64_t{1700000000000}}};
        const lineage_report_retire::CommandApplyOutcome directFirst =
            lineage_report_retire::applyRetireCommand(meta, jsRetireCmd, 200);
        check(directFirst.m_bOk && directFirst.m_jsResponse.value("retired", false),
              "replay: direct retire succeeds");
        const lineage_report_retire::CommandApplyOutcome directReplay =
            lineage_report_retire::applyRetireCommand(meta, jsRetireCmd, 200);
        check(directReplay.m_bOk && !directReplay.m_bStorageFailure &&
                  directReplay.m_jsResponse == directFirst.m_jsResponse,
              "replay: direct retire same index idempotent");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testStorageFailureStopsLastApplied() {
    const std::filesystem::path pathRoot = makeRoot("storage-failure");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "node-1");
        meta.open();
        enableCv47Gates(meta, "storage-fail");

        Fixture f1;
        f1.m_strProject = hex32(210);
        f1.m_strQuery = hex32(211);
        f1.m_strBlob = hex32(212);
        f1.m_strSha = hex64(213);
        seedReport(meta, f1);

        // 注入批写失败：applyAdoptScanCommand 必须标记 storage_failure 且游标/owner 均不落盘。
        meta.failNextBatchForTest();
        const adoption::CommandApplyOutcome adoptFail =
            adoption::applyAdoptScanCommand(meta, {{"limit", 16}}, 300);
        check(!adoptFail.m_bOk && adoptFail.m_bStorageFailure,
              "storage-fail: adopt scan batch fail sets m_bStorageFailure");
        check(!meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(f1.m_strBlob))
                   .has_value(),
              "storage-fail: adopt owner not written");
        check(!meta.getGeneric(MetaState::cfMeta(), adoption::kAdoptionCursorKey).has_value(),
              "storage-fail: adopt cursor not advanced");

        // 损坏 gate 记录：readReportBlobGate pbOk=false 必须标记 storage_failure。
        check(meta.putGeneric(MetaState::cfMeta(), blob::kReportBlobGateFeatureKey,
                              "{corrupt-json"),
              "storage-fail: seed corrupt gate");
        const adoption::CommandApplyOutcome retireGateFail =
            adoption::applyRetireScanCommand(meta, {{"limit", 16}}, 301);
        check(!retireGateFail.m_bOk && retireGateFail.m_bStorageFailure,
              "storage-fail: corrupt gate sets m_bStorageFailure on retire scan");

        // 恢复 gate 并写入损坏的 cursor，确认 retire scan 不吞游标读取/解码失败。
        enableCv47Gates(meta, "storage-fail-restore");
        check(meta.putGeneric(MetaState::cfMeta(), adoption::kRetireCursorKey, "{bad"),
              "storage-fail: seed corrupt retire cursor");
        const adoption::CommandApplyOutcome retireCursorFail =
            adoption::applyRetireScanCommand(meta, {{"limit", 16}}, 302);
        check(!retireCursorFail.m_bOk && retireCursorFail.m_bStorageFailure,
              "storage-fail: corrupt cursor sets m_bStorageFailure");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void seedLegacyV2Report(MetaState &meta, const Fixture &fixture, bool bWriteChunkRef3Field,
                        uint64_t u64ChunkGeneration) {
    check(meta.putGeneric(
              MetaState::cfMeta(), reportKey(fixture.m_strProject, fixture.m_strQuery),
              dumpJson({{"schema_version", 2},
                        {"query_id", fixture.m_strQuery},
                        {"revision", 1},
                        {"report_blob_id", fixture.m_strBlob},
                        {"report_sha256", fixture.m_strSha},
                        {"purged", false}})),
          "legacy: seed report");
    ObjectRecord object;
    object.m_strObjectId = fixture.m_strBlob;
    object.m_strTenant = fixture.m_strProject;
    object.m_u64Size = fixture.m_u64Size;
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_eState = ObjectState::kCommitted;
    object.m_strSha256 = fixture.m_strSha;
    object.m_vChunks.push_back(ChunkRef{0, fixture.m_strSha, fixture.m_u64Size});
    check(meta.putObject(object), "legacy: seed object");
    if (bWriteChunkRef3Field) {
        check(meta.putGeneric(
                  MetaState::cfMeta(), keyObjectChunk(fixture.m_strBlob, 0),
                  dumpJson({{"index", 0},
                            {"chunk_id", fixture.m_strSha},
                            {"length", fixture.m_u64Size}})),
              "legacy: seed 3-field chunkref");
    }
    ChunkRecord chunk;
    chunk.m_strChunkId = fixture.m_strSha;
    chunk.m_u64Length = fixture.m_u64Size;
    chunk.m_strSha256 = fixture.m_strSha;
    chunk.m_u32PgId = 1;
    chunk.m_vReplicaNodes = {"node-1", "node-2"};
    chunk.m_u64Generation = u64ChunkGeneration;
    chunk.m_u64Reservation = u64ChunkGeneration;
    chunk.m_eState = ChunkState::kCommitted;
    chunk.m_i64CreatedAtMs = 1700000000000;
    check(meta.putChunk(chunk), "legacy: seed chunk");
    check(meta.putGeneric(
              MetaState::cfChunks(), MetaState::keyChunkGeneration(fixture.m_strSha),
              dumpJson({{"generation", u64ChunkGeneration},
                        {"last_index", 12},
                        {"max_gc", 0}})),
          "legacy: seed chunkgen");
}

void testLegacyV2AdoptionAndV1Skip() {
    const std::filesystem::path pathRoot = makeRoot("legacy-adopt");
    std::filesystem::remove_all(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "node-1");
        meta.open();
        enableCv47Gates(meta, "legacy-adopt");

        // 1. writeObjectChunks 写出的旧版 v2 报告（无 object/<blob>/chunk/0 hold 键）。
        Fixture legacyNoHold;
        legacyNoHold.m_strProject = hex32(220);
        legacyNoHold.m_strQuery = hex32(221);
        legacyNoHold.m_strBlob = hex32(222);
        legacyNoHold.m_strSha = hex64(223);
        seedLegacyV2Report(meta, legacyNoHold, false, 11);

        // 2. assemble 写出的旧版 v2 报告（含 3 字段 object/<blob>/chunk/0）。
        Fixture legacy3Field;
        legacy3Field.m_strProject = hex32(230);
        legacy3Field.m_strQuery = hex32(231);
        legacy3Field.m_strBlob = hex32(232);
        legacy3Field.m_strSha = hex64(233);
        seedLegacyV2Report(meta, legacy3Field, true, 15);

        // 3. v1 内联报告：无 Blob owner，不计 gap。
        const std::string strV1Project = hex32(240);
        const std::string strV1Query = hex32(241);
        check(meta.putGeneric(
                  MetaState::cfMeta(), reportKey(strV1Project, strV1Query),
                  dumpJson({{"schema_version", 1},
                            {"query_id", strV1Query},
                            {"revision", 1},
                            {"purged", false},
                            {"report", {{"nodes", Json::array()}}}})),
              "legacy: seed v1 inline");

        const adoption::CommandApplyOutcome out =
            adoption::applyAdoptScanCommand(meta, {{"limit", 16}}, 400);
        check(out.m_bOk, "legacy: adopt scan ok: " + out.m_strMessage);
        check(out.m_jsResponse.value("adopted", uint64_t{0}) == 2,
              "legacy: both legacy v2 reports adopted");
        check(out.m_jsResponse.value("gaps", uint64_t{99}) == 0,
              "legacy: v1 inline and legacy v2 produce zero gaps");

        const std::optional<std::string> optOwner1 =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(legacyNoHold.m_strBlob));
        check(optOwner1.has_value(), "legacy: owner1 persisted");
        if (optOwner1.has_value()) {
            const std::optional<ownership::OwnerRecord> optRec =
                ownership::decodeOwnerRecord(*optOwner1);
            check(optRec.has_value() && optRec->m_bAdopted && !optRec->m_bGcEligible &&
                      optRec->m_strState == ownership::kOwnerStateHeld &&
                      optRec->m_u64Generation == 11,
                  "legacy: owner1 has HELD protective state and chunk generation");
        }
        const std::optional<std::string> optOwner2 =
            meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(legacy3Field.m_strBlob));
        check(optOwner2.has_value(), "legacy: owner2 persisted");

        // 同一次 replay（apply_index=400）完全幂等。
        const adoption::CommandApplyOutcome outReplay =
            adoption::applyAdoptScanCommand(meta, {{"limit", 16}}, 400);
        check(outReplay.m_bOk && outReplay.m_jsResponse == out.m_jsResponse,
              "legacy: adopt scan replay idempotent");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

}  // namespace

int main() {
    testAdoptionExactAndAmbiguous();
    testChunkCommitPersistsFullFreshProofOnly();
    testAdoptedPurgePreservesProtectionOnly();
    testPurgedCandidatePageAndRetireKey();
    testBlockedCandidateDoesNotStarveLaterExact();
    testRetireAndAdoptScanReplayIdempotent();
    testStorageFailureStopsLastApplied();
    testLegacyV2AdoptionAndV1Skip();
    if (g_nFailures != 0) {
        std::cerr << g_nFailures << "/" << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "lineage_report_adoption_retire_wiring_unit: " << g_nChecks
              << " checks passed\n";
    return 0;
}
