/**
 * @file active_learning_evidence_unit.cpp
 * @brief 主动学习固定证据归一化/确认 CAS 的纯逻辑单测。
 *
 * 夹具不是 mock 完整性标志：它用真实 JSON/字节与真实 SHA-256 构造固定包版本、
 * Manifest、Blob 对象、质检流转与训练 split；归一化必须自行推导 full closure。
 */

#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/active_learning_evidence.h"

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

bool hasString(const json &jsArray, const std::string &strExpected) {
    if (!jsArray.is_array()) {
        return false;
    }
    for (const json &jsValue : jsArray) {
        if (jsValue.is_string() && jsValue.get<std::string>() == strExpected) {
            return true;
        }
    }
    return false;
}

std::string versionKey(const std::string &strPackageId, std::uint64_t u64Version) {
    return strPackageId + "/" + std::to_string(u64Version);
}

std::string blobKey(const std::string &strPackageId, std::uint64_t u64Version,
                    const std::string &strPath) {
    return versionKey(strPackageId, u64Version) + "/" + strPath;
}

struct MemorySource final : EvidenceReadSource {
    struct VersionEntry {
        std::string m_strState;
        std::string m_strManifestDigest;
        json m_jsManifest;
        json m_jsSource = json::object();
    };
    struct BlobEntry {
        std::string m_strData;
        std::string m_strBlobId;
        std::string m_strSha256;
        std::string m_strRole;
    };

    std::map<std::string, VersionEntry> m_mapVersions;
    std::map<std::string, BlobEntry> m_mapBlobs;
    std::map<std::string, json> m_mapQuality;
    std::map<std::string, std::vector<json>> m_mapQualitySequence;
    std::map<std::string, std::size_t> m_mapQualityReads;
    std::map<std::string, std::string> m_mapSplits;
    std::map<std::string, BlobEntry> m_mapObjects;
    // 测试缝：模拟指定路径的固定原文不可读/摘要不符，用于验证交付后的派生文件复核。
    std::set<std::string> m_setDigestFailPaths;
    // 测试缝：在指定路径的 blob 读取成功返回前执行一次元数据变更，用于确定性地复现
    // “读取后、构建 guard 前”发生的删除/替换竞态。
    std::function<void(const std::string &, std::uint64_t, const std::string &)>
        m_fnAfterArtifactRead;
    std::string m_strMutateAfterArtifactPath;

    struct Published {
        std::string m_strPackageId;
        std::uint64_t m_u64Version = 0;
        std::string m_strManifestDigest;
    };

    Published publish(const std::string &strPackageId, std::uint64_t u64Version,
                      const std::vector<std::tuple<std::string, std::string, std::string>>
                          &vecFiles,
                      const json &jsSource = json::object()) {
        VersionEntry version;
        version.m_strState = "PUBLISHED";
        version.m_jsSource = jsSource;
        json jsEntries = json::array();
        for (const auto &[strPath, strRole, strData] : vecFiles) {
            const std::string strBlobId =
                sp::sha256Hex(strPackageId + "/" + std::to_string(u64Version) + "/" +
                              strPath)
                    .substr(0, 32);
            BlobEntry blob;
            blob.m_strData = strData;
            blob.m_strBlobId = strBlobId;
            blob.m_strSha256 = sp::sha256Hex(strData);
            blob.m_strRole = strRole;
            m_mapBlobs[blobKey(strPackageId, u64Version, strPath)] = blob;
            m_mapObjects[strBlobId] = blob;
            jsEntries.push_back(
                {{"path", strPath}, {"role", strRole}, {"blob_id", strBlobId}});
        }
        version.m_jsManifest = {{"metadata", json::object()}, {"entries", jsEntries}};
        version.m_strManifestDigest = sp::sha256Hex(sp::canonicalJson(version.m_jsManifest));
        m_mapVersions[versionKey(strPackageId, u64Version)] = version;
        return Published{strPackageId, u64Version, version.m_strManifestDigest};
    }

    static json nestedRef(const std::string &strPath, const std::string &strData) {
        return {{"path", strPath}, {"sha256", sp::sha256Hex(strData)}};
    }

    static json fullRef(const Published &published, const std::string &strPath,
                        const std::string &strData) {
        return {{"package_id", published.m_strPackageId},
                {"version", published.m_u64Version},
                {"manifest_digest", published.m_strManifestDigest},
                {"path", strPath},
                {"sha256", sp::sha256Hex(strData)}};
    }

    const BlobEntry *findBlob(const std::string &strPackageId, std::uint64_t u64Version,
                              const std::string &strPath) const {
        const auto iter = m_mapBlobs.find(blobKey(strPackageId, u64Version, strPath));
        return iter == m_mapBlobs.end() ? nullptr : &iter->second;
    }

    bool readArtifact(const json &jsRef, std::string &strBytes, json &jsArtifact,
                      std::string &strCode, std::string &strMessage,
                      EvidenceReadStatus &eStatus) override {
        const std::string strPackageId = jsRef.value("package_id", std::string());
        const std::uint64_t u64Version = jsRef.value("version", std::uint64_t{0});
        const std::string strManifest = jsRef.value("manifest_digest", std::string());
        const std::string strPath = jsRef.value("path", std::string());
        const std::string strSha = jsRef.value("sha256", std::string());
        const auto iterVersion = m_mapVersions.find(versionKey(strPackageId, u64Version));
        if (iterVersion == m_mapVersions.end()) {
            strCode = "not_found";
            strMessage = "version";
            eStatus = EvidenceReadStatus::kNotFound;
            return false;
        }
        if (iterVersion->second.m_strState != "PUBLISHED" ||
            iterVersion->second.m_strManifestDigest != strManifest) {
            strCode = "invalid_state";
            strMessage = "version";
            eStatus = EvidenceReadStatus::kConflict;
            return false;
        }
        const BlobEntry *pBlob = findBlob(strPackageId, u64Version, strPath);
        if (pBlob == nullptr) {
            strCode = "not_found";
            strMessage = "path";
            eStatus = EvidenceReadStatus::kNotFound;
            return false;
        }
        if (pBlob->m_strSha256 != strSha) {
            strCode = "checksum_mismatch";
            strMessage = "sha";
            eStatus = EvidenceReadStatus::kInvalid;
            return false;
        }
        strBytes = pBlob->m_strData;
        jsArtifact = {{"project_id", "proj1"},
                      {"package_id", strPackageId},
                      {"version", u64Version},
                      {"state", "PUBLISHED"},
                      {"manifest_digest", strManifest},
                      {"path", strPath},
                      {"role", pBlob->m_strRole},
                      {"blob_id", pBlob->m_strBlobId},
                      {"sha256", pBlob->m_strSha256},
                      {"size_bytes", pBlob->m_strData.size()},
                      {"byte_validation", "passed"},
                      {"current_readable", true},
                      {"observed_at", "2026-10-15T03:00:00Z"}};
        eStatus = EvidenceReadStatus::kOk;
        if (m_fnAfterArtifactRead != nullptr &&
            (m_strMutateAfterArtifactPath.empty() ||
             m_strMutateAfterArtifactPath == strPath)) {
            auto fnAfterRead = std::move(m_fnAfterArtifactRead);
            m_fnAfterArtifactRead = nullptr;
            m_strMutateAfterArtifactPath.clear();
            fnAfterRead(strPackageId, u64Version, strPath);
        }
        return true;
    }

    bool readVersion(const std::string &strPackageId, std::uint64_t u64Version,
                     json &jsVersion, std::string &strError) override {
        const auto iter = m_mapVersions.find(versionKey(strPackageId, u64Version));
        if (iter == m_mapVersions.end()) {
            strError = "missing";
            return false;
        }
        jsVersion = {{"package_id", strPackageId},
                     {"version", u64Version},
                     {"state", iter->second.m_strState},
                     {"manifest_digest", iter->second.m_strManifestDigest},
                     {"source", iter->second.m_jsSource},
                     {"manifest", iter->second.m_jsManifest}};
        for (json &jsEntry : jsVersion["manifest"]["entries"]) {
            const std::string strPath = jsEntry.value("path", std::string());
            const BlobEntry *pBlob = findBlob(strPackageId, u64Version, strPath);
            if (pBlob == nullptr) {
                jsEntry["committed"] = false;
                continue;
            }
            jsEntry["committed"] = true;
            jsEntry["sha256"] = pBlob->m_strSha256;
            jsEntry["size_bytes"] = pBlob->m_strData.size();
        }
        return true;
    }

    bool readQualityFlow(const std::string &strPackageId, std::uint64_t u64EpisodeIndex,
                         json &jsFlow, bool &bPresent, std::string &strError) override {
        (void)strError;
        const std::string strKey =
            strPackageId + "/" + std::to_string(u64EpisodeIndex);
        const auto iterSequence = m_mapQualitySequence.find(strKey);
        if (iterSequence != m_mapQualitySequence.end() &&
            !iterSequence->second.empty()) {
            const std::size_t nRead = m_mapQualityReads[strKey]++;
            const std::size_t nUse = nRead < iterSequence->second.size()
                                         ? nRead
                                         : iterSequence->second.size() - 1;
            jsFlow = iterSequence->second[nUse];
            bPresent = true;
            return true;
        }
        const auto iter = m_mapQuality.find(strKey);
        if (iter == m_mapQuality.end()) {
            bPresent = false;
            return true;
        }
        jsFlow = iter->second;
        bPresent = true;
        return true;
    }

    bool readSplit(const std::string &strKind, const std::string &strKey, json &jsSplit,
                   bool &bPresent, std::string &strError) override {
        (void)strError;
        const auto iter = m_mapSplits.find(strKind + "/" + strKey);
        if (iter == m_mapSplits.end()) {
            bPresent = false;
            return true;
        }
        jsSplit = {{"split", iter->second}};
        bPresent = true;
        return true;
    }

    bool readObject(const std::string &strBlobId, json &jsObject, bool &bPresent,
                    std::string &strError) override {
        (void)strError;
        const auto iter = m_mapObjects.find(strBlobId);
        if (iter == m_mapObjects.end()) {
            bPresent = false;
            return true;
        }
        jsObject = {{"tenant", "proj1"},
                    {"state", "COMMITTED"},
                    {"sha256", iter->second.m_strSha256},
                    {"size_bytes", iter->second.m_strData.size()}};
        bPresent = true;
        return true;
    }

    bool readArtifactDigest(const json &jsRef, std::string &strSha256Out,
                            std::uint64_t &u64SizeOut, std::string &strCode,
                            std::string &strMessage,
                            EvidenceReadStatus &eStatus) override {
        const std::string strPath = jsRef.value("path", std::string());
        if (m_setDigestFailPaths.contains(strPath)) {
            strCode = "checksum_mismatch";
            strMessage = "simulated unreadable or corrupt fixed file";
            eStatus = EvidenceReadStatus::kInvalid;
            return false;
        }
        return EvidenceReadSource::readArtifactDigest(jsRef, strSha256Out, u64SizeOut,
                                                      strCode, strMessage, eStatus);
    }
};

bool replaceSourceBlob(MemorySource &source, const std::string &strPackageId,
                       std::uint64_t u64Version, const std::string &strPath,
                       const std::string &strData) {
    auto iterBlob = source.m_mapBlobs.find(blobKey(strPackageId, u64Version, strPath));
    if (iterBlob == source.m_mapBlobs.end()) {
        return false;
    }
    iterBlob->second.m_strData = strData;
    iterBlob->second.m_strSha256 = sp::sha256Hex(strData);
    source.m_mapObjects[iterBlob->second.m_strBlobId] = iterBlob->second;
    return true;
}

bool removeSourceBlob(MemorySource &source, const std::string &strPackageId,
                      std::uint64_t u64Version, const std::string &strPath) {
    auto iterBlob = source.m_mapBlobs.find(blobKey(strPackageId, u64Version, strPath));
    if (iterBlob == source.m_mapBlobs.end()) {
        return false;
    }
    source.m_mapObjects.erase(iterBlob->second.m_strBlobId);
    source.m_mapBlobs.erase(iterBlob);
    return true;
}

// 模拟标注叠加：新版本指向同包父版本并原样复制条目/Blob 身份。可指定一个路径替换
// 内容，用来验证转换报告或派生数据在叠加链上被改动时必须拒绝。
bool publishCopiedOverlay(MemorySource &source, const std::string &strPackageId,
                          std::uint64_t u64Version, std::uint64_t u64ParentVersion,
                          std::string *pStrManifestDigestOut = nullptr,
                          const std::string &strTamperPath = std::string(),
                          const std::string &strTamperData = std::string()) {
    const auto iterParent =
        source.m_mapVersions.find(versionKey(strPackageId, u64ParentVersion));
    if (iterParent == source.m_mapVersions.end()) {
        return false;
    }
    MemorySource::VersionEntry overlay;
    overlay.m_strState = "PUBLISHED";
    // 与标注提交一致：同包 source 只写 package_id/version，摘要回退到父版本记录。
    overlay.m_jsSource = {{"package_id", strPackageId},
                          {"version", u64ParentVersion}};
    overlay.m_jsManifest = iterParent->second.m_jsManifest;
    bool bTampered = false;
    for (json &jsEntry : overlay.m_jsManifest["entries"]) {
        const std::string strPath = jsEntry.value("path", std::string());
        const auto iterBlob =
            source.m_mapBlobs.find(blobKey(strPackageId, u64ParentVersion, strPath));
        if (iterBlob == source.m_mapBlobs.end()) {
            return false;
        }
        MemorySource::BlobEntry blob = iterBlob->second;
        if (!strTamperPath.empty() && strPath == strTamperPath) {
            blob.m_strData = strTamperData;
            blob.m_strSha256 = sp::sha256Hex(strTamperData);
            blob.m_strBlobId =
                sp::sha256Hex(strPackageId + "/tamper/" + std::to_string(u64Version) +
                              "/" + strPath)
                    .substr(0, 32);
            jsEntry["blob_id"] = blob.m_strBlobId;
            bTampered = true;
        }
        source.m_mapBlobs[blobKey(strPackageId, u64Version, strPath)] = blob;
        source.m_mapObjects[blob.m_strBlobId] = blob;
    }
    if (!strTamperPath.empty() && !bTampered) {
        return false;
    }
    overlay.m_strManifestDigest = sp::sha256Hex(sp::canonicalJson(overlay.m_jsManifest));
    source.m_mapVersions[versionKey(strPackageId, u64Version)] = overlay;
    if (pStrManifestDigestOut != nullptr) {
        *pStrManifestDigestOut = overlay.m_strManifestDigest;
    }
    return true;
}

json nativeCheckpoint(const std::string &strRunId, std::uint64_t u64Step,
                      const std::string &strInventorySha,
                      const json &jsParent = nullptr) {
    json jsRef = {{"kind", "native_checkpoint"},
                  {"run_id", strRunId},
                  {"attempt_id", "attempt-001"},
                  {"step", u64Step},
                  {"checkpoint_inventory_sha256", strInventorySha},
                  {"parent_comparison_digest",
                   jsParent.is_null() ? json(nullptr) : jsParent}};
    return jsRef;
}

struct Fixture {
    MemorySource m_source;
    std::string m_strRawSha;
    json m_jsInventory;
    json m_jsInventoryRef;
    std::string m_strModelDigest;
    json m_jsRecords;
    json m_jsUsage;

    Fixture() {
        const std::string strRaw = "HDF5-RAW-EPISODE-BYTES";
        m_strRawSha = sp::sha256Hex(strRaw);
        const std::string strOriginalPkg = std::string(32, '1');
        const std::string strDerivedPkg = std::string(32, '2');
        const std::string strInvPkg = std::string(32, '3');

        const auto original = m_source.publish(
            strOriginalPkg, 1, {{"raw/episode_1.hdf5", "raw", strRaw}});

        const std::string strReport = sp::dumpJson(
            {{"schema_version", 1},
             {"provenance",
              {{"hdf5_digest", m_strRawSha},
               {"lerobot_digest", sp::sha256Hex("LEROBOT")},
               {"episode_map", json::array({{{"episode_index", 0},
                                              {"path", "raw/episode_1.hdf5"}}})}}}});
        const std::string strParquet = "PARQUET-DATA-ENTRY";
        const json jsDerivedSource = {{"package_id", strOriginalPkg},
                                      {"version", 1},
                                      {"manifest_digest", original.m_strManifestDigest}};
        const auto derived = m_source.publish(
            strDerivedPkg, 2,
            {{"conversion/report.json", "auxiliary", strReport},
             {"data/chunk-000/episode_000000.parquet", "auxiliary", strParquet}},
            jsDerivedSource);

        const std::string strContext = sp::dumpJson(
            {{"schema_version", 1},
             {"mappings", json::array({{{"source_task", "pick_cup"},
                                        {"task_id", "pick_cup"},
                                        {"scene_id", "table_01"}}})}});
        const std::string strControl = "CONTROL-TELEOP-LOG";
        const std::string strProvenance = sp::dumpJson(
            {{"schema_version", 1},
             {"episode_id", "robot_007/batch-cand-a/attempt-000001"},
             {"collection_batch_id", "batch-cand-a"},
             {"task_id", "pick_cup"},
             {"scene_id", "table_01"},
             {"started_at", "2026-10-14T08:00:00Z"},
             {"recording_status", "saved"},
             {"outcome", "success"},
             {"outcome_source", "operator"},
             {"marked_by", "operator_001"},
             {"marked_at", "2026-10-14T08:02:00Z"},
             {"source_group_id", m_strRawSha},
             {"control",
              {{"mode", "teleop_only"},
               {"coverage", "complete"},
               {"autonomous_intervals", 0},
               {"takeover_count", 0},
               {"evidence_ref", MemorySource::nestedRef("provenance/control-000001.jsonl",
                                                        strControl)}}}});

        m_strModelDigest =
            sp::sha256Hex(sp::canonicalJson(nativeCheckpoint(
                "run-dr02-20261015-001", 1000, std::string(64, '4'))));
        const json jsModel = nativeCheckpoint("run-dr02-20261015-001", 1000,
                                              std::string(64, '4'));
        m_jsRecords = {{"schema_version", 1},
                       {"checkpoint_ref", jsModel},
                       {"consumed_episode_ids",
                        json::array({"robot_007/batch-cand-a/attempt-000001"})},
                       {"consumed_source_group_ids", json::array({m_strRawSha})},
                       {"snapshot_contains_episode_ids", json::array()}};
        const std::string strRecords = sp::dumpJson(m_jsRecords);
        m_jsUsage = {{"schema_version", 1},
                     {"reference_checkpoint_ref", jsModel},
                     {"parent_chain", json::array()},
                     {"runtime_lists",
                      json::array({{{"runtime_id", "trainer-dr02-20261015"},
                                    {"checkpoint_ref", jsModel},
                                    {"records_ref",
                                     MemorySource::nestedRef(
                                         "usage/runtime-20261015.json", strRecords)}}})}};
        const std::string strUsage = sp::dumpJson(m_jsUsage);
        const std::string strDataset = sp::dumpJson(
            {{"schema_version", 1},
             {"dataset_id", "val-dr02-20261015"},
             {"protected_episodes",
              json::array({{{"episode_id", "robot_007/batch-val/attempt-000001"},
                            {"collection_batch_id", "batch-val"},
                            {"source_group_id", std::string(64, 'f')}}})}});
        const std::string strIsolation = sp::dumpJson(
            {{"schema_version", 1},
             {"scope",
              {{"kind", "external_evaluation_scope_v1"},
               {"datasets",
                json::array(
                    {{{"dataset_id", "val-dr02-20261015"},
                      {"dataset_ref",
                       MemorySource::nestedRef("isolation/val-members.json", strDataset)},
                      {"signed_off_by", "data_owner_001"},
                      {"signed_off_at", "2026-10-15T02:30:00Z"},
                      {"unresolved_source_aliases", json::array()},
                      {"protected_episodes",
                       json::array({{{"episode_id", "robot_007/batch-val/attempt-000001"},
                                     {"collection_batch_id", "batch-val"},
                                     {"source_group_id", std::string(64, 'f')}}})}}})}}}});

        m_jsInventory = {
            {"schema_version", 1},
            {"inventory_id", "inv-dr02-20261015-001"},
            {"observed_at", "2026-10-15T03:00:00Z"},
            {"scope",
             {{"kind", "explicit_episode_scope_v1"},
              {"description", "candidate batch"},
              {"collection_batches", json::array({"batch-cand-a"})},
              {"source_groups", json::array({m_strRawSha})},
              {"episode_count", 1},
              {"unresolved_source_aliases", json::array()}}},
            {"reference_model_ref", jsModel},
            {"context_mapping_ref",
             MemorySource::nestedRef("source/task-scene-map.json", strContext)},
            {"episodes",
             json::array(
                 {{{"episode_id", "robot_007/batch-cand-a/attempt-000001"},
                   {"task_id", "pick_cup"},
                   {"scene_id", "table_01"},
                   {"collection_batch_id", "batch-cand-a"},
                   {"source_group_id", m_strRawSha},
                   {"started_at", "2026-10-14T08:00:00Z"},
                   {"original",
                    {{"package_id", strOriginalPkg},
                     {"version", 1},
                     {"manifest_digest", original.m_strManifestDigest},
                     {"path", "raw/episode_1.hdf5"},
                     {"sha256", m_strRawSha}}},
                   {"derived",
                    {{"package_id", strDerivedPkg},
                     {"version", 2},
                     {"manifest_digest", derived.m_strManifestDigest},
                     {"episode_index", 0},
                     {"data_entry_ref",
                      MemorySource::nestedRef("data/chunk-000/episode_000000.parquet",
                                              strParquet)}}},
                   {"provenance_ref",
                    MemorySource::nestedRef("provenance/attempt-000001.json",
                                            strProvenance)}}})},
            {"actual_use_ref", MemorySource::nestedRef("usage/data-usage.json", strUsage)},
            {"isolation_ref",
             MemorySource::nestedRef("isolation/protected.json", strIsolation)}};

        const std::string strInventory = sp::dumpJson(m_jsInventory);
        const auto inventory = m_source.publish(
            strInvPkg, 5,
            {{"inventory.json", "auxiliary", strInventory},
             {"source/task-scene-map.json", "auxiliary", strContext},
             {"provenance/attempt-000001.json", "auxiliary", strProvenance},
             {"provenance/control-000001.jsonl", "auxiliary", strControl},
             {"usage/data-usage.json", "auxiliary", strUsage},
             {"usage/runtime-20261015.json", "auxiliary", strRecords},
             {"isolation/protected.json", "auxiliary", strIsolation},
             {"isolation/val-members.json", "auxiliary", strDataset}});
        m_jsInventoryRef = MemorySource::fullRef(inventory, "inventory.json", strInventory);

        m_source.m_mapSplits["batch/batch-cand-a"] = "train";
        m_source.m_mapSplits["source/" + m_strRawSha] = "train";
    }

    bool replaceBlob(const std::string &strPath, const std::string &strData) {
        const std::string strPkg = m_jsInventoryRef.value("package_id", std::string());
        const std::uint64_t u64Version =
            m_jsInventoryRef.value("version", std::uint64_t{0});
        auto iterBlob = m_source.m_mapBlobs.find(blobKey(strPkg, u64Version, strPath));
        if (iterBlob == m_source.m_mapBlobs.end()) {
            return false;
        }
        iterBlob->second.m_strData = strData;
        iterBlob->second.m_strSha256 = sp::sha256Hex(strData);
        m_source.m_mapObjects[iterBlob->second.m_strBlobId] = iterBlob->second;
        return true;
    }

    bool repinDerived(const std::string &strPackageId, std::uint64_t u64Version,
                      const std::string &strManifestDigest) {
        json &jsDerived = m_jsInventory["episodes"][0]["derived"];
        jsDerived["package_id"] = strPackageId;
        jsDerived["version"] = u64Version;
        jsDerived["manifest_digest"] = strManifestDigest;
        const std::string strInventory = sp::dumpJson(m_jsInventory);
        if (!replaceBlob("inventory.json", strInventory)) {
            return false;
        }
        m_jsInventoryRef["sha256"] = sp::sha256Hex(strInventory);
        return true;
    }

    PreparedEvidence prepareWithUsage(const json &jsUsageIn, const json &jsRecordsIn) {
        json jsUsage = jsUsageIn;
        const std::string strRecords = sp::dumpJson(jsRecordsIn);
        if (jsUsage["runtime_lists"].is_array() && !jsUsage["runtime_lists"].empty() &&
            jsUsage["runtime_lists"][0].is_object() &&
            jsUsage["runtime_lists"][0].contains("records_ref")) {
            jsUsage["runtime_lists"][0]["records_ref"]["sha256"] =
                sp::sha256Hex(strRecords);
        }
        const std::string strUsage = sp::dumpJson(jsUsage);
        if (!replaceBlob("usage/runtime-20261015.json", strRecords) ||
            !replaceBlob("usage/data-usage.json", strUsage)) {
            return PreparedEvidence{};
        }
        json jsInventory = m_jsInventory;
        jsInventory["actual_use_ref"]["sha256"] = sp::sha256Hex(strUsage);
        const std::string strInventory = sp::dumpJson(jsInventory);
        if (!replaceBlob("inventory.json", strInventory)) {
            return PreparedEvidence{};
        }
        m_jsInventoryRef["sha256"] = sp::sha256Hex(strInventory);
        return prepareActiveLearningEvidenceRecord("proj1", "inventory", m_jsInventoryRef,
                                                   m_source);
    }
};

// 类型化结果夹具：真实固定包/Manifest/Blob、真实 SHA-256 与可实际读取的嵌套字节。
struct TypedFixture {
    Fixture m_fixture;
    std::string m_strPkg = std::string(32, 'c');
    std::string m_strEpisodeId;
    json m_jsIdentity;
    json m_jsTopAnnotation;
    json m_jsTopQuality;
    json m_jsTopTraining;
    json m_jsTopValidation;
    json m_jsTopValidationAudit;
    json m_jsTopValidationMissingRef;
    json m_jsTopWrongType;
    json m_jsTopBadAnnotation;
    json m_jsTopBadQuality;
    json m_jsTopSnapshotOnly;
    json m_jsTopRunScope;
    json m_jsTopWrongScene;

    TypedFixture() {
        const json &jsEpisode = m_fixture.m_jsInventory["episodes"][0];
        const json &jsDerived = jsEpisode["derived"];
        m_strEpisodeId = jsEpisode.value("episode_id", std::string());
        m_jsIdentity = {{"episode_id", m_strEpisodeId},
                        {"package_id", jsDerived.value("package_id", std::string())},
                        {"episode_index",
                         jsDerived.value("episode_index", std::uint64_t{0})},
                        {"annotation_version", jsDerived.value("version", std::uint64_t{0})},
                        {"annotation_digest", std::string(64, 'e')}};
        const std::string strStamp = "2026-11-25T13:30:00Z";

        json jsAnnotation = m_jsIdentity;
        jsAnnotation["schema_version"] = 1;
        jsAnnotation["submitted_by"] = "annotator";
        jsAnnotation["submitted_at"] = strStamp;
        const std::string strAnnotation = sp::dumpJson(jsAnnotation);

        json jsQc = m_jsIdentity;
        jsQc["schema_version"] = 1;
        jsQc["decision"] = "PASS";
        const std::string strQc = sp::dumpJson(jsQc);
        const std::string strQcSha = sp::sha256Hex(strQc);

        json jsReview = m_jsIdentity;
        jsReview["schema_version"] = 1;
        jsReview["decision"] = "APPROVE";
        jsReview["reviewed_by"] = "reviewer";
        jsReview["reviewed_at"] = strStamp;
        jsReview["qc_sha256"] = strQcSha;
        const std::string strReview = sp::dumpJson(jsReview);

        const json jsUsageAnnotationRef = {
            {"kind", "annotation"},
            {"id", jsDerived.value("package_id", std::string())},
            {"version", jsDerived.value("version", std::uint64_t{0})},
            {"episode_index", jsDerived.value("episode_index", std::uint64_t{0})},
            {"digest", std::string(64, 'e')}};
        json jsUsage = {
            {"schema_version", 1},
            {"run_id", "training-after-plan"},
            {"attempt_id", "attempt-01"},
            {"snapshot_id", "snapshot-after-plan"},
            {"scope", "CHECKPOINT"},
            {"through_step", 1200},
            {"checkpoint_inventory_sha256", std::string(64, 'f')},
            {"coverage", "partial"},
            {"coverage_reason", "仅回传已落盘的训练消费事件"},
            {"inherited_usage_refs",
             json::array({{{"kind", "run"}, {"id", "prior-run"}},
                          {{"kind", "checkpoint"},
                           {"run_id", "prior-run"},
                           {"attempt_id", "attempt-00"},
                           {"step", 500},
                           {"digest", std::string(64, 'a')}}})},
            {"items",
             json::array(
                 {{{"episode_id", m_strEpisodeId},
                   {"split", "train"},
                   {"sampling_exposures", 3},
                   {"input_roles", json::array({"OBSERVATION"})},
                   {"exclusions", json::array()},
                   {"snapshot_evidence_file", "evidence/a01.json"},
                   {"effective_windows",
                    {{"source_frame_starts",
                      json::array({{{"start", 0}, {"end_inclusive", 50}}})},
                     {"horizon", 50}}},
                   {"distinct_windows_consumed", 51},
                   {"annotation_ref", jsUsageAnnotationRef}},
                  {{"episode_id", "validation-only"},
                   {"split", "val"},
                   {"sampling_exposures", 1},
                   {"input_roles", json::array({"OBSERVATION"})},
                   {"exclusions", json::array()}},
                  {{"episode_ref",
                    {{"kind", "derived_episode"},
                     {"id", "derived-test-only"},
                     {"version", 2},
                     {"episode_index", 7},
                     {"digest", std::string(64, 'd')}}},
                   {"split", "test"},
                   {"input_roles", json::array({"OBSERVATION"})}}})}};
        const std::string strUsage = sp::dumpJson(jsUsage);

        const json jsFeedback = {
            {"schema_version", 1},
            {"feedback_id", "feedback-typed-001"},
            {"revision", 1},
            {"source_kind", "offline_validation"},
            {"dataset_role", "validation"},
            {"produced_by", "offline-evaluator"},
            {"producer_version", "eval-typed-001"},
            {"produced_at", strStamp},
            {"evaluation_id", "eval-typed-001"},
            {"model_ref",
             {{"kind", "native_checkpoint"},
              {"run_id", "run-typed-001"},
              {"attempt_id", "attempt-001"},
              {"step", 1000},
              {"checkpoint_inventory_sha256", std::string(64, '4')}}},
            {"model_evidence_refs",
             json::array({MemorySource::nestedRef("source/run-record.json", "RUN-RECORD")})},
            {"data_ref",
             {{"snapshot_id", "snapshot-typed-001"},
              {"snapshot_sha256", std::string(64, '1')},
              {"splits_sha256", std::string(64, '2')},
              {"split", "val"},
              {"members_ref",
               MemorySource::nestedRef("source/val-window-list.json", "VAL-WINDOW-LIST")}}},
            {"evaluation_config_ref",
             MemorySource::nestedRef("source/evaluation.json", "EVAL-CONFIG")},
            {"context_mapping_ref",
             MemorySource::nestedRef("source/task-scene-map.json", "TASK-SCENE-MAP")},
            {"groups",
             json::array(
                 {{{"task_id", "pick_cup"},
                   {"scene_id", "table_01"},
                   {"sample_counts", {{"episodes", 1}, {"windows", 12}}},
                   {"metrics", json::array()},
                   {"case_refs", json::array()},
                   {"case_gap_reason", "cases stay in the validation list"},
                   {"source_report_refs",
                    json::array({MemorySource::nestedRef("source/by-task-scene.json",
                                                         "BY-TASK-SCENE")})}}})},
            {"gaps", json::array()},
            {"exclusions", json::array()}};
        const std::string strFeedback = sp::dumpJson(jsFeedback);
        json jsAuditFeedback = jsFeedback;
        jsAuditFeedback["dataset_role"] = "independent_test";
        jsAuditFeedback["data_ref"]["split"] = "test";
        const std::string strAuditFeedback = sp::dumpJson(jsAuditFeedback);
        json jsMissingRefFeedback = jsFeedback;
        jsMissingRefFeedback["groups"][0]["source_report_refs"] = json::array(
            {MemorySource::nestedRef("source/missing-by-task-scene.json", "MISSING")});
        const std::string strMissingRefFeedback = sp::dumpJson(jsMissingRefFeedback);

        const json jsAnnotationRef =
            MemorySource::nestedRef("evidence/annotation.json", strAnnotation);
        const json jsQcRef = MemorySource::nestedRef("evidence/qc.json", strQc);
        const json jsReviewRef =
            MemorySource::nestedRef("evidence/review.json", strReview);
        const json jsUsageRef = MemorySource::nestedRef("evidence/usage.json", strUsage);
        const json jsFeedbackRef =
            MemorySource::nestedRef("evidence/feedback.json", strFeedback);
        const json jsAuditFeedbackRef =
            MemorySource::nestedRef("evidence/feedback-audit.json", strAuditFeedback);
        const json jsMissingRefFeedbackRef = MemorySource::nestedRef(
            "evidence/feedback-missing-ref.json", strMissingRefFeedback);

        const auto fnEnvelope = [&strStamp](const std::string &strKind,
                                            const json &jsBody) {
            json jsEnvelope = {{"schema_version", 1},
                               {"result_type", strKind},
                               {"result_id", "outcome-" + strKind},
                               {"revision", 1},
                               {"plan_id", "al-plan-20261015-001"},
                               {"plan_revision", 1},
                               {"produced_by", "test-result-exporter"},
                               {"producer_version", "1"},
                               {"produced_at", strStamp},
                               {"task_id", "pick_cup"},
                               {"scene_id", "table_01"}};
            if (jsBody.is_object()) {
                for (auto iter = jsBody.begin(); iter != jsBody.end(); ++iter) {
                    jsEnvelope[iter.key()] = iter.value();
                }
            }
            return jsEnvelope;
        };

        const std::string strTopAnnotation = sp::dumpJson(fnEnvelope(
            "annotation", {{"episode_id", m_strEpisodeId}, {"annotation_ref", jsAnnotationRef}}));
        const std::string strTopQuality = sp::dumpJson(fnEnvelope(
            "quality", {{"episode_id", m_strEpisodeId},
                        {"qc_ref", jsQcRef},
                        {"review_ref", jsReviewRef}}));
        const std::string strTopTraining =
            sp::dumpJson(fnEnvelope("training", {{"usage_ref", jsUsageRef}}));
        const std::string strTopValidation =
            sp::dumpJson(fnEnvelope("validation", {{"feedback_ref", jsFeedbackRef}}));
        const std::string strTopValidationAudit =
            sp::dumpJson(fnEnvelope("validation", {{"feedback_ref", jsAuditFeedbackRef}}));
        const std::string strTopValidationMissingRef = sp::dumpJson(
            fnEnvelope("validation", {{"feedback_ref", jsMissingRefFeedbackRef}}));

        json jsBadAnnotation = jsAnnotation;
        jsBadAnnotation.erase("annotation_digest");
        const std::string strBadAnnotation = sp::dumpJson(jsBadAnnotation);
        const std::string strTopBadAnnotation = sp::dumpJson(fnEnvelope(
            "annotation",
            {{"episode_id", m_strEpisodeId},
             {"annotation_ref",
              MemorySource::nestedRef("evidence/annotation-bad.json", strBadAnnotation)}}));

        json jsBadReview = jsReview;
        jsBadReview["qc_sha256"] = std::string(64, '0');
        const std::string strBadReview = sp::dumpJson(jsBadReview);
        const std::string strTopBadQuality = sp::dumpJson(fnEnvelope(
            "quality", {{"episode_id", m_strEpisodeId},
                        {"qc_ref", jsQcRef},
                        {"review_ref",
                         MemorySource::nestedRef("evidence/review-bad-qc.json",
                                                 strBadReview)}}));

        const std::string strSnapshotOnly = sp::dumpJson(
            {{"schema_version", 1},
             {"snapshot_id", "snapshot-only"},
             {"snapshot_contains", json::array({m_strEpisodeId})}});
        const std::string strTopSnapshotOnly = sp::dumpJson(fnEnvelope(
            "training",
            {{"usage_ref",
              MemorySource::nestedRef("evidence/snapshot-only.json", strSnapshotOnly)}}));

        json jsRunScope = jsUsage;
        jsRunScope["scope"] = "RUN";
        const std::string strRunScope = sp::dumpJson(jsRunScope);
        const std::string strTopRunScope = sp::dumpJson(fnEnvelope(
            "training",
            {{"usage_ref",
              MemorySource::nestedRef("evidence/usage-run-scope.json", strRunScope)}}));

        const std::string strTopWrongType = sp::dumpJson(fnEnvelope(
            "quality", {{"episode_id", m_strEpisodeId}, {"annotation_ref", jsAnnotationRef}}));
        const std::string strTopWrongScene = sp::dumpJson(fnEnvelope(
            "validation",
            {{"scene_id", "wrong-scene"}, {"feedback_ref", jsFeedbackRef}}));

        const auto published = m_fixture.m_source.publish(
            m_strPkg, 1,
            {{"evidence/annotation.json", "auxiliary", strAnnotation},
             {"evidence/annotation-bad.json", "auxiliary", strBadAnnotation},
             {"evidence/qc.json", "auxiliary", strQc},
             {"evidence/review.json", "auxiliary", strReview},
             {"evidence/review-bad-qc.json", "auxiliary", strBadReview},
             {"evidence/usage.json", "auxiliary", strUsage},
             {"evidence/usage-run-scope.json", "auxiliary", strRunScope},
             {"evidence/snapshot-only.json", "auxiliary", strSnapshotOnly},
             {"evidence/feedback.json", "auxiliary", strFeedback},
             {"evidence/feedback-audit.json", "auxiliary", strAuditFeedback},
             {"evidence/feedback-missing-ref.json", "auxiliary", strMissingRefFeedback},
             {"source/run-record.json", "auxiliary", "RUN-RECORD"},
             {"source/val-window-list.json", "auxiliary", "VAL-WINDOW-LIST"},
             {"source/evaluation.json", "auxiliary", "EVAL-CONFIG"},
             {"source/task-scene-map.json", "auxiliary", "TASK-SCENE-MAP"},
             {"source/by-task-scene.json", "auxiliary", "BY-TASK-SCENE"},
             {"annotation.json", "auxiliary", strTopAnnotation},
             {"quality.json", "auxiliary", strTopQuality},
             {"training.json", "auxiliary", strTopTraining},
             {"validation.json", "auxiliary", strTopValidation},
             {"validation-audit.json", "auxiliary", strTopValidationAudit},
             {"validation-missing-ref.json", "auxiliary", strTopValidationMissingRef},
             {"annotation-wrong-type.json", "auxiliary", strTopWrongType},
             {"annotation-bad.json", "auxiliary", strTopBadAnnotation},
             {"quality-bad-qc.json", "auxiliary", strTopBadQuality},
             {"training-snapshot-only.json", "auxiliary", strTopSnapshotOnly},
             {"training-run-scope.json", "auxiliary", strTopRunScope},
             {"validation-wrong-scene.json", "auxiliary", strTopWrongScene}});

        m_jsTopAnnotation = MemorySource::fullRef(published, "annotation.json", strTopAnnotation);
        m_jsTopQuality = MemorySource::fullRef(published, "quality.json", strTopQuality);
        m_jsTopTraining = MemorySource::fullRef(published, "training.json", strTopTraining);
        m_jsTopValidation =
            MemorySource::fullRef(published, "validation.json", strTopValidation);
        m_jsTopValidationAudit =
            MemorySource::fullRef(published, "validation-audit.json", strTopValidationAudit);
        m_jsTopValidationMissingRef = MemorySource::fullRef(
            published, "validation-missing-ref.json", strTopValidationMissingRef);
        m_jsTopWrongType =
            MemorySource::fullRef(published, "annotation-wrong-type.json", strTopWrongType);
        m_jsTopBadAnnotation =
            MemorySource::fullRef(published, "annotation-bad.json", strTopBadAnnotation);
        m_jsTopBadQuality =
            MemorySource::fullRef(published, "quality-bad-qc.json", strTopBadQuality);
        m_jsTopSnapshotOnly = MemorySource::fullRef(published, "training-snapshot-only.json",
                                                    strTopSnapshotOnly);
        m_jsTopRunScope =
            MemorySource::fullRef(published, "training-run-scope.json", strTopRunScope);
        m_jsTopWrongScene = MemorySource::fullRef(published, "validation-wrong-scene.json",
                                                  strTopWrongScene);
    }

    PreparedEvidence prepare(const std::string &strKind, const json &jsRef) {
        return prepareActiveLearningEvidenceRecord("proj1", strKind, jsRef,
                                                   m_fixture.m_source);
    }
};

void testInventoryClosure() {
    Fixture fixture;
    PreparedEvidence prepared = prepareActiveLearningEvidenceRecord(
        "proj1", "inventory", fixture.m_jsInventoryRef, fixture.m_source);
    check(prepared.m_bOk, "inventory: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsRecord = prepared.m_jsRecord;
    const json &jsSelection = jsRecord["selection_input"];
    if (!jsSelection.value("inventory_complete", false)) {
        std::cerr << "  selection gaps=" << sp::dumpJson(jsSelection["inventory_gaps"])
                  << " episodes=" << sp::dumpJson(jsRecord["episodes"]) << "\n";
    }
    check(jsSelection.value("inventory_complete", false), "inventory: scan complete");
    check(jsSelection.value("isolation_complete", false), "inventory: isolation complete");
    check(jsSelection.value("usage_complete", false), "inventory: usage complete");
    check(jsSelection["episodes"].size() == 1, "inventory: one selection episode");
    check(jsSelection["episodes"][0].value("source_group_id", std::string()) ==
              fixture.m_strRawSha,
          "inventory: canonical source id is raw sha");
    check(jsSelection["consumed_episode_ids"].size() == 1,
          "inventory: usage consumed episode");
    check(jsSelection["protected_episodes"].size() == 1,
          "inventory: external protected member");
    const json &jsDatasetRef = jsRecord["isolation"]["datasets"][0]["dataset_ref"];
    check(jsDatasetRef.contains("package_id") && jsDatasetRef.contains("version") &&
              jsDatasetRef.contains("manifest_digest") && jsDatasetRef.contains("path") &&
              jsDatasetRef.contains("sha256"),
          "inventory: full normalized dataset_ref stored for workflow linking");
    check(jsRecord["isolation"]["datasets"][0].value("membership_source", std::string()) ==
              "signed_off_summary_exact",
          "inventory: signed-off summary exactly matches pinned dataset doc");
    check(prepared.m_jsGuards.value("complete", false), "inventory: guards complete");
    check(prepared.m_jsGuards["objects"].is_array() &&
              !prepared.m_jsGuards["objects"].empty(),
          "inventory: object guards present");

    std::string strReason;
    check(activeLearningEvidenceGuardsCurrent("proj1", prepared.m_jsGuards, fixture.m_source,
                                              strReason),
          "inventory: guards current");

    fixture.m_source.m_mapSplits["batch/batch-cand-a"] = "val";
    check(!activeLearningEvidenceGuardsCurrent("proj1", prepared.m_jsGuards,
                                               fixture.m_source, strReason),
          "inventory: split change invalidates guards");
    fixture.m_source.m_mapSplits["batch/batch-cand-a"] = "train";

    auto iterVersion = fixture.m_source.m_mapVersions.find(versionKey(std::string(32, '2'), 2));
    check(iterVersion != fixture.m_source.m_mapVersions.end(), "inventory: derived version exists");
    if (iterVersion != fixture.m_source.m_mapVersions.end()) {
        iterVersion->second.m_strState = "DELETED";
        check(!activeLearningEvidenceGuardsCurrent("proj1", prepared.m_jsGuards,
                                                   fixture.m_source, strReason),
              "inventory: derived package state invalidates guards");
        iterVersion->second.m_strState = "PUBLISHED";
    }
}

void testInventoryAnnotationOverlayChain() {
    Fixture fixture;
    const std::string strDerivedPkg(32, '2');
    std::string strOverlayDigest;
    check(publishCopiedOverlay(fixture.m_source, strDerivedPkg, 3, 2, &strOverlayDigest),
          "overlay: publish same-package version");
    check(fixture.repinDerived(strDerivedPkg, 3, strOverlayDigest),
          "overlay: repin inventory to annotation version");

    PreparedEvidence prepared = prepareActiveLearningEvidenceRecord(
        "proj1", "inventory", fixture.m_jsInventoryRef, fixture.m_source);
    check(prepared.m_bOk, "overlay: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    check(prepared.m_jsRecord["selection_input"].value("inventory_complete", false),
          "overlay: fixed source chain accepted");
    check(prepared.m_jsRecord["selection_input"]["episodes"].size() == 1,
          "overlay: derived episode remains selectable");

    bool bSawOverlay = false;
    bool bSawParent = false;
    bool bSawOriginal = false;
    for (const json &jsPackage : prepared.m_jsGuards["packages"]) {
        const std::string strPackage = jsPackage.value("package_id", std::string());
        const std::uint64_t u64Version = jsPackage.value("version", std::uint64_t{0});
        if (strPackage == strDerivedPkg && u64Version == 3) {
            bSawOverlay = true;
        }
        if (strPackage == strDerivedPkg && u64Version == 2) {
            bSawParent = true;
        }
        if (strPackage == std::string(32, '1') && u64Version == 1) {
            bSawOriginal = true;
        }
    }
    check(bSawOverlay && bSawParent && bSawOriginal,
          "overlay: all visited parent versions guarded");
}

void testInventoryAnnotationOverlayReportTamper() {
    Fixture fixture;
    const std::string strDerivedPkg(32, '2');
    const std::string strReportPath = "conversion/report.json";
    std::string strOverlayDigest;
    check(publishCopiedOverlay(fixture.m_source, strDerivedPkg, 3, 2, &strOverlayDigest),
          "overlay tamper: publish parent overlay");
    const auto iterReport =
        fixture.m_source.m_mapBlobs.find(blobKey(strDerivedPkg, 2, strReportPath));
    check(iterReport != fixture.m_source.m_mapBlobs.end(),
          "overlay tamper: base conversion report exists");
    if (iterReport == fixture.m_source.m_mapBlobs.end()) {
        return;
    }
    const std::string strTamperedReport = iterReport->second.m_strData + "\n";
    std::string strTamperedDigest;
    check(publishCopiedOverlay(fixture.m_source, strDerivedPkg, 4, 3,
                               &strTamperedDigest, strReportPath, strTamperedReport),
          "overlay tamper: publish changed conversion report");
    check(fixture.repinDerived(strDerivedPkg, 4, strTamperedDigest),
          "overlay tamper: repin inventory to tampered version");

    PreparedEvidence prepared = prepareActiveLearningEvidenceRecord(
        "proj1", "inventory", fixture.m_jsInventoryRef, fixture.m_source);
    check(prepared.m_bOk, "overlay tamper: prepare returns per-item classification");
    if (!prepared.m_bOk) {
        return;
    }
    check(!prepared.m_jsRecord["selection_input"].value("inventory_complete", true),
          "overlay tamper: changed report breaks inventory");
    check(prepared.m_jsRecord["episodes"].size() == 1 &&
              hasString(prepared.m_jsRecord["episodes"][0]["gaps"],
                        "derived_conversion_report_changed"),
          "overlay tamper: explicit changed report gap");
}

void testUsageRequiresExplicitReferenceParentDigest() {
    Fixture fixture;
    json jsUsage = fixture.m_jsUsage;
    jsUsage["reference_checkpoint_ref"].erase("parent_comparison_digest");
    PreparedEvidence prepared = fixture.prepareWithUsage(jsUsage, fixture.m_jsRecords);
    check(prepared.m_bOk, "usage parent digest: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(!prepared.m_jsRecord["selection_input"].value("usage_complete", true),
          "usage parent digest: missing reference parent digest is incomplete");
    check(hasString(prepared.m_jsRecord["usage"]["gaps"],
                    "actual_use_reference_parent_digest_missing"),
          "usage parent digest: explicit gap");
    check(prepared.m_jsRecord["selection_input"]["consumed_episode_ids"].size() == 1 &&
              prepared.m_jsRecord["selection_input"]["consumed_source_group_ids"].size() == 1,
          "usage parent digest: explicit hits preserved");
}

void testUsageRequiresExplicitRootNull() {
    Fixture fixture;
    json jsUsage = fixture.m_jsUsage;
    json jsParent = nativeCheckpoint("run-dr02-20261014-001", 500, std::string(64, '5'));
    jsParent.erase("parent_comparison_digest");
    const std::string strParentDigest = sp::sha256Hex(sp::canonicalJson(
        json{{"kind", "native_checkpoint"},
             {"run_id", "run-dr02-20261014-001"},
             {"attempt_id", "attempt-001"},
             {"step", 500},
             {"checkpoint_inventory_sha256", std::string(64, '5')}}));
    jsUsage["parent_chain"] = json::array({jsParent});
    jsUsage["reference_checkpoint_ref"]["parent_comparison_digest"] = strParentDigest;
    PreparedEvidence prepared = fixture.prepareWithUsage(jsUsage, fixture.m_jsRecords);
    check(prepared.m_bOk, "usage root null: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(!prepared.m_jsRecord["selection_input"].value("usage_complete", true),
          "usage root null: missing root parent digest is incomplete");
    check(hasString(prepared.m_jsRecord["usage"]["gaps"],
                    "actual_use_parent_chain_parent_digest_missing"),
          "usage root null: explicit gap");
}

void testUsageCanonicalSourceGroup() {
    Fixture fixture;
    json jsRecords = fixture.m_jsRecords;
    jsRecords["consumed_source_group_ids"] = json::array({"not-a-canonical-sha"});
    PreparedEvidence prepared = fixture.prepareWithUsage(fixture.m_jsUsage, jsRecords);
    check(prepared.m_bOk, "usage source id: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(!prepared.m_jsRecord["selection_input"].value("usage_complete", true),
          "usage source id: non-canonical source hit is incomplete");
    check(hasString(prepared.m_jsRecord["usage"]["gaps"],
                    "actual_use_consumed_source_group_not_canonical"),
          "usage source id: explicit gap");
    check(prepared.m_jsRecord["selection_input"]["consumed_episode_ids"].size() == 1,
          "usage source id: valid episode hits preserved");
    check(prepared.m_jsRecord["selection_input"]["consumed_source_group_ids"].empty(),
          "usage source id: invalid source hits dropped");
}

void testSourceGroupMismatch() {
    Fixture fixture;
    json jsInventory = fixture.m_jsInventory;
    jsInventory["episodes"][0]["source_group_id"] = std::string(64, 'e');
    jsInventory["scope"]["source_groups"] = json::array({std::string(64, 'e')});
    const std::string strInventory = sp::dumpJson(jsInventory);
    json jsRef = fixture.m_jsInventoryRef;
    auto iterBlob = fixture.m_source.m_mapBlobs.find(
        blobKey(jsRef.value("package_id", std::string()), jsRef.value("version", std::uint64_t{0}),
                "inventory.json"));
    check(iterBlob != fixture.m_source.m_mapBlobs.end(), "mismatch: inventory blob exists");
    if (iterBlob == fixture.m_source.m_mapBlobs.end()) {
        return;
    }
    iterBlob->second.m_strData = strInventory;
    iterBlob->second.m_strSha256 = sp::sha256Hex(strInventory);
    jsRef["sha256"] = iterBlob->second.m_strSha256;
    PreparedEvidence prepared = prepareActiveLearningEvidenceRecord(
        "proj1", "inventory", jsRef, fixture.m_source);
    check(prepared.m_bOk, "mismatch: prepare still returns per-item classification");
    if (!prepared.m_bOk) {
        return;
    }
    check(!prepared.m_jsRecord["selection_input"].value("inventory_complete", true),
          "mismatch: arbitrary source group breaks coverage");
    check(prepared.m_jsRecord["selection_input"]["episodes"].empty(),
          "mismatch: conflicted episode not selection-ready");
}

void testIsolationMembershipMismatch() {
    Fixture fixture;
    const json jsTupleA = {{"episode_id", "robot_007/batch-val/attempt-000001"},
                           {"collection_batch_id", "batch-val"},
                           {"source_group_id", std::string(64, 'f')}};
    const json jsTupleB = {{"episode_id", "robot_007/batch-val/attempt-000002"},
                           {"collection_batch_id", "batch-val"},
                           {"source_group_id", std::string(64, 'e')}};
    const std::string strDataset = sp::dumpJson(
        {{"schema_version", 1},
         {"protected_episodes", json::array({jsTupleA, jsTupleB})}});
    const std::string strIsolation = sp::dumpJson(
        {{"schema_version", 1},
         {"scope",
          {{"kind", "external_evaluation_scope_v1"},
           {"datasets",
            json::array(
                {{{"dataset_id", "val-dr02-20261015"},
                  {"dataset_ref",
                   MemorySource::nestedRef("isolation/val-members.json", strDataset)},
                  {"signed_off_by", "data_owner_001"},
                  {"signed_off_at", "2026-10-15T02:30:00Z"},
                  {"unresolved_source_aliases", json::array()},
                  {"protected_episodes", json::array({jsTupleA})}}})}}}});
    json jsInventory = fixture.m_jsInventory;
    jsInventory["isolation_ref"]["sha256"] = sp::sha256Hex(strIsolation);
    const std::string strInventory = sp::dumpJson(jsInventory);
    const std::string strPkg = fixture.m_jsInventoryRef.value("package_id", std::string());
    const std::uint64_t u64Version =
        fixture.m_jsInventoryRef.value("version", std::uint64_t{0});
    const auto fnReplace = [&fixture, &strPkg,
                            u64Version](const std::string &strPath,
                                        const std::string &strData) {
        auto iterBlob =
            fixture.m_source.m_mapBlobs.find(blobKey(strPkg, u64Version, strPath));
        if (iterBlob == fixture.m_source.m_mapBlobs.end()) {
            return false;
        }
        iterBlob->second.m_strData = strData;
        iterBlob->second.m_strSha256 = sp::sha256Hex(strData);
        fixture.m_source.m_mapObjects[iterBlob->second.m_strBlobId] = iterBlob->second;
        return true;
    };
    check(fnReplace("isolation/val-members.json", strDataset),
          "mismatch: dataset blob exists");
    check(fnReplace("isolation/protected.json", strIsolation),
          "mismatch: isolation blob exists");
    check(fnReplace("inventory.json", strInventory), "mismatch: inventory blob exists");
    fixture.m_jsInventoryRef["sha256"] = sp::sha256Hex(strInventory);
    PreparedEvidence prepared = prepareActiveLearningEvidenceRecord(
        "proj1", "inventory", fixture.m_jsInventoryRef, fixture.m_source);
    check(prepared.m_bOk, "mismatch: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(!prepared.m_jsRecord["selection_input"].value("isolation_complete", true),
          "mismatch: subset signed-off summary fails closed");
    bool bGap = false;
    for (const json &jsGap : prepared.m_jsRecord["isolation"]["gaps"]) {
        if (jsGap.is_string() &&
            jsGap.get<std::string>() == "isolation_membership_summary_mismatch") {
            bGap = true;
        }
    }
    check(bGap, "mismatch: explicit membership mismatch gap");
}

void testFeedbackPlannable() {
    MemorySource source;
    const std::string strFeedbackPkg = std::string(32, '6');
    const std::string strRunRef = "RUN-RECORD";
    const std::string strMembers = "VAL-WINDOW-LIST";
    const std::string strEval = "EVAL-CONFIG";
    const std::string strMap = "TASK-SCENE-MAP";
    const std::string strReport = "BY-TASK-SCENE";
    const json jsFeedback = {
        {"schema_version", 1},
        {"feedback_id", "feedback-eval-dr02-20261015-001"},
        {"revision", 1},
        {"source_kind", "offline_validation"},
        {"dataset_role", "validation"},
        {"produced_by", "offline-evaluator"},
        {"producer_version", "eval-dr02-reviewed-001"},
        {"produced_at", "2026-10-15T02:00:00Z"},
        {"evaluation_id", "eval-dr02-20261015-001"},
        {"model_ref",
         {{"kind", "native_checkpoint"},
          {"run_id", "run-dr02-20261015-001"},
          {"attempt_id", "attempt-001"},
          {"step", 1000},
          {"checkpoint_inventory_sha256", std::string(64, '4')}}},
        {"model_evidence_refs",
         json::array({MemorySource::nestedRef("source/run-record.json", strRunRef)})},
        {"data_ref",
         {{"snapshot_id", "snapshot-dr02-20261015-001"},
          {"snapshot_sha256", std::string(64, '1')},
          {"splits_sha256", std::string(64, '2')},
          {"split", "val"},
          {"members_ref", MemorySource::nestedRef("source/val-window-list.json", strMembers)}}},
        {"evaluation_config_ref",
         MemorySource::nestedRef("source/evaluation.json", strEval)},
        {"context_mapping_ref", MemorySource::nestedRef("source/task-scene-map.json", strMap)},
        {"groups",
         json::array(
             {{{"task_id", "pick_cup"},
               {"scene_id", "table_01"},
               {"sample_counts", {{"episodes", 8}, {"windows", 408}}},
               {"metrics", json::array()},
               {"case_refs", json::array()},
               {"case_gap_reason", "cases stay in the validation list"},
               {"source_report_refs",
                json::array({MemorySource::nestedRef("source/by-task-scene.json", strReport)})}}})},
        {"gaps", json::array()},
        {"exclusions", json::array()}};
    const std::string strFeedback = sp::dumpJson(jsFeedback);
    const auto published = source.publish(
        strFeedbackPkg, 1,
        {{"feedback.json", "auxiliary", strFeedback},
         {"source/run-record.json", "auxiliary", strRunRef},
         {"source/val-window-list.json", "auxiliary", strMembers},
         {"source/evaluation.json", "auxiliary", strEval},
         {"source/task-scene-map.json", "auxiliary", strMap},
         {"source/by-task-scene.json", "auxiliary", strReport}});
    const json jsRef =
        MemorySource::fullRef(published, "feedback.json", strFeedback);
    PreparedEvidence prepared = prepareActiveLearningEvidenceRecord(
        "proj1", "feedback", jsRef, source);
    check(prepared.m_bOk, "feedback: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    if (!prepared.m_jsRecord.value("plannable", false)) {
        std::cerr << "  feedback reasons="
                  << sp::dumpJson(prepared.m_jsRecord["plannable_reasons"])
                  << " inspection=" << sp::dumpJson(prepared.m_jsRecord["inspection"])
                  << "\n";
    }
    check(prepared.m_jsRecord.value("plannable", false), "feedback: plannable");
    check(prepared.m_jsRecord["verification"].value("nested_ref_resolution", std::string()) ==
              "bytes_verified",
          "feedback: nested refs read, not merely pinned");
    check(prepared.m_jsRecord["feedback"]["model_ref"].value("resolution", std::string()) ==
              "not_checked",
          "feedback: model ref normalized without resolution");
    check(prepared.m_jsGuards["objects"].size() >= 6,
          "feedback: all nested refs have object guards");
    check(!prepared.m_jsGuards.value("strict_fixed_pins", false),
          "feedback: legacy cv14 guards do not carry strict marker");
    check(!prepared.m_jsGuards["objects"].empty() &&
              !prepared.m_jsGuards["objects"][0].contains("matches_expected") &&
              !prepared.m_jsGuards["packages"].empty() &&
              !prepared.m_jsGuards["packages"][0].contains("expected_manifest_digest"),
          "feedback: legacy guard entry shape unchanged");

    json jsMissing = jsFeedback;
    jsMissing["groups"][0]["source_report_refs"] = json::array(
        {MemorySource::nestedRef("source/missing.json", "MISSING")});
    const std::string strMissing = sp::dumpJson(jsMissing);
    const auto publishedMissing = source.publish(
        strFeedbackPkg, 2,
        {{"feedback.json", "auxiliary", strMissing},
         {"source/run-record.json", "auxiliary", strRunRef},
         {"source/val-window-list.json", "auxiliary", strMembers},
         {"source/evaluation.json", "auxiliary", strEval},
         {"source/task-scene-map.json", "auxiliary", strMap}});
    const json jsMissingRef =
        MemorySource::fullRef(publishedMissing, "feedback.json", strMissing);
    PreparedEvidence missing = prepareActiveLearningEvidenceRecord(
        "proj1", "feedback", jsMissingRef, source);
    check(missing.m_bOk && !missing.m_jsRecord.value("plannable", true),
          "feedback: unreadable required ref is not plannable");
}

json approvedQualityFlow(const std::string &strBatchId, const std::string &strTaskId,
                         const std::string &strSceneId, std::uint64_t u64AnnotationVersion) {
    const json jsQcRef = {{"package_id", std::string(32, '9')}, {"version", 1}};
    return {
        {"state", "APPROVED"},
        {"revision", 1},
        {"annotation_version", u64AnnotationVersion},
        {"annotation_digest", std::string(64, 'd')},
        {"qc_ref", jsQcRef},
        {"generation", 1},
        {"submitted_episode", {{"outcome", "success"}}},
        {"review", {{"decision", "ACCEPT"}, {"qc_ref", jsQcRef}, {"generation", 1}}},
        {"training_evidence",
         {{"english_verified", true},
          {"outcome", "success"},
          {"control_mode", "teleop_only"},
          {"control_evidence",
           json::array({{{"path", "provenance/control-000001.jsonl"},
                         {"sha256", std::string(64, 'c')}}})},
          {"conflicting_control", false},
          {"instruction", "pick up the cup"},
          {"instruction_english", "pick up the cup"},
          {"instruction_source", "operator_task_record"},
          {"collection_batch_id", strBatchId},
          {"robot_id", "robot_007"},
          {"task_id", strTaskId},
          {"scene_id", strSceneId},
          {"verified_by", "data_owner_001"},
          {"verified_at", "2026-10-15T03:00:00Z"},
          {"annotation_digest", std::string(64, 'd')},
          {"qc_ref", jsQcRef}}}};
}

PreparedEvidence prepareVerifiedRecord(Fixture &fixture, const json &jsQualityFlow,
                                       const char *szRecordingStatus = "saved",
                                       bool bIncludeDerivedRef = false,
                                       const std::string &strKind = "record",
                                       const std::function<void(json &)> &fnMutateRecord =
                                           nullptr) {
    const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
    json jsEvidence = jsEpisode;
    const json &jsInvRef = fixture.m_jsInventoryRef;
    const json &jsProvenanceRef = jsEpisode["provenance_ref"];
    jsEvidence["provenance_ref"] = {
        {"package_id", jsInvRef["package_id"]},
        {"version", jsInvRef["version"]},
        {"manifest_digest", jsInvRef["manifest_digest"]},
        {"path", jsProvenanceRef["path"]},
        {"sha256", jsProvenanceRef["sha256"]}};
    const std::string strEvidence = sp::dumpJson(jsEvidence);
    json jsRecordEpisode = {
        {"episode_id", jsEpisode.value("episode_id", std::string())},
        {"recording_status", szRecordingStatus},
        {"operator_outcome", "success"},
        {"qualification", "qualified"},
        {"episode_evidence_ref",
         MemorySource::nestedRef("evidence/attempt-000001.json", strEvidence)}};
    if (bIncludeDerivedRef) {
        const json &jsDerived = jsEpisode["derived"];
        const json &jsDataEntry = jsDerived["data_entry_ref"];
        jsRecordEpisode["derived_ref"] = {
            {"package_id", jsDerived["package_id"]},
            {"version", jsDerived["version"]},
            {"manifest_digest", jsDerived["manifest_digest"]},
            {"episode_index", jsDerived["episode_index"]},
            {"path", jsDataEntry["path"]},
            {"sha256", jsDataEntry["sha256"]}};
    }
    json jsRecord = {
        {"schema_version", 1},
        {"result_id", "al-result-verified-001"},
        {"revision", 1},
        {"plan_id", "al-plan-20261015-001"},
        {"plan_revision", 1},
        {"collection_task_ref",
         {{"collection_task_id", "collect-demo-20261015-001"},
          {"revision", 1},
          {"sha256", std::string(64, 'a')}}},
        {"execution_order_refs", json::array()},
        {"produced_by", "collection-delivery-recorder"},
        {"producer_version", "delivery-reviewed-001"},
        {"produced_at", "2026-10-17T06:00:00Z"},
        {"task_id", jsEpisode.value("task_id", std::string())},
        {"scene_id", jsEpisode.value("scene_id", std::string())},
        {"collection_batch_id", jsEpisode.value("collection_batch_id", std::string())},
        {"episodes", json::array({jsRecordEpisode})},
        {"counts", {{"attempts", 1}, {"qualified", 1}}},
        {"target", 3},
        {"shortfall", 2},
        {"target_met", false},
        {"training_usage", {{"status", "unknown"}}},
        {"subsequent_feedback_refs", json::array()}};
    if (fnMutateRecord) {
        fnMutateRecord(jsRecord);
    }
    const std::string strRecord = sp::dumpJson(jsRecord);
    const std::string strPkg = std::string(32, 'b');
    const auto published = fixture.m_source.publish(
        strPkg, 1,
        {{"record.json", "auxiliary", strRecord},
         {"evidence/attempt-000001.json", "auxiliary", strEvidence}});
    const std::string strDerivedPkg =
        jsEpisode["derived"].value("package_id", std::string());
    const std::uint64_t u64DerivedIndex =
        jsEpisode["derived"].value("episode_index", std::uint64_t{0});
    fixture.m_source.m_mapQuality[strDerivedPkg + "/" + std::to_string(u64DerivedIndex)] =
        jsQualityFlow;
    const json jsRef = MemorySource::fullRef(published, "record.json", strRecord);
    return prepareActiveLearningEvidenceRecord("proj1", strKind, jsRef,
                                               fixture.m_source);
}

json recordFixture(const std::string &strEvidencePath, const std::string &strEvidenceData) {
    return {
        {"schema_version", 1},
        {"result_id", "al-result-20261016-001"},
        {"revision", 1},
        {"plan_id", "al-plan-20261015-001"},
        {"plan_revision", 1},
        {"collection_task_ref",
         {{"collection_task_id", "collect-demo-20261015-001"},
          {"revision", 1},
          {"sha256", std::string(64, 'a')}}},
        {"execution_order_refs", json::array()},
        {"produced_by", "collection-delivery-recorder"},
        {"producer_version", "delivery-reviewed-001"},
        {"produced_at", "2026-10-17T06:00:00Z"},
        {"task_id", "pick_cup"},
        {"scene_id", "table_01"},
        {"collection_batch_id", "batch-recollect-20261016-001"},
        {"episodes",
         json::array({{{"episode_id", "robot_007/batch/attempt-000001"},
                       {"recording_status", "saved"},
                       {"operator_outcome", "success"},
                       {"qualification", "qualified"},
                       {"episode_evidence_ref",
                        MemorySource::nestedRef(strEvidencePath, strEvidenceData)}}})},
        {"counts", {{"attempts", 1}, {"qualified", 1}}},
        {"target", 3},
        {"shortfall", 2},
        {"target_met", false},
        {"training_usage", {{"status", "unknown"}}},
        {"subsequent_feedback_refs", json::array()}};
}

void testRecordUnverified() {
    MemorySource source;
    const std::string strPkg = std::string(32, '7');
    const std::string strEvidence = "EVIDENCE";
    const json jsRecord = recordFixture("source/recollect-a01.json", strEvidence);
    const std::string strRecord = sp::dumpJson(jsRecord);
    const auto published = source.publish(
        strPkg, 1,
        {{"record.json", "auxiliary", strRecord},
         {"source/recollect-a01.json", "auxiliary", strEvidence}});
    const json jsRef = MemorySource::fullRef(published, "record.json", strRecord);
    PreparedEvidence prepared = prepareActiveLearningEvidenceRecord(
        "proj1", "record", jsRef, source);
    check(prepared.m_bOk, "record: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(prepared.m_jsRecord["verification"].value("status", std::string()) == "unverified",
          "record: status unverified");
    check(prepared.m_jsRecord.value("case_status", std::string()) == "unverified" &&
              prepared.m_jsRecord.value("result_status", std::string()) == "unverified",
          "record: case/result remain unverified");
    check(!prepared.m_jsRecord["episodes"][0].value("declared_qualification_trusted", true),
          "record: declared qualification is not trusted");
    const json &jsEvidence = prepared.m_jsRecord["episodes"][0]["episode_evidence_ref"];
    check(jsEvidence.value("resolution", std::string()) == "bytes_verified",
          "record: readable episode evidence is resolved");
    check(jsEvidence.value("byte_validation", std::string()) == "passed" &&
              jsEvidence.value("current_readable", false),
          "record: readable episode evidence reports byte validation");
    check(prepared.m_jsGuards["objects"].size() >= 2,
          "record: top record and episode evidence have object guards");
    check(prepared.m_jsRecord["episodes"][0]["admission"].value("eligible", true) == false,
          "record: missing derived_ref cannot be eligible");
}

void testRecordUnresolvedEpisodeEvidence() {
    MemorySource source;
    const std::string strPkg = std::string(32, '8');
    const std::string strEvidence = "MISSING-EVIDENCE-BYTES";
    const json jsRecord = recordFixture("source/missing.json", strEvidence);
    const std::string strRecord = sp::dumpJson(jsRecord);
    const auto published = source.publish(
        strPkg, 1, {{"record.json", "auxiliary", strRecord}});
    const json jsRef = MemorySource::fullRef(published, "record.json", strRecord);
    PreparedEvidence prepared = prepareActiveLearningEvidenceRecord(
        "proj1", "record", jsRef, source);
    check(prepared.m_bOk, "record missing evidence: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    const json &jsEvidence = prepared.m_jsRecord["episodes"][0]["episode_evidence_ref"];
    check(jsEvidence.value("resolution", std::string()) == "pending_or_unavailable",
          "record missing evidence: resolution is pending/unavailable");
    check(jsEvidence.value("byte_validation", std::string()) == "not_performed",
          "record missing evidence: no false byte_validation pass");
    check(!jsEvidence.value("current_readable", true),
          "record missing evidence: not claimed readable");
    check(jsEvidence.value("read_error", std::string()) == "not_found",
          "record missing evidence: stable read error retained");
    check(prepared.m_jsRecord["verification"].value("status", std::string()) == "unverified" &&
              prepared.m_jsRecord.value("case_status", std::string()) == "unverified" &&
              prepared.m_jsRecord.value("result_status", std::string()) == "unverified",
          "record missing evidence: record stays unverified");
    check(!prepared.m_jsRecord["episodes"][0].value("declared_qualification_trusted", true),
          "record missing evidence: declared qualification is not trusted");
}

void testRecordVerifiedEpisodeApproved() {
    Fixture fixture;
    const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
    const std::uint64_t u64DerivedVersion =
        jsEpisode["derived"].value("version", std::uint64_t{0});
    PreparedEvidence prepared = prepareVerifiedRecord(
        fixture, approvedQualityFlow("batch-cand-a", "pick_cup", "table_01",
                                     u64DerivedVersion));
    check(prepared.m_bOk, "record verified: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    const json &jsQualified = prepared.m_jsRecord["qualified_evidence"];
    check(jsQualified.is_object(), "record verified: qualified evidence emitted");
    if (jsQualified.is_object()) {
        check(jsQualified.value("episode_id", std::string()) ==
                  "robot_007/batch-cand-a/attempt-000001",
              "record verified: qualified episode id");
        check(jsQualified.value("source_group_id", std::string()) ==
                  fixture.m_strRawSha,
              "record verified: qualified canonical source id");
        check(jsQualified.value("collection_batch_id", std::string()) ==
                  "batch-cand-a" &&
                  jsQualified.value("task_id", std::string()) == "pick_cup" &&
                  jsQualified.value("scene_id", std::string()) == "table_01",
              "record verified: qualified task/scene/batch");
        check(jsQualified.value("started_at", std::string()) ==
                  "2026-10-14T08:00:00Z",
              "record verified: canonical source time");
    }
    check(prepared.m_jsRecord["episodes"][0].value("verified_episode", false),
          "record verified: episode marked verified");
    check(prepared.m_jsRecord["episodes"][0]["admission"].value("eligible", false),
          "record verified: server admission eligible");
    check(!prepared.m_jsRecord["episodes"][0].value("declared_qualification_trusted", true),
          "record verified: payload qualification still untrusted");
    check(prepared.m_jsRecord["verification"].value("status", std::string()) ==
                  "unverified" &&
              prepared.m_jsRecord.value("case_status", std::string()) == "unverified" &&
              prepared.m_jsRecord.value("result_status", std::string()) == "unverified",
          "record verified: audit statuses remain unverified");
    check(!prepared.m_jsGuards["quality"].empty(),
          "record verified: server quality flow guard captured");
}

void testRecordVerifiedEpisodeQcMismatch() {
    {
        Fixture fixture;
        const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
        const std::uint64_t u64DerivedVersion =
            jsEpisode["derived"].value("version", std::uint64_t{0});
        json jsFlow = approvedQualityFlow("batch-cand-a", "pick_cup", "table_01",
                                          u64DerivedVersion);
        jsFlow["annotation_version"] = 1;
        PreparedEvidence prepared = prepareVerifiedRecord(fixture, jsFlow);
        check(prepared.m_bOk, "record qc mismatch: prepare ok");
        if (!prepared.m_bOk) {
            return;
        }
        check(prepared.m_jsRecord["qualified_evidence"].is_null(),
              "record qc mismatch: no qualified evidence");
        check(!prepared.m_jsRecord["episodes"][0].value("verified_episode", true),
              "record qc mismatch: episode not verified");
        check(hasString(prepared.m_jsRecord["episodes"][0]["verified_episode_reasons"],
                        "annotation_version_mismatch"),
              "record qc mismatch: annotation version gap");
    }
    {
        Fixture fixture;
        const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
        const std::uint64_t u64DerivedVersion =
            jsEpisode["derived"].value("version", std::uint64_t{0});
        json jsFlow = approvedQualityFlow("batch-cand-a", "pick_cup", "table_01",
                                          u64DerivedVersion);
        jsFlow["training_evidence"]["task_id"] = "other_task";
        PreparedEvidence prepared = prepareVerifiedRecord(fixture, jsFlow);
        check(prepared.m_bOk, "record training mismatch: prepare ok");
        if (!prepared.m_bOk) {
            return;
        }
        check(prepared.m_jsRecord["qualified_evidence"].is_null(),
              "record training mismatch: no qualified evidence");
        check(hasString(prepared.m_jsRecord["episodes"][0]["verified_episode_reasons"],
                        "training_evidence_task_scene_batch_mismatch"),
              "record training mismatch: training evidence gap");
    }
    {
        Fixture fixture;
        const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
        const std::uint64_t u64DerivedVersion = jsEpisode["derived"].value("version", std::uint64_t{0});
        PreparedEvidence prepared = prepareVerifiedRecord(
            fixture, approvedQualityFlow("batch-cand-a", "pick_cup", "table_01", u64DerivedVersion),
            "not_saved");
        check(prepared.m_bOk && prepared.m_jsRecord["qualified_evidence"].is_null() &&
                  hasString(prepared.m_jsRecord["episodes"][0]["verified_episode_reasons"],
                            "record_not_saved_success"),
              "record conflict: not-saved declaration blocks qualification");
    }
}

void testRecordQualityRevocationCas() {
    Fixture fixture;
    const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
    const std::string strDerivedPkg =
        jsEpisode["derived"].value("package_id", std::string());
    const std::uint64_t u64DerivedIndex =
        jsEpisode["derived"].value("episode_index", std::uint64_t{0});
    const std::string strKey =
        strDerivedPkg + "/" + std::to_string(u64DerivedIndex);
    const std::uint64_t u64DerivedVersion =
        jsEpisode["derived"].value("version", std::uint64_t{0});
    PreparedEvidence prepared = prepareVerifiedRecord(
        fixture, approvedQualityFlow("batch-cand-a", "pick_cup", "table_01",
                                     u64DerivedVersion));
    check(prepared.m_bOk, "quality revocation: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    json jsRevoked = approvedQualityFlow("batch-cand-a", "pick_cup", "table_01",
                                         u64DerivedVersion);
    jsRevoked["state"] = "QUARANTINED";
    jsRevoked["review"]["decision"] = "REJECT_DATA";
    fixture.m_source.m_mapQuality[strKey] = jsRevoked;
    std::string strReason;
    check(!activeLearningEvidenceGuardsCurrent("proj1", prepared.m_jsGuards,
                                               fixture.m_source, strReason),
          "quality revocation: CAS rejects revoked flow after prepare");
}

void testRecordQualityReadConflict() {
    Fixture fixture;
    const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
    const std::string strDerivedPkg =
        jsEpisode["derived"].value("package_id", std::string());
    const std::uint64_t u64DerivedIndex =
        jsEpisode["derived"].value("episode_index", std::uint64_t{0});
    const std::string strKey =
        strDerivedPkg + "/" + std::to_string(u64DerivedIndex);
    const std::uint64_t u64DerivedVersion =
        jsEpisode["derived"].value("version", std::uint64_t{0});
    json jsApproved = approvedQualityFlow("batch-cand-a", "pick_cup", "table_01",
                                          u64DerivedVersion);
    json jsRevoked = jsApproved;
    jsRevoked["state"] = "QUARANTINED";
    jsRevoked["review"]["decision"] = "REJECT_DATA";
    fixture.m_source.m_mapQualitySequence[strKey] =
        json::array({jsApproved, jsRevoked});
    PreparedEvidence prepared =
        prepareVerifiedRecord(fixture, json::object(), "saved", true);
    check(prepared.m_bOk, "quality conflict: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(prepared.m_jsRecord["qualified_evidence"].is_null(),
          "quality conflict: episode is not creditable");
    check(!prepared.m_jsRecord["episodes"][0].value("verified_episode", true),
          "quality conflict: verified_episode false");
    check(!prepared.m_jsGuards.value("complete", true),
          "quality conflict: guards complete=false");
}

void testRecollectionRecheckStatusSplit() {
    {
        Fixture fixture;
        const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
        const std::uint64_t u64DerivedVersion =
            jsEpisode["derived"].value("version", std::uint64_t{0});
        PreparedEvidence prepared = prepareVerifiedRecord(
            fixture,
            approvedQualityFlow("batch-cand-a", "pick_cup", "table_01", u64DerivedVersion),
            "saved", false, "record:recollection_recheck");
        check(prepared.m_bOk, "recheck valid: prepare ok");
        if (!prepared.m_bOk) {
            return;
        }
        check(prepared.m_jsGuards.value("strict_fixed_pins", false),
              "recheck valid: strict fixed pins enabled");
        check(prepared.m_jsGuards.value("complete", false),
              "recheck valid: guards complete");
        check(prepared.m_jsRecord["episodes"][0].value("current_evidence_status",
                                                       std::string()) == "valid",
              "recheck valid: episode status valid");
        check(prepared.m_jsRecord["episodes"][0]["qualified_evidence"].is_object(),
              "recheck valid: qualified evidence retained");
        check(prepared.m_jsRecord["current_evidence_status_counts"].value(
                  "valid", std::uint64_t{0}) == 1 &&
                  prepared.m_jsRecord["current_evidence_status_counts"].value(
                      "invalid", std::uint64_t{0}) == 0 &&
                  prepared.m_jsRecord["current_evidence_status_counts"].value(
                      "unknown", std::uint64_t{0}) == 0,
              "recheck valid: counts split");
    }
    {
        Fixture fixture;
        const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
        const std::uint64_t u64DerivedVersion =
            jsEpisode["derived"].value("version", std::uint64_t{0});
        json jsFlow = approvedQualityFlow("batch-cand-a", "pick_cup", "table_01",
                                          u64DerivedVersion);
        jsFlow["state"] = "NEEDS_CONFIRMATION";
        PreparedEvidence prepared = prepareVerifiedRecord(
            fixture, jsFlow, "saved", false, "record:recollection_recheck");
        check(prepared.m_bOk, "recheck invalid: prepare ok");
        if (!prepared.m_bOk) {
            return;
        }
        check(prepared.m_jsRecord["episodes"][0].value("current_evidence_status",
                                                       std::string()) == "unknown",
              "recheck pending: NEEDS_CONFIRMATION remains unknown");
        check(prepared.m_jsRecord["episodes"][0].value("current_evidence_reason",
                                                       std::string()) ==
                  "quality_state_not_final",
              "recheck pending: exact quality state reason");
        check(prepared.m_jsRecord["episodes"][0]["qualified_evidence"].is_null(),
              "recheck pending: no qualified evidence");
    }
    {
        Fixture fixture;
        const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
        const std::uint64_t u64DerivedVersion =
            jsEpisode["derived"].value("version", std::uint64_t{0});
        json jsFlow = approvedQualityFlow("batch-cand-a", "pick_cup", "table_01",
                                          u64DerivedVersion);
        jsFlow["state"] = "NEEDS_CONFIRMATION";
        PreparedEvidence prepared = prepareVerifiedRecord(fixture, jsFlow);
        check(prepared.m_bOk && !prepared.m_jsRecord["episodes"][0].contains(
                                    "current_evidence_status"),
              "legacy record: no recheck status field");
        check(prepared.m_bOk &&
                  !prepared.m_jsRecord["episodes"][0].contains("verified_revocation"),
              "legacy record: no recheck revocation marker");
    }
    {
        Fixture fixture;
        const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
        const std::uint64_t u64DerivedVersion =
            jsEpisode["derived"].value("version", std::uint64_t{0});
        PreparedEvidence prepared = prepareVerifiedRecord(
            fixture,
            approvedQualityFlow("batch-cand-a", "pick_cup", "table_01", u64DerivedVersion),
            "saved", false, "record:recollection_recheck", [](json &jsRecord) {
                jsRecord["episodes"][0]["current_evidence_status"] = "revoked";
            });
        check(prepared.m_bOk, "recheck false declaration: prepare ok");
        if (!prepared.m_bOk) {
            return;
        }
        check(prepared.m_jsRecord["episodes"][0].value("current_evidence_status",
                                                       std::string()) == "valid",
              "recheck false declaration: approved server flow stays valid");
        check(!prepared.m_jsRecord["episodes"][0].contains("verified_revocation"),
              "recheck false declaration: no revocation marker");
    }
}

void testRecollectionRecheckUnknownAndDeclaredRevoked() {
    {
        MemorySource source;
        const std::string strPkg = std::string(32, '8');
        const std::string strEvidence = "MISSING-EVIDENCE-BYTES";
        json jsRecord = recordFixture("source/missing.json", strEvidence);
        jsRecord["episodes"][0]["current_evidence_status"] = "revoked";
        const std::string strRecord = sp::dumpJson(jsRecord);
        const auto published =
            source.publish(strPkg, 1, {{"record.json", "auxiliary", strRecord}});
        const json jsRef = MemorySource::fullRef(published, "record.json", strRecord);
        PreparedEvidence prepared = prepareActiveLearningEvidenceRecord(
            "proj1", "record:recollection_recheck", jsRef, source);
        check(prepared.m_bOk, "recheck unknown: prepare ok");
        if (!prepared.m_bOk) {
            return;
        }
        check(prepared.m_jsRecord["episodes"][0].value("current_evidence_status",
                                                       std::string()) == "unknown",
              "recheck unknown: unreadable evidence stays unknown");
        check(prepared.m_jsRecord["episodes"][0].value("current_evidence_reason",
                                                       std::string()) ==
                  "evidence_ancestry_unresolved",
              "recheck unknown: exact unresolved ancestry reason");
        check(prepared.m_jsRecord["episodes"][0]["qualified_evidence"].is_null(),
              "recheck unknown: no qualified evidence");
        check(!prepared.m_jsRecord["episodes"][0].contains("verified_revocation"),
              "recheck unknown: unreadable evidence has no revocation marker");
    }
    {
        Fixture fixture;
        const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
        const std::uint64_t u64DerivedVersion =
            jsEpisode["derived"].value("version", std::uint64_t{0});
        json jsFlow = approvedQualityFlow("batch-cand-a", "pick_cup", "table_01",
                                          u64DerivedVersion);
        jsFlow["state"] = "QUARANTINED";
        PreparedEvidence prepared = prepareVerifiedRecord(
            fixture, jsFlow, "saved", false, "record:recollection_recheck");
        check(prepared.m_bOk, "recheck terminal revocation: prepare ok");
        if (!prepared.m_bOk) {
            return;
        }
        const json &jsEpisodeRecord = prepared.m_jsRecord["episodes"][0];
        check(jsEpisodeRecord.value("current_evidence_status", std::string()) ==
                  "invalid",
              "recheck terminal revocation: authoritative quarantine is invalid");
        check(jsEpisodeRecord.value("current_evidence_reason", std::string()) ==
                  "quality_state_QUARANTINED",
              "recheck terminal revocation: exact reason");
        check(jsEpisodeRecord.contains("verified_revocation") &&
                  jsEpisodeRecord["verified_revocation"].value("verified", false) &&
                  jsEpisodeRecord["verified_revocation"].value("reason", std::string()) ==
                      "quality_state_QUARANTINED",
              "recheck terminal revocation: canonical marker emitted");
        const json &jsIdentity = jsEpisodeRecord["verified_revocation"]["identity"];
        check(jsIdentity.value("episode_id", std::string()) ==
                      "robot_007/batch-cand-a/attempt-000001" &&
                  jsIdentity.value("source_group_id", std::string()) ==
                      fixture.m_strRawSha &&
                  jsIdentity.value("collection_batch_id", std::string()) ==
                      "batch-cand-a" &&
                  jsIdentity.value("task_id", std::string()) == "pick_cup" &&
                  jsIdentity.value("scene_id", std::string()) == "table_01" &&
                  jsIdentity.value("started_at", std::string()) ==
                      "2026-10-14T08:00:00Z",
              "recheck terminal revocation: marker identity from fixed evidence");
    }
    {
        Fixture fixture;
        const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
        const std::uint64_t u64DerivedVersion =
            jsEpisode["derived"].value("version", std::uint64_t{0});
        json jsFlow = approvedQualityFlow("batch-cand-a", "pick_cup", "table_01",
                                          u64DerivedVersion);
        jsFlow["state"] = "NEEDS_CONFIRMATION";
        PreparedEvidence prepared = prepareVerifiedRecord(
            fixture, jsFlow, "saved", false, "record:recollection_recheck",
            [](json &jsRecord) {
                jsRecord["episodes"][0]["current_evidence_status"] = "revoked";
            });
        check(prepared.m_bOk, "recheck pending declaration: prepare ok");
        if (!prepared.m_bOk) {
            return;
        }
        check(prepared.m_jsRecord["episodes"][0].value("current_evidence_status",
                                                       std::string()) == "unknown",
              "recheck pending declaration: declaration cannot invalidate");
        check(!prepared.m_jsRecord["episodes"][0].contains("verified_revocation"),
              "recheck pending declaration: no revocation marker");
    }
}

void testRecollectionRecheckPinsOverlayParents() {
    Fixture fixture;
    const std::string strDerivedPkg = std::string(32, '2');
    std::string strOverlayDigest;
    check(publishCopiedOverlay(fixture.m_source, strDerivedPkg, 3, 2, &strOverlayDigest),
          "recheck overlay: publish same-package version");
    check(fixture.repinDerived(strDerivedPkg, 3, strOverlayDigest),
          "recheck overlay: repin inventory");
    const json &jsEpisode = fixture.m_jsInventory["episodes"][0];
    const std::uint64_t u64DerivedVersion =
        jsEpisode["derived"].value("version", std::uint64_t{0});
    PreparedEvidence prepared = prepareVerifiedRecord(
        fixture,
        approvedQualityFlow("batch-cand-a", "pick_cup", "table_01", u64DerivedVersion),
        "saved", false, "record:recollection_recheck");
    check(prepared.m_bOk, "recheck overlay: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(prepared.m_jsRecord["episodes"][0].value("current_evidence_status",
                                                   std::string()) == "valid",
          "recheck overlay: annotated version remains valid");
    bool bOverlayPinned = false;
    bool bParentPinned = false;
    for (const json &jsPackage : prepared.m_jsGuards["packages"]) {
        if (jsPackage.value("package_id", std::string()) != strDerivedPkg) {
            continue;
        }
        const std::uint64_t u64Version = jsPackage.value("version", std::uint64_t{0});
        if ((u64Version == 3 || u64Version == 2) &&
            jsPackage.value("matches_expected", false) &&
            jsPackage.value("expected_manifest_digest", std::string()).size() == 64) {
            bOverlayPinned = bOverlayPinned || u64Version == 3;
            bParentPinned = bParentPinned || u64Version == 2;
        }
    }
    check(bOverlayPinned && bParentPinned,
          "recheck overlay: overlay and parent versions strictly pinned");
}

void testTypedAnnotationResult() {
    TypedFixture fixture;
    PreparedEvidence prepared = fixture.prepare("record:annotation", fixture.m_jsTopAnnotation);
    check(prepared.m_bOk, "typed annotation: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsRecord = prepared.m_jsRecord;
    check(jsRecord.value("result_type", std::string()) == "annotation",
          "typed annotation: result_type");
    check(jsRecord.value("kind", std::string()) == "record",
          "typed annotation: record family kind");
    check(jsRecord.value("result_id", std::string()) == "outcome-annotation",
          "typed annotation: result_id");
    check(jsRecord.value("revision", std::uint64_t{0}) == 1 &&
              jsRecord.value("plan_id", std::string()) == "al-plan-20261015-001" &&
              jsRecord.value("plan_revision", std::uint64_t{0}) == 1,
          "typed annotation: plan/revision identity");
    check(jsRecord["group"].value("task_id", std::string()) == "pick_cup" &&
              jsRecord["group"].value("scene_id", std::string()) == "table_01",
          "typed annotation: common group");
    const json &jsAssociation = jsRecord["association"];
    check(jsAssociation.size() == 3 &&
              jsAssociation.value("episode_id", std::string()) == fixture.m_strEpisodeId &&
              jsAssociation.value("package_id", std::string()) ==
                  fixture.m_jsIdentity.value("package_id", std::string()) &&
              jsAssociation.value("episode_index", std::uint64_t{9}) ==
                  fixture.m_jsIdentity.value("episode_index", std::uint64_t{0}),
          "typed annotation: exact episode association");
    check(jsRecord["annotation"].value("annotation_version", std::uint64_t{0}) ==
              fixture.m_jsIdentity.value("annotation_version", std::uint64_t{0}) &&
              jsRecord["annotation"].value("annotation_digest", std::string()) ==
                  fixture.m_jsIdentity.value("annotation_digest", std::string()),
          "typed annotation: pinned annotation identity");
    check(jsRecord["annotation_ref"].value("byte_validation", std::string()) == "passed" &&
              jsRecord["annotation_ref"].value("current_readable", false),
          "typed annotation: actual nested bytes read");
    check(!jsRecord["annotation_ref"].value("blob_id", std::string()).empty() &&
              jsRecord["annotation_ref"].value("size_bytes", std::uint64_t{0}) > 0 &&
              jsRecord["artifact"].value("size_bytes", std::uint64_t{0}) > 0,
          "typed annotation: observed blob identity/size normalized");
    check(prepared.m_jsGuards.value("strict_fixed_pins", false),
          "typed annotation: strict fixed pin guard marker");
    check(jsRecord["annotation"]["package_identity"].value("resolution", std::string()) ==
              "published",
          "typed annotation: published package identity");
    check(jsRecord["annotation"].value("authority", std::string()) ==
              "reported_external_submission" &&
              jsRecord["annotation"].value("qc_status", std::string()) == "not_evaluated",
          "typed annotation: external submission only, no QC implication");
    check(jsRecord["verification"].value("status", std::string()) == "unverified" &&
              jsRecord["verification"].value("basis", std::string()) ==
                  "reported_fixed_file",
          "typed annotation: explicit unverified verification");
    check(prepared.m_jsGuards.value("complete", false), "typed annotation: guards complete");
    std::string strReason;
    check(activeLearningEvidenceGuardsCurrent("proj1", prepared.m_jsGuards,
                                              fixture.m_fixture.m_source, strReason),
          "typed annotation: guards current");
}

void testTypedQualityResult() {
    TypedFixture fixture;
    PreparedEvidence prepared = fixture.prepare("record:quality", fixture.m_jsTopQuality);
    check(prepared.m_bOk, "typed quality: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsRecord = prepared.m_jsRecord;
    check(jsRecord.value("result_type", std::string()) == "quality",
          "typed quality: result_type");
    check(jsRecord["association"].size() == 3 &&
              jsRecord["association"].value("episode_id", std::string()) ==
                  fixture.m_strEpisodeId,
          "typed quality: exact episode association");
    check(jsRecord["quality"]["qc"].value("decision", std::string()) == "PASS" &&
              jsRecord["quality"]["review"].value("decision", std::string()) == "APPROVE",
          "typed quality: reported decisions");
    check(jsRecord["quality"].value("server_quality_effect", std::string()) == "not_applied" &&
              jsRecord["quality"].value("current_training_ready", std::string()) ==
                  "not_evaluated",
          "typed quality: reported result is not current training-ready");
    check(jsRecord.value("authority", std::string()) == "reported",
          "typed quality: reported authority");
    check(jsRecord["verification"].value("status", std::string()) == "unverified" &&
              jsRecord["verification"].value("basis", std::string()) ==
                  "reported_fixed_file",
          "typed quality: explicit unverified verification");
    check(jsRecord["qc_ref"].value("byte_validation", std::string()) == "passed" &&
              jsRecord["review_ref"].value("byte_validation", std::string()) == "passed",
          "typed quality: both fixed files read");
    check(!jsRecord["qc_ref"].value("blob_id", std::string()).empty() &&
              jsRecord["qc_ref"].value("size_bytes", std::uint64_t{0}) > 0 &&
              !jsRecord["review_ref"].value("blob_id", std::string()).empty() &&
              jsRecord["review_ref"].value("size_bytes", std::uint64_t{0}) > 0,
          "typed quality: observed blob identities/sizes normalized");
    check(prepared.m_jsGuards.value("strict_fixed_pins", false),
          "typed quality: strict fixed pin guard marker");
    check(prepared.m_jsGuards.value("complete", false), "typed quality: guards complete");
}

void testTypedTrainingResult() {
    TypedFixture fixture;
    PreparedEvidence prepared = fixture.prepare("record:training", fixture.m_jsTopTraining);
    check(prepared.m_bOk, "typed training: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsRecord = prepared.m_jsRecord;
    check(jsRecord.value("result_type", std::string()) == "training",
          "typed training: result_type");
    const json &jsTraining = jsRecord["training"];
    check(jsTraining.value("scope", std::string()) == "CHECKPOINT" &&
              jsTraining.value("run_id", std::string()) == "training-after-plan" &&
              jsTraining.value("attempt_id", std::string()) == "attempt-01" &&
              jsTraining.value("snapshot_id", std::string()) == "snapshot-after-plan",
          "typed training: checkpoint usage identity");
    check(jsTraining.value("through_step", std::uint64_t{0}) == 1200 &&
              jsTraining.value("coverage", std::string()) == "partial",
          "typed training: cutoff and coverage");
    const json &jsConsumption = jsTraining["consumption"];
    check(jsConsumption["by_split"]["train"].size() == 1 &&
              jsConsumption["by_split"]["train"][0].value("episode_id", std::string()) ==
                  fixture.m_strEpisodeId,
          "typed training: explicit train consumption");
    check(jsConsumption["by_split"]["val"].size() == 1 &&
              jsConsumption["by_split"]["val"][0].value("episode_id", std::string()) ==
                  "validation-only",
          "typed training: explicit val consumption kept separate");
    check(jsConsumption["by_split"]["test"].size() == 1 &&
              jsConsumption["by_split"]["test"][0].contains("episode_ref") &&
              !jsConsumption["by_split"]["test"][0].contains("episode_id"),
          "typed training: episode_ref-only item aligned with schema");
    check(jsConsumption.value("absence_does_not_imply_unused", false) &&
              jsConsumption.value("snapshot_membership_is_not_consumption", false),
          "typed training: absence/snapshot do not become proof");
    const json &jsTrainItem = jsConsumption["by_split"]["train"][0];
    const json &jsItemDeclarations = jsTrainItem["declarations"];
    check(jsItemDeclarations["effective_windows"].value("horizon", std::uint64_t{0}) == 50 &&
              jsItemDeclarations["effective_windows"]["source_frame_starts"].size() == 1 &&
              jsItemDeclarations["effective_windows"]["source_frame_starts"][0].value(
                  "start", std::uint64_t{9}) == 0 &&
              jsItemDeclarations["effective_windows"]["source_frame_starts"][0].value(
                  "end_inclusive", std::uint64_t{0}) == 50,
          "typed training: explicit effective windows preserved");
    check(jsItemDeclarations.value("distinct_windows_consumed", std::uint64_t{0}) == 51,
          "typed training: consumed-window count preserved");
    check(jsItemDeclarations["annotation_ref"].value("kind", std::string()) == "annotation" &&
              jsItemDeclarations["annotation_ref"].value("id", std::string()) ==
                  fixture.m_jsIdentity.value("package_id", std::string()),
          "typed training: annotation ref declaration preserved");
    check(jsItemDeclarations.value("snapshot_evidence_file", std::string()) ==
              "evidence/a01.json" &&
              jsTrainItem.value("declarations_resolution", std::string()) ==
                  "reported_not_resolved",
          "typed training: item declarations marked reported/not resolved");
    const json &jsInheritedRefs = jsTraining["declarations"]["inherited_usage_refs"];
    check(jsInheritedRefs.size() == 2 &&
              jsInheritedRefs[0].value("kind", std::string()) == "run" &&
              jsInheritedRefs[1].value("kind", std::string()) == "checkpoint" &&
              jsInheritedRefs[1].value("run_id", std::string()) == "prior-run" &&
              jsInheritedRefs[1].value("attempt_id", std::string()) == "attempt-00" &&
              jsInheritedRefs[1].value("step", std::uint64_t{0}) == 500 &&
              !jsInheritedRefs[1].contains("id") &&
              jsTraining.value("declarations_resolution", std::string()) ==
                  "reported_not_resolved",
          "typed training: inherited checkpoint/run refs preserved as declarations");
    check(jsTraining.value("coverage_resolution", std::string()) ==
              "reported_not_verified",
          "typed training: coverage is not verified consumption");
    check(jsTraining.value("run_verification", std::string()) ==
              "not_independently_verified" &&
              jsRecord["verification"].value("status", std::string()) == "unverified",
          "typed training: run not independently verified");
    check(jsTraining.value("authority", std::string()) == "reported",
          "typed training: consumption is a reported declaration");
    check(jsRecord["usage_ref"].value("byte_validation", std::string()) == "passed",
          "typed training: usage fixed bytes read");
    check(!jsRecord["usage_ref"].value("blob_id", std::string()).empty() &&
              jsRecord["usage_ref"].value("size_bytes", std::uint64_t{0}) > 0,
          "typed training: observed usage blob identity/size normalized");
    check(prepared.m_jsGuards.value("strict_fixed_pins", false),
          "typed training: strict fixed pin guard marker");
    check(prepared.m_jsGuards.value("complete", false), "typed training: guards complete");
}

void testTypedValidationResult() {
    TypedFixture fixture;
    PreparedEvidence prepared = fixture.prepare("record:validation", fixture.m_jsTopValidation);
    check(prepared.m_bOk, "typed validation: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsRecord = prepared.m_jsRecord;
    check(jsRecord.value("result_type", std::string()) == "validation",
          "typed validation: result_type");
    const json &jsValidation = jsRecord["validation"];
    check(jsValidation["group"].value("task_id", std::string()) == "pick_cup" &&
              jsValidation["group"].value("scene_id", std::string()) == "table_01",
          "typed validation: matching selected group");
    check(jsRecord["association"].size() == 2 &&
              jsRecord["association"].value("task_id", std::string()) == "pick_cup" &&
              jsRecord["association"].value("scene_id", std::string()) == "table_01",
          "typed validation: association is the common group");
    check(jsValidation.value("comparability", std::string()) == "not_evaluated" &&
              jsValidation.value("effect_conclusion", std::string()) == "not_established",
          "typed validation: no comparability/effect conclusion");
    check(!jsValidation.value("independent_test_audit_only", true),
          "typed validation: regular validation is not audit-only");
    check(jsValidation["inspection"].value("status", std::string()) == "unverified",
          "typed validation: shape/role inspection preserved");
    check(jsValidation.value("authority", std::string()) == "reported" &&
              jsRecord["verification"].value("status", std::string()) == "unverified",
          "typed validation: reported, explicit unverified verification");
    check(jsValidation["feedback_verification"].value("nested_ref_resolution",
                                                       std::string()) == "bytes_verified",
          "typed validation: nested feedback refs actually read");
    check(!jsValidation["nested_refs"].empty(),
          "typed validation: nested reference status preserved");
    bool bAllNestedResolved = true;
    bool bAllNestedObserved = true;
    for (const json &jsNested : jsValidation["nested_refs"]) {
        if (jsNested.value("resolution", std::string()) != "bytes_verified") {
            bAllNestedResolved = false;
        }
        if (jsNested.value("blob_id", std::string()).empty() ||
            jsNested.value("size_bytes", std::uint64_t{0}) == 0 ||
            jsNested.value("file_size_bytes", std::uint64_t{0}) == 0 ||
            jsNested.value("package_id", std::string()).empty() ||
            jsNested.value("manifest_digest", std::string()).empty() ||
            jsNested.value("path", std::string()).empty() ||
            jsNested.value("sha256", std::string()).empty() ||
            !jsNested.contains("version")) {
            bAllNestedObserved = false;
        }
    }
    check(bAllNestedResolved,
          "typed validation: every nested ref reports bytes_verified");
    check(bAllNestedObserved,
          "typed validation: nested refs carry observed blob identity/size");
    check(jsRecord["feedback_ref"].value("byte_validation", std::string()) == "passed" &&
              !jsRecord["feedback_ref"].value("blob_id", std::string()).empty() &&
              jsRecord["feedback_ref"].value("size_bytes", std::uint64_t{0}) > 0 &&
              jsValidation["feedback_ref"].value("blob_id", std::string()) ==
                  jsRecord["feedback_ref"].value("blob_id", std::string()),
          "typed validation: feedback fixed bytes and observed identity normalized");
    check(prepared.m_jsGuards.value("strict_fixed_pins", false),
          "typed validation: strict fixed pin guard marker");
    check(prepared.m_jsGuards.value("complete", false), "typed validation: guards complete");
    std::string strReason;
    check(activeLearningEvidenceGuardsCurrent("proj1", prepared.m_jsGuards,
                                              fixture.m_fixture.m_source, strReason),
          "typed validation: guards current");
}

void testTypedValidationAuditOnly() {
    TypedFixture fixture;
    PreparedEvidence prepared =
        fixture.prepare("record:validation", fixture.m_jsTopValidationAudit);
    check(prepared.m_bOk, "typed validation audit: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsValidation = prepared.m_jsRecord["validation"];
    check(jsValidation["inspection"].value("status", std::string()) == "audit_only",
          "typed validation audit: inspection is audit_only");
    check(jsValidation.value("independent_test_audit_only", false),
          "typed validation audit: independent test flagged audit-only");
    check(prepared.m_jsRecord["verification"].value("status", std::string()) ==
              "audit_only",
          "typed validation audit: explicit audit_only evidence state");
    check(jsValidation["feedback"].value("dataset_role", std::string()) ==
              "independent_test",
          "typed validation audit: independent_test role preserved");
    check(jsValidation.value("comparability", std::string()) == "not_evaluated" &&
              jsValidation.value("effect_conclusion", std::string()) ==
                  "not_established",
          "typed validation audit: no comparability or effect claim");
    check(jsValidation["feedback_verification"].value("nested_ref_resolution",
                                                       std::string()) == "bytes_verified",
          "typed validation audit: nested refs actually read");
}

void testTypedValidationIncompleteRefs() {
    TypedFixture fixture;
    PreparedEvidence prepared =
        fixture.prepare("record:validation", fixture.m_jsTopValidationMissingRef);
    check(prepared.m_bOk, "typed validation incomplete refs: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsValidation = prepared.m_jsRecord["validation"];
    check(jsValidation["feedback_verification"].value("nested_ref_resolution",
                                                       std::string()) == "incomplete",
          "typed validation incomplete refs: actual read status is incomplete");
    check(!jsValidation.value("feedback_plannable", true),
          "typed validation incomplete refs: feedback not plannable");
    check(prepared.m_jsRecord["verification"].value("status", std::string()) ==
              "unverified",
          "typed validation incomplete refs: still explicitly unverified");
    check(jsValidation["group"].value("task_id", std::string()) == "pick_cup" &&
              jsValidation["group"].value("scene_id", std::string()) == "table_01",
          "typed validation incomplete refs: group match preserved");
}

void testTypedGuardsRejectPackageChangeAfterRead() {
    TypedFixture fixture;
    MemorySource &source = fixture.m_fixture.m_source;
    const std::string strPkg = fixture.m_strPkg;
    source.m_strMutateAfterArtifactPath = "evidence/usage.json";
    source.m_fnAfterArtifactRead =
        [&source, &strPkg](const std::string &, std::uint64_t, const std::string &) {
            auto iterVersion = source.m_mapVersions.find(versionKey(strPkg, 1));
            if (iterVersion != source.m_mapVersions.end()) {
                iterVersion->second.m_strState = "DELETED";
            }
        };
    PreparedEvidence prepared =
        fixture.prepare("record:training", fixture.m_jsTopTraining);
    check(prepared.m_bOk, "guard race package: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(!prepared.m_jsGuards.value("complete", true),
          "guard race package: changed state makes guards incomplete");
    bool bSawMismatch = false;
    for (const json &jsPackage : prepared.m_jsGuards["packages"]) {
        if (jsPackage.value("package_id", std::string()) == strPkg) {
            bSawMismatch = jsPackage.value("state", std::string()) == "DELETED" &&
                           !jsPackage.value("matches_expected", true);
        }
    }
    check(bSawMismatch, "guard race package: expected PUBLISHED mismatch recorded");
    std::string strReason;
    check(!activeLearningEvidenceGuardsCurrent("proj1", prepared.m_jsGuards, source,
                                               strReason),
          "guard race package: CAS rejects incomplete guards");
}

void testTypedGuardsRejectBlobChangeAfterRead() {
    TypedFixture fixture;
    MemorySource &source = fixture.m_fixture.m_source;
    source.m_strMutateAfterArtifactPath = "evidence/usage.json";
    source.m_fnAfterArtifactRead =
        [&source](const std::string &strPkg, std::uint64_t u64Version,
                  const std::string &strPath) {
            (void)replaceSourceBlob(source, strPkg, u64Version, strPath,
                                    "REPLACED-USAGE-BYTES");
        };
    PreparedEvidence prepared =
        fixture.prepare("record:training", fixture.m_jsTopTraining);
    check(prepared.m_bOk, "guard race blob: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(!prepared.m_jsGuards.value("complete", true),
          "guard race blob: changed SHA/size makes guards incomplete");
    bool bSawMismatch = false;
    for (const json &jsObject : prepared.m_jsGuards["objects"]) {
        if (jsObject.value("path", std::string()) == "evidence/usage.json") {
            bSawMismatch = !jsObject.value("matches_expected", true);
        }
    }
    check(bSawMismatch, "guard race blob: expected SHA/size mismatch recorded");
    std::string strReason;
    check(!activeLearningEvidenceGuardsCurrent("proj1", prepared.m_jsGuards, source,
                                               strReason),
          "guard race blob: CAS rejects incomplete guards");
}

void testTypedGuardsRejectBlobDisappearAfterRead() {
    TypedFixture fixture;
    MemorySource &source = fixture.m_fixture.m_source;
    source.m_strMutateAfterArtifactPath = "evidence/usage.json";
    source.m_fnAfterArtifactRead =
        [&source](const std::string &strPkg, std::uint64_t u64Version,
                  const std::string &strPath) {
            (void)removeSourceBlob(source, strPkg, u64Version, strPath);
        };
    PreparedEvidence prepared =
        fixture.prepare("record:training", fixture.m_jsTopTraining);
    check(prepared.m_bOk, "guard race disappear: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(!prepared.m_jsGuards.value("complete", true),
          "guard race disappear: missing object makes guards incomplete");
    bool bSawAbsent = false;
    for (const json &jsObject : prepared.m_jsGuards["objects"]) {
        if (jsObject.value("path", std::string()) == "evidence/usage.json") {
            bSawAbsent = !jsObject.value("present", true) &&
                         !jsObject.value("matches_expected", true);
        }
    }
    check(bSawAbsent, "guard race disappear: absent object recorded as mismatch");
    std::string strReason;
    check(!activeLearningEvidenceGuardsCurrent("proj1", prepared.m_jsGuards, source,
                                               strReason),
          "guard race disappear: CAS rejects incomplete guards");
}

void testTypedValidationGuardRejectsFeedbackChildChange() {
    TypedFixture fixture;
    MemorySource &source = fixture.m_fixture.m_source;
    source.m_strMutateAfterArtifactPath = "source/by-task-scene.json";
    source.m_fnAfterArtifactRead =
        [&source](const std::string &strPkg, std::uint64_t u64Version,
                  const std::string &strPath) {
            (void)replaceSourceBlob(source, strPkg, u64Version, strPath,
                                    "REPLACED-FEEDBACK-CHILD");
        };
    PreparedEvidence prepared =
        fixture.prepare("record:validation", fixture.m_jsTopValidation);
    check(prepared.m_bOk, "guard race feedback child: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(!prepared.m_jsGuards.value("complete", true),
          "guard race feedback child: merged guards incomplete");
    std::string strReason;
    check(!activeLearningEvidenceGuardsCurrent("proj1", prepared.m_jsGuards, source,
                                               strReason),
          "guard race feedback child: CAS rejects incomplete guards");
}

void checkTypedReject(TypedFixture &fixture, const std::string &strKind, const json &jsRef,
                      int nStatus, const std::string &strCode,
                      const std::string &strWhat) {
    PreparedEvidence prepared = fixture.prepare(strKind, jsRef);
    check(!prepared.m_bOk, strWhat + ": rejected");
    check(prepared.m_nStatus == nStatus,
          strWhat + ": status " + std::to_string(prepared.m_nStatus));
    check(prepared.m_strCode == strCode, strWhat + ": code " + prepared.m_strCode);
}

void testTypedRejections() {
    TypedFixture fixture;
    checkTypedReject(fixture, "record:annotation", fixture.m_jsTopWrongType, 422,
                     "record_result_type_mismatch", "typed wrong discriminator");
    checkTypedReject(fixture, "record:annotation", fixture.m_jsTopBadAnnotation, 422,
                     "annotation_digest_invalid", "typed annotation bad digest");
    checkTypedReject(fixture, "record:quality", fixture.m_jsTopBadQuality, 422,
                     "quality_review_qc_sha_mismatch", "typed quality qc mismatch");
    checkTypedReject(fixture, "record:training", fixture.m_jsTopSnapshotOnly, 422,
                     "training_usage_identity_missing", "typed training snapshot-only");
    checkTypedReject(fixture, "record:training", fixture.m_jsTopRunScope, 422,
                     "training_usage_scope_invalid", "typed training run scope");
    checkTypedReject(fixture, "record:validation", fixture.m_jsTopWrongScene, 422,
                     "validation_group_mismatch", "typed validation wrong group");
    checkTypedReject(fixture, "record:unknown", fixture.m_jsTopAnnotation, 400,
                     "invalid_kind", "typed unknown kind");
}

// ---- collection_episode ----

struct CollectionFixture {
    MemorySource m_source;
    std::string m_strRawPackage = std::string(32, '1');
    std::string m_strDerivedPackage = std::string(32, '2');
    std::string m_strControlPackage = std::string(32, '3');
    std::string m_strProvenancePackage = std::string(32, '4');
    std::string m_strDocPackage = std::string(32, 'b');
    std::string m_strEpisodeId = "robot_007/batch-collect/attempt-000001";
    std::string m_strTaskId = "pick_cup";
    std::string m_strSceneId = "table_01";
    std::string m_strBatchId = "batch-collect";
    std::string m_strRawPath = "episode_0.hdf5";
    std::string m_strDataPath = "data/chunk-000/episode_000000.parquet";
    std::string m_strInstruction = "pick up the cup";
    std::string m_strOperatorId = "operator_001";
    std::string m_strRobotId = "robot_007";
    std::string m_strStartedAt = "2026-10-14T08:00:00Z";
    std::string m_strRawSha;
    std::uint64_t m_u64DerivedVersion = 2;
    bool m_bWithDerived = true;
    json m_jsTaskRef = {{"collection_task_id", "collect-task-1"},
                        {"revision", 1},
                        {"sha256", std::string(64, 'a')}};
    json m_jsOrderRef = {{"execution_order_id", "collect-order-1"},
                         {"revision", 1},
                         {"sha256", std::string(64, 'b')}};
    json m_jsOriginalPin = json::object();
    json m_jsDerivedPin = json::object();
    json m_jsProvenance = json::object();
    json m_jsProvenanceRef = json::object();

    explicit CollectionFixture(bool bLargeRaw = false, bool bWithDerived = true)
        : m_bWithDerived(bWithDerived) {
        const std::string strRawBytes =
            bLargeRaw ? std::string(kActiveLearningEvidenceMaxArtifactBytes + 1, 'x')
                      : std::string("HDF5-RAW-EPISODE-BYTES");
        m_strRawSha = sp::sha256Hex(strRawBytes);
        const auto original = m_source.publish(
            m_strRawPackage, 1, {{m_strRawPath, "raw", strRawBytes}});
        m_jsOriginalPin = {{"package_id", m_strRawPackage},
                           {"version", 1},
                           {"manifest_digest", original.m_strManifestDigest},
                           {"path", m_strRawPath},
                           {"sha256", m_strRawSha}};
        if (bWithDerived) {
            const std::string strReport = sp::dumpJson(
                {{"schema_version", 1},
                 {"provenance",
                  {{"hdf5_digest", m_strRawSha},
                   {"lerobot_digest", sp::sha256Hex("LEROBOT")},
                   {"episode_map",
                    json::array({{{"episode_index", 0}, {"path", m_strRawPath}}})}}}});
            const std::string strData = "PARQUET-DATA-ENTRY";
            const json jsSource = {{"package_id", m_strRawPackage},
                                   {"version", 1},
                                   {"manifest_digest", original.m_strManifestDigest}};
            const auto derived = m_source.publish(
                m_strDerivedPackage, m_u64DerivedVersion,
                {{"conversion/report.json", "auxiliary", strReport},
                 {m_strDataPath, "auxiliary", strData}},
                jsSource);
            m_jsDerivedPin = {
                {"package_id", m_strDerivedPackage},
                {"version", m_u64DerivedVersion},
                {"manifest_digest", derived.m_strManifestDigest},
                {"path", m_strDataPath},
                {"sha256", sp::sha256Hex(strData)},
                {"episode_index", 0},
                {"data_entry_ref", {{"path", m_strDataPath},
                                    {"sha256", sp::sha256Hex(strData)}}}};
            m_source.m_mapQuality[m_strDerivedPackage + "/0"] =
                approvedQualityFlow(m_strBatchId, m_strTaskId, m_strSceneId,
                                    m_u64DerivedVersion);
        }
        const auto control = m_source.publish(
            m_strControlPackage, 1,
            {{"control/attempt.jsonl", "auxiliary", "CONTROL-TELEOP"}});
        const json jsControlRef =
            MemorySource::fullRef(control, "control/attempt.jsonl", "CONTROL-TELEOP");
        m_jsProvenance = {
            {"schema_version", 1},
            {"episode_id", m_strEpisodeId},
            {"task_id", m_strTaskId},
            {"scene_id", m_strSceneId},
            {"collection_batch_id", m_strBatchId},
            {"source_group_id", m_strRawSha},
            {"recording_status", "saved"},
            {"started_at", m_strStartedAt},
            {"outcome", "success"},
            {"outcome_source", "operator"},
            {"marked_by", m_strOperatorId},
            {"marked_at", "2026-10-14T08:02:00Z"},
            {"operator_id", m_strOperatorId},
            {"robot_id", m_strRobotId},
            {"instruction", m_strInstruction},
            {"collection_task_ref", m_jsTaskRef},
            {"execution_order_ref", m_jsOrderRef},
            {"control",
             {{"mode", "teleop_only"},
              {"coverage", "complete"},
              {"autonomous_intervals", 0},
              {"takeover_count", 0},
              {"evidence_ref", jsControlRef}}}};
        publishProvenance();
    }

    void publishProvenance() {
        const std::string strProvenance = sp::dumpJson(m_jsProvenance);
        const auto published = m_source.publish(
            m_strProvenancePackage, 1,
            {{"provenance/attempt.json", "auxiliary", strProvenance}});
        m_jsProvenanceRef = MemorySource::fullRef(
            published, "provenance/attempt.json", strProvenance);
    }

    json makeSavedDoc(bool bIncludeDerived = true) const {
        json jsDoc = {{"schema_version", 1},
                      {"episode_id", m_strEpisodeId},
                      {"task_id", m_strTaskId},
                      {"scene_id", m_strSceneId},
                      {"collection_batch_id", m_strBatchId},
                      {"recording_status", "saved"},
                      {"source_group_id", m_strRawSha},
                      {"original", m_jsOriginalPin},
                      {"provenance_ref", m_jsProvenanceRef},
                      {"operator_id", m_strOperatorId},
                      {"robot_id", m_strRobotId},
                      {"instruction", m_strInstruction},
                      {"started_at", m_strStartedAt},
                      {"collection_task_ref", m_jsTaskRef},
                      {"execution_order_ref", m_jsOrderRef}};
        if (bIncludeDerived && m_bWithDerived) {
            jsDoc["derived"] = m_jsDerivedPin;
        }
        return jsDoc;
    }

    json makeNotSavedDoc() const {
        return {{"schema_version", 1},
                {"episode_id", "robot_007/batch-collect/attempt-000002"},
                {"task_id", m_strTaskId},
                {"scene_id", m_strSceneId},
                {"collection_batch_id", m_strBatchId},
                {"recording_status", "not_saved"},
                {"operator_id", m_strOperatorId},
                {"robot_id", m_strRobotId},
                {"instruction", m_strInstruction},
                {"started_at", "2026-10-14T09:00:00Z"},
                {"collection_task_ref", m_jsTaskRef},
                {"execution_order_ref", m_jsOrderRef}};
    }

    PreparedEvidence prepare(const json &jsDoc, const char *szKind = "collection_episode") {
        const std::string strDoc = sp::dumpJson(jsDoc);
        const auto published =
            m_source.publish(m_strDocPackage, 1, {{"attempt.json", "auxiliary", strDoc}});
        const json jsRef = MemorySource::fullRef(published, "attempt.json", strDoc);
        return prepareActiveLearningEvidenceRecord("proj1", szKind, jsRef, m_source);
    }
};

void testCollectionEpisodeNotSaved() {
    CollectionFixture fixture(false, false);
    PreparedEvidence prepared = fixture.prepare(fixture.makeNotSavedDoc());
    check(prepared.m_bOk, "collection not_saved: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsRecord = prepared.m_jsRecord;
    check(jsRecord.value("kind", std::string()) == "collection_episode",
          "collection not_saved: kind");
    check(!jsRecord.value("delivered", true), "collection not_saved: not delivered");
    check(jsRecord.value("qualification", std::string()) == "excluded",
          "collection not_saved: excluded");
    check(hasString(jsRecord["reason_codes"], "not_saved"),
          "collection not_saved: reason code");
    check(jsRecord["source_group_id"].is_null(),
          "collection not_saved: no fabricated source group");
    check(jsRecord.value("operator_id", std::string()) == fixture.m_strOperatorId &&
              jsRecord.value("robot_id", std::string()) == fixture.m_strRobotId,
          "collection not_saved: actual operator/robot retained");
    check(jsRecord["collection_task_ref"].value("collection_task_id", std::string()) ==
              "collect-task-1" &&
              jsRecord["execution_order_ref"].value("execution_order_id",
                                                    std::string()) ==
                  "collect-order-1",
          "collection not_saved: canonical refs");
    check(prepared.m_jsGuards.value("complete", false) &&
              prepared.m_jsGuards.value("strict_fixed_pins", false),
          "collection not_saved: complete strict guards");
}

void testCollectionEpisodeSavedPendingConversion() {
    CollectionFixture fixture(false, false);
    PreparedEvidence prepared = fixture.prepare(fixture.makeSavedDoc());
    check(prepared.m_bOk, "collection pending conversion: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsRecord = prepared.m_jsRecord;
    check(jsRecord.value("delivered", false),
          "collection pending conversion: raw delivered");
    check(jsRecord.value("qualification", std::string()) == "pending",
          "collection pending conversion: pending");
    check(hasString(jsRecord["reason_codes"], "conversion_pending"),
          "collection pending conversion: reason");
    check(jsRecord.value("source_group_id", std::string()) == fixture.m_strRawSha,
          "collection pending conversion: canonical raw sha");
    check(jsRecord["derived"].is_null(),
          "collection pending conversion: no fabricated derived");
    check(jsRecord["verification"].value("byte_validation", std::string()) == "passed",
          "collection pending conversion: raw bytes verified");
    check(prepared.m_jsGuards.value("complete", false),
          "collection pending conversion: complete guards");
}

void testCollectionEpisodeSavedQualified() {
    CollectionFixture fixture;
    PreparedEvidence prepared = fixture.prepare(fixture.makeSavedDoc());
    check(prepared.m_bOk, "collection qualified: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsRecord = prepared.m_jsRecord;
    check(jsRecord.value("delivered", false) &&
              jsRecord.value("qualification", std::string()) == "qualified",
          "collection qualified: delivered and qualified");
    check(jsRecord.value("counts_toward_target", false),
          "collection qualified: counts toward target");
    check(jsRecord["reason_codes"].empty(), "collection qualified: no reason codes");
    check(jsRecord.value("annotation_version", std::uint64_t{0}) ==
              fixture.m_u64DerivedVersion,
          "collection qualified: exact annotation version");
    check(jsRecord["training_evidence_check"].value("instruction_matches", false) &&
              jsRecord["training_evidence_check"].value("robot_matches", false) &&
              jsRecord["training_evidence_check"].value("task_scene_batch_matches", false),
          "collection qualified: training evidence matches verified provenance");
    check(prepared.m_jsGuards.value("complete", false),
          "collection qualified: complete guards");
}

void testCollectionEpisodeCorruptDerivedDataNotQualified() {
    CollectionFixture fixture;
    fixture.m_source.m_setDigestFailPaths.insert(fixture.m_strDataPath);
    PreparedEvidence prepared = fixture.prepare(fixture.makeSavedDoc());
    check(prepared.m_bOk, "collection corrupt derived: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsRecord = prepared.m_jsRecord;
    check(jsRecord.value("delivered", false),
          "collection corrupt derived: raw still delivered");
    check(jsRecord.value("qualification", std::string()) == "pending" &&
              hasString(jsRecord["reason_codes"], "derived_bytes_digest_mismatch"),
          "collection corrupt derived: pending, not qualified");
    check(!jsRecord.value("counts_toward_target", true),
          "collection corrupt derived: does not count toward target");
}

void testCollectionEpisodeLargeRawStreamed() {
    CollectionFixture fixture(true, false);
    PreparedEvidence prepared = fixture.prepare(fixture.makeSavedDoc());
    check(prepared.m_bOk, "collection large raw: prepare ok");
    if (!prepared.m_bOk) {
        std::cerr << "  error=" << prepared.m_strCode << " " << prepared.m_strMessage << "\n";
        return;
    }
    const json &jsRecord = prepared.m_jsRecord;
    check(jsRecord.value("delivered", false),
          "collection large raw: delivered beyond 8 MiB");
    check(jsRecord["verification"].value("byte_validation", std::string()) == "passed",
          "collection large raw: actual digest verified");
    check(jsRecord.value("qualification", std::string()) == "pending",
          "collection large raw: conversion still pending");
}

void testCollectionEpisodeDescriptorInstructionConflict() {
    CollectionFixture fixture;
    json jsDoc = fixture.makeSavedDoc();
    jsDoc["instruction"] = "an arbitrary descriptor instruction";
    PreparedEvidence prepared = fixture.prepare(jsDoc);
    check(!prepared.m_bOk && prepared.m_nStatus == 409 &&
              prepared.m_strCode == "collection_episode_binding_mismatch",
          "collection instruction conflict: rejected as binding mismatch");
}

void testCollectionEpisodeOrderRefMismatch() {
    CollectionFixture fixture;
    json jsDoc = fixture.makeSavedDoc();
    jsDoc["execution_order_ref"]["sha256"] = std::string(64, 'e');
    PreparedEvidence prepared = fixture.prepare(jsDoc);
    check(!prepared.m_bOk && prepared.m_nStatus == 409 &&
              prepared.m_strCode == "collection_episode_binding_mismatch",
          "collection order ref mismatch: rejected");
}

void testCollectionEpisodeMarkedByMismatch() {
    CollectionFixture fixture;
    fixture.m_jsProvenance["marked_by"] = "someone_else";
    fixture.publishProvenance();
    PreparedEvidence prepared = fixture.prepare(fixture.makeSavedDoc());
    check(prepared.m_bOk, "collection marked_by mismatch: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(prepared.m_jsRecord.value("qualification", std::string()) == "pending" &&
              hasString(prepared.m_jsRecord["reason_codes"],
                        "outcome_marked_by_mismatch"),
          "collection marked_by mismatch: not qualified");
}

void testCollectionEpisodeTrainingEvidenceMismatch() {
    CollectionFixture fixture;
    fixture.m_source.m_mapQuality[fixture.m_strDerivedPackage + "/0"]
                             ["training_evidence"]["instruction"] = "different";
    PreparedEvidence prepared = fixture.prepare(fixture.makeSavedDoc());
    check(prepared.m_bOk, "collection training mismatch: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(prepared.m_jsRecord.value("qualification", std::string()) == "pending" &&
              hasString(prepared.m_jsRecord["reason_codes"],
                        "training_evidence_instruction_mismatch"),
          "collection training mismatch: platform-reviewed evidence wins");
}

void testCollectionEpisodeStaleRejectDoesNotCount() {
    CollectionFixture fixture;
    json jsFlow = approvedQualityFlow(fixture.m_strBatchId, fixture.m_strTaskId,
                                      fixture.m_strSceneId, 1);
    jsFlow["state"] = "QUARANTINED";
    jsFlow["review"]["decision"] = "REJECT_DATA";
    fixture.m_source.m_mapQuality[fixture.m_strDerivedPackage + "/0"] = jsFlow;
    PreparedEvidence prepared = fixture.prepare(fixture.makeSavedDoc());
    check(prepared.m_bOk, "collection stale reject: prepare ok");
    if (!prepared.m_bOk) {
        return;
    }
    check(prepared.m_jsRecord.value("qualification", std::string()) == "pending" &&
              hasString(prepared.m_jsRecord["reason_codes"],
                        "quality_flow_annotation_version_mismatch"),
          "collection stale reject: old annotation version stays pending");
}

void testCollectionEpisodeRejectsNonRawOriginal() {
    CollectionFixture fixture;
    const std::string strRawBytes = "HDF5-RAW-EPISODE-BYTES";
    const auto republished = fixture.m_source.publish(
        fixture.m_strRawPackage, 1,
        {{fixture.m_strRawPath, "auxiliary", strRawBytes}});
    fixture.m_jsOriginalPin["manifest_digest"] = republished.m_strManifestDigest;
    PreparedEvidence prepared = fixture.prepare(fixture.makeSavedDoc());
    check(!prepared.m_bOk && prepared.m_nStatus == 422 &&
              prepared.m_strCode == "collection_episode_original_unverifiable",
          "collection non-raw original: rejected");
}

}  // namespace

int main() {
    testInventoryClosure();
    testInventoryAnnotationOverlayChain();
    testInventoryAnnotationOverlayReportTamper();
    testUsageRequiresExplicitReferenceParentDigest();
    testUsageRequiresExplicitRootNull();
    testUsageCanonicalSourceGroup();
    testSourceGroupMismatch();
    testIsolationMembershipMismatch();
    testFeedbackPlannable();
    testRecordUnverified();
    testRecordUnresolvedEpisodeEvidence();
    testRecordVerifiedEpisodeApproved();
    testRecordVerifiedEpisodeQcMismatch();
    testRecordQualityRevocationCas();
    testRecordQualityReadConflict();
    testRecollectionRecheckStatusSplit();
    testRecollectionRecheckUnknownAndDeclaredRevoked();
    testRecollectionRecheckPinsOverlayParents();
    testTypedAnnotationResult();
    testTypedQualityResult();
    testTypedTrainingResult();
    testTypedValidationResult();
    testTypedValidationAuditOnly();
    testTypedValidationIncompleteRefs();
    testCollectionEpisodeNotSaved();
    testCollectionEpisodeSavedPendingConversion();
    testCollectionEpisodeSavedQualified();
    testCollectionEpisodeCorruptDerivedDataNotQualified();
    testCollectionEpisodeLargeRawStreamed();
    testCollectionEpisodeDescriptorInstructionConflict();
    testCollectionEpisodeOrderRefMismatch();
    testCollectionEpisodeMarkedByMismatch();
    testCollectionEpisodeTrainingEvidenceMismatch();
    testCollectionEpisodeStaleRejectDoesNotCount();
    testCollectionEpisodeRejectsNonRawOriginal();
    testTypedGuardsRejectPackageChangeAfterRead();
    testTypedGuardsRejectBlobChangeAfterRead();
    testTypedGuardsRejectBlobDisappearAfterRead();
    testTypedValidationGuardRejectsFeedbackChildChange();
    testTypedRejections();

    std::cout << "主动学习固定证据：" << g_nChecks << " 项检查，失败 " << g_nFailures
              << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
