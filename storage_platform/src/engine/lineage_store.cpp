/**
 * @file lineage_store.cpp
 * @brief 血缘规范记录键布局与原子批次写入。
 *
 * 约束：
 *   - 事实身份是 (project, producer.component, record_id)；摘要只用于区分同身份内容。
 *   - 事实、实体、边、项目序号与调用方附带的任务/逐项记录在同一 WriteBatch 提交。
 *   - 同身份异摘要写矛盾组并保留首次事实，不覆盖、不按时间取最新。
 *   - ingestRecordsWithPlan 只在结算后追加 extras，且 (CF,key) 冲突整批拒绝，
 *     不允许计划改写本批事实/序号。
 */

#include "engine/lineage_store.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/log.h"
#include "engine/command.h"
#include "engine/engine_lineage_projection.h"
#include "engine/keycodec.h"
#include "engine/lineage.h"
#include "engine/lineage_cv13.h"
#include "engine/metastate.h"
#include "engine/metastate_internal.h"

namespace sp::engine::lineage {
namespace {

std::optional<Json> readJson(MetaState &meta, const std::string &strKey) {
    const std::optional<std::string> optValue =
        meta.getGeneric(metastate_detail::kCfMeta, strKey);
    if (!optValue.has_value()) {
        return std::nullopt;
    }
    try {
        return parseJsonStrict(*optValue, "血缘记录 " + strKey);
    } catch (const std::exception &ex) {
        logWarn("engine.lineage_record_corrupt", {{"key", strKey}, {"error", ex.what()}});
        return std::nullopt;
    }
}

/**
 * @brief 全局功能记录的规范编码（旧 cv11 字节形状 + 可选原子标记）。
 *
 * 标记为 false 时不写 `atomic_outbox`，与历史 `writeFeature` 逐字节一致；标记为 true
 * 时额外写布尔字段。`dumpJson` 的键序由 Json（有序 map）固定，调用方不需要做字段排序。
 */
std::string encodeFeatureRecord(bool bEnabled, uint64_t u64Revision, bool bAtomicOutbox) {
    Json jsRecord = {{"schema_version", 1},
                     {"enabled", bEnabled},
                     {"revision", u64Revision}};
    if (bAtomicOutbox) {
        jsRecord["atomic_outbox"] = true;
    }
    return dumpJson(jsRecord);
}

bool decodeU64(const std::string &strValue, uint64_t &u64Out) {
    const char *pBegin = strValue.data();
    const char *pEnd = pBegin + strValue.size();
    const auto result = std::from_chars(pBegin, pEnd, u64Out);
    return result.ec == std::errc() && result.ptr == pEnd;
}

/** @brief 单次前缀扫描的页大小：只影响内存峰值，不改变最终顺序或预算。 */
constexpr size_t kSnapshotScanPage = 4096;

/**
 * @brief 在只读快照上枚举完整前缀，顺序与 `MetaState::scanGeneric` 一致。
 *
 * 任一分页读取失败都清空输出并返回 false：快照读路径不得把「读不到」伪装成「没有记录」。
 */
bool scanSnapshotPrefix(const MetaStateReadSnapshot &snapshot, const std::string &strPrefix,
                        std::vector<MetaStateReadSnapshot::Entry> &vOut) {
    vOut.clear();
    std::string strAfterKey;
    for (;;) {
        const MetaStateReadSnapshot::Page page = snapshot.scan(
            metastate_detail::kCfMeta, strPrefix, strAfterKey, kSnapshotScanPage);
        if (!page.m_bOk) {
            vOut.clear();
            return false;
        }
        vOut.insert(vOut.end(), page.m_vEntries.begin(), page.m_vEntries.end());
        if (!page.m_bTruncated) {
            return true;
        }
        if (page.m_vEntries.empty()) {
            // 上限为正却没有任何进展：无法继续分页，按读取失败处理而不是返回残缺集合。
            vOut.clear();
            return false;
        }
        strAfterKey = page.m_vEntries.back().m_strKey;
    }
}

/** @brief 在项目内按 record_id 跨 producer 查找身份（跨 producer 伪造判定）。 */
std::optional<std::pair<std::string, Json>> findIdentityAnyProducer(
    MetaState &meta, const std::string &strProjectId, const std::string &strRecordId) {
    const std::string strPrefix = "lineage/record/" + encodeSegment(strProjectId) + "/";
    const std::string strSuffix = "/" + encodeSegment(strRecordId);
    for (const MetaState::RawEntry &entry :
         meta.scanGenericWithKeys(metastate_detail::kCfMeta, strPrefix)) {
        if (entry.m_strKey.size() <= strPrefix.size() + strSuffix.size() ||
            !entry.m_strKey.ends_with(strSuffix)) {
            continue;
        }
        // 键：prefix + <seg(component)> + <seg(record_id)>；末段已是 record_id。
        const std::string strMid =
            entry.m_strKey.substr(strPrefix.size(),
                                  entry.m_strKey.size() - strPrefix.size() - strSuffix.size());
        const auto optComponent = decodeSegment(strMid);
        try {
            const Json jsEntry = parseJsonStrict(entry.m_strValue, "identity");
            return std::make_pair(optComponent.value_or(std::string()), jsEntry);
        } catch (const std::exception &) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

/** @brief 沿 correction.supersedes 回溯祖先事实（有界 32 层）。 */
bool collectCorrectionAncestors(MetaState &meta, const std::string &strProjectId,
                                const std::string &strComponent, const std::string &strRecordId,
                                std::vector<Json> &vAncestors, std::string &strError) {
    std::string strCurrent = strRecordId;
    std::set<std::string> setSeen;
    while (!strCurrent.empty() && vAncestors.size() < 32) {
        if (!setSeen.insert(strCurrent).second) {
            strError = "更正链成环";
            return false;
        }
        const auto optIdentity = readJson(
            meta, LineageStore::identityKey(strProjectId, strComponent, strCurrent));
        if (!optIdentity.has_value()) {
            return true;
        }
        const std::string strSha = optIdentity->value("record_sha256", "");
        const auto optFact =
            readJson(meta, LineageStore::factKey(strProjectId, strCurrent, strSha));
        if (!optFact.has_value()) {
            return true;
        }
        vAncestors.push_back(*optFact);
        const Json jsCorrection = optFact->value("correction", Json());
        strCurrent = jsCorrection.is_object()
                         ? jsCorrection.value("supersedes_record_id", "")
                         : std::string();
    }
    return true;
}

std::string entityStateFor(bool bSubject) { return bSubject ? "KNOWN" : "PENDING_REFERENCE"; }

std::string conflictIdFor(const std::string &strProjectId, const std::string &strComponent,
                          const std::string &strRecordId) {
    return sha256Hex(canonicalJson({{"project_id", strProjectId},
                                    {"producer", strComponent},
                                    {"record_id", strRecordId}}))
        .substr(0, 32);
}

/** @brief 已校验并计算摘要的输入记录（legacy 与 cv26 共用准备口径）。 */
struct Prepared {
    ProjectedRecord m_record;
    std::string m_strSha;
    std::string m_strEnvelope;
};

bool prepareRecords(const std::vector<ProjectedRecord> &vRecords,
                    std::vector<Prepared> &vPrepared, std::string &strError) {
    vPrepared.clear();
    vPrepared.reserve(vRecords.size());
    for (size_t nIndex = 0; nIndex < vRecords.size(); ++nIndex) {
        const ProjectedRecord &record = vRecords[nIndex];
        if (record.m_strRecordType.empty() || record.m_strRecordId.empty() ||
            record.m_strProducerComponent.empty() || record.m_strProducerVersion.empty() ||
            !record.m_jsPayload.is_object() || !record.m_vLinks.is_array() ||
            !record.m_vGaps.is_array()) {
            strError = "记录 " + std::to_string(nIndex) + " 缺少必需字段";
            return false;
        }
        if (!record.m_jsSubject.is_null()) {
            std::string strRefError;
            if (!validateEntityRef(record.m_jsSubject, strRefError)) {
                strError = "记录 " + std::to_string(nIndex) + " 的 subject 非法：" + strRefError;
                return false;
            }
        }
        for (const Json &jsLink : record.m_vLinks) {
            std::string strLinkError;
            if (!validateRelationAssertion(jsLink, strLinkError)) {
                strError = "记录 " + std::to_string(nIndex) + " 的关系非法：" + strLinkError;
                return false;
            }
        }
        const Json jsEnvelope = {
            {"record_type", record.m_strRecordType},
            {"record_id", record.m_strRecordId},
            {"producer",
             {{"component", record.m_strProducerComponent},
              {"version", record.m_strProducerVersion}}},
            {"occurred_at", record.m_jsOccurredAt},
            {"event_seq", record.m_jsEventSeq},
            {"correction", record.m_jsCorrection},
            {"payload", record.m_jsPayload},
        };
        std::string strSubsetError;
        if (!validateLineageSubset(jsEnvelope, strSubsetError)) {
            strError = "记录 " + std::to_string(nIndex) + " 不能计算摘要：" + strSubsetError;
            return false;
        }
        vPrepared.push_back(
            Prepared{record, sha256Hex(canonicalJson(jsEnvelope)), dumpJson(jsEnvelope)});
    }
    return true;
}

/** @brief 依赖/父链校验用的候选事实形状。 */
Json candidateFactJson(const Prepared &prepared) {
    const ProjectedRecord &record = prepared.m_record;
    return {{"record_type", record.m_strRecordType},
            {"record_id", record.m_strRecordId},
            {"producer",
             {{"component", record.m_strProducerComponent},
              {"version", record.m_strProducerVersion}}},
            {"correction", record.m_jsCorrection},
            {"subject", record.m_jsSubject},
            {"record_sha256", prepared.m_strSha}};
}

/** @brief 记录自身的 received_at（复核保留原值）；空则用批次时间。 */
std::string receivedAtFor(const ProjectedRecord &record, const std::string &strBatchReceivedAt) {
    return record.m_strReceivedAt.empty() ? strBatchReceivedAt : record.m_strReceivedAt;
}

/** @brief 向矛盾组追加一个摘要变体；legacy 与 cv26 共用。 */
void appendConflictVariant(const std::string &strProjectId, const std::string &strReceivedAt,
                           MetaState &meta, std::map<std::string, Json> &mapConflicts,
                           const std::string &strConflictId, const Json &jsSubject,
                           const std::string &strSha, const std::string &strComponent,
                           const std::string &strVersion, const std::string &strRecordId,
                           bool bInsertIfExisting) {
    Json jsConflict =
        mapConflicts.contains(strConflictId)
            ? mapConflicts[strConflictId]
            : readJson(meta, LineageStore::conflictKey(strProjectId, strConflictId))
                  .value_or(Json::object());
    const bool bCreated = jsConflict.empty();
    if (bCreated) {
        jsConflict = {{"schema_version", 1},
                      {"conflict_id", strConflictId},
                      {"project_id", strProjectId},
                      {"revision", 1},
                      {"subject", jsSubject},
                      {"state", "OPEN"},
                      {"reason_code", "IMMUTABLE_CONFLICT"},
                      {"variants", Json::array()},
                      {"history", Json::array()},
                      {"created_at", strReceivedAt}};
    }
    bool bVariantExists = false;
    for (const Json &jsVariant : jsConflict["variants"]) {
        if (jsVariant.value("record_sha256", "") == strSha) {
            bVariantExists = true;
        }
    }
    if (!bVariantExists && (bCreated || bInsertIfExisting)) {
        jsConflict["variants"].push_back(
            {{"record_sha256", strSha},
             {"evidence_id", evidenceId(strProjectId, strComponent, strRecordId, strSha)},
             {"record_id", strRecordId},
             {"producer", {{"component", strComponent}, {"version", strVersion}}}});
        if (!bCreated) {
            jsConflict["revision"] = jsConflict.value("revision", uint64_t{1}) + 1;
        }
    }
    mapConflicts[strConflictId] = jsConflict;
}

/** @brief 同身份异摘要：旧摘要 + 当前摘要；legacy 与 cv26 共用。 */
void appendIdentityConflict(const Prepared &prepared, const std::string &strProjectId,
                            const std::string &strReceivedAt, MetaState &meta,
                            std::map<std::string, Json> &mapConflicts,
                            const std::string &strOldSha, const std::string &strOldComponent,
                            const std::string &strOldVersion, const std::string &strOldRecordId) {
    const ProjectedRecord &record = prepared.m_record;
    if (record.m_jsSubject.is_null()) {
        return;
    }
    const std::string strConflictId =
        conflictIdFor(strProjectId, record.m_strProducerComponent, record.m_strRecordId);
    // HEAD 语义：旧摘要只在新建组时插入；已存在组（如 PARALLEL_CORRECTION）不得补旧摘要。
    appendConflictVariant(strProjectId, strReceivedAt, meta, mapConflicts, strConflictId,
                          record.m_jsSubject, strOldSha, strOldComponent, strOldVersion,
                          strOldRecordId, false);
    appendConflictVariant(strProjectId, strReceivedAt, meta, mapConflicts, strConflictId,
                          record.m_jsSubject, prepared.m_strSha, record.m_strProducerComponent,
                          record.m_strProducerVersion, record.m_strRecordId, true);
}

/** @brief 等待父到达的更正项写入 pending 反向索引；legacy 与 cv26 共用。 */
void appendPendingWaiter(const Prepared &prepared, const std::string &strProjectId,
                         const std::string &strSupersedes, const std::string &strBatchReceivedAt,
                         bool bIncludeSource, MetaState &meta,
                         std::map<std::string, std::string> &mapPuts) {
    const ProjectedRecord &record = prepared.m_record;
    const std::string strWaitKey = LineageStore::pendingKey(
        strProjectId, record.m_strProducerComponent + "|" + strSupersedes);
    Json jsWait = mapPuts.contains(strWaitKey)
                      ? parseJsonStrict(mapPuts[strWaitKey], "pending waiters")
                      : readJson(meta, strWaitKey).value_or(Json::object());
    if (jsWait.empty()) {
        jsWait = {{"project_id", strProjectId},
                  {"parent_ref", record.m_strProducerComponent + "|" + strSupersedes},
                  {"items", Json::array()}};
    }
    bool bExists = false;
    for (const Json &jsItem : jsWait["items"]) {
        if (jsItem.value("record_id", "") == record.m_strRecordId) {
            bExists = true;
        }
    }
    if (!bExists) {
        Json jsItem = {{"record_type", record.m_strRecordType},
                       {"record_id", record.m_strRecordId},
                       {"producer_component", record.m_strProducerComponent},
                       {"producer_version", record.m_strProducerVersion},
                       {"supersedes_record_id", strSupersedes},
                       {"record", parseJsonStrict(prepared.m_strEnvelope, "waiter record")},
                       {"subject", record.m_jsSubject},
                       {"links", record.m_vLinks},
                       {"gaps", record.m_vGaps},
                       {"received_at", receivedAtFor(record, strBatchReceivedAt)}};
        if (bIncludeSource) {
            jsItem["source"] = record.m_jsSource;
        }
        jsWait["items"].push_back(std::move(jsItem));
    }
    mapPuts[strWaitKey] = dumpJson(jsWait);
}

/** @brief 一条 accepted 记录的全部落盘写入；legacy 与 cv26 只有 mode 差异。 */
struct AcceptedWriteContext {
    MetaState &m_meta;
    const std::string &m_strProjectId;
    const std::string &m_strBatchReceivedAt;
    uint64_t m_u64Generation = 1;
    uint64_t m_u64BuildingGeneration = 0;
    std::map<std::string, std::string> &m_mapPuts;
    std::map<std::string, Json> &m_mapEntityRecords;
    std::set<std::string> &m_setEntityKeys;
    std::set<std::string> &m_setEdgeKeys;
    std::map<std::string, Json> &m_mapConflicts;
    IngestOutcome &m_outcome;
    bool m_bBatchFirstWaiters = false;
    size_t m_nWaiterCap = 100;
    bool m_bBatchFirstEdges = false;
};

void appendAcceptedRecord(const Prepared &prepared, uint64_t u64Seq,
                          AcceptedWriteContext &ctx) {
    const ProjectedRecord &record = prepared.m_record;
    const std::string strReceivedAt = receivedAtFor(record, ctx.m_strBatchReceivedAt);
    const Json jsFactRecord = {{"schema_version", 1},
                               {"record_sha256", prepared.m_strSha},
                               {"record_type", record.m_strRecordType},
                               {"record_id", record.m_strRecordId},
                               {"producer",
                                {{"component", record.m_strProducerComponent},
                                 {"version", record.m_strProducerVersion}}},
                               {"occurred_at", record.m_jsOccurredAt},
                               {"event_seq", record.m_jsEventSeq},
                               {"correction", record.m_jsCorrection},
                               {"first_seq", u64Seq},
                               {"received_at", strReceivedAt},
                               {"source", record.m_jsSource},
                               {"subject", record.m_jsSubject},
                               {"links", record.m_vLinks},
                               {"gaps", record.m_vGaps},
                               {"payload", record.m_jsPayload}};
    ctx.m_mapPuts[LineageStore::factKey(ctx.m_strProjectId, record.m_strRecordId,
                                        prepared.m_strSha)] = dumpJson(jsFactRecord);
    ctx.m_mapPuts[LineageStore::identityKey(ctx.m_strProjectId, record.m_strProducerComponent,
                                             record.m_strRecordId)] =
        dumpJson({{"record_sha256", prepared.m_strSha}, {"first_seq", u64Seq}});
    if (!record.m_jsCorrection.is_null() && record.m_jsCorrection.is_object() &&
        !record.m_jsSubject.is_null()) {
        const std::string strSupersedes =
            record.m_jsCorrection.value("supersedes_record_id", "");
        if (!strSupersedes.empty()) {
            const std::string strIndexKey = LineageStore::correctionIndexKey(
                ctx.m_strProjectId, record.m_strProducerComponent + "|" + strSupersedes);
            Json jsIndex = ctx.m_mapPuts.contains(strIndexKey)
                               ? parseJsonStrict(ctx.m_mapPuts[strIndexKey], "correction index")
                               : readJson(ctx.m_meta, strIndexKey).value_or(Json::object());
            if (jsIndex.empty()) {
                jsIndex = {{"project_id", ctx.m_strProjectId}, {"children", Json::array()}};
            }
            std::vector<std::string> vOtherChildren;
            for (const Json &jsChild : jsIndex["children"]) {
                const std::string strChild = jsChild.value("record_id", "");
                if (!strChild.empty() && strChild != record.m_strRecordId) {
                    vOtherChildren.push_back(strChild);
                }
            }
            bool bChildExists = false;
            for (const Json &jsChild : jsIndex["children"]) {
                if (jsChild.value("record_id", "") == record.m_strRecordId) {
                    bChildExists = true;
                }
            }
            if (!bChildExists) {
                jsIndex["children"].push_back({{"record_id", record.m_strRecordId},
                                               {"record_sha256", prepared.m_strSha},
                                               {"first_seq", u64Seq}});
            }
            ctx.m_mapPuts[strIndexKey] = dumpJson(jsIndex);
            if (!vOtherChildren.empty()) {
                const std::string strConflictId = conflictIdFor(
                    ctx.m_strProjectId, record.m_strProducerComponent, strSupersedes);
                Json jsConflict =
                    ctx.m_mapConflicts.contains(strConflictId)
                        ? ctx.m_mapConflicts[strConflictId]
                        : readJson(ctx.m_meta,
                                   LineageStore::conflictKey(ctx.m_strProjectId, strConflictId))
                              .value_or(Json::object());
                if (jsConflict.empty()) {
                    jsConflict = {{"schema_version", 1},
                                  {"conflict_id", strConflictId},
                                  {"project_id", ctx.m_strProjectId},
                                  {"revision", 1},
                                  {"subject", record.m_jsSubject},
                                  {"state", "OPEN"},
                                  {"reason_code", "PARALLEL_CORRECTION"},
                                  {"variants", Json::array()},
                                  {"history", Json::array()},
                                  {"created_at", strReceivedAt}};
                }
                const auto fnAddVariant = [&](const std::string &strChildId,
                                              const std::string &strSha) {
                    for (const Json &jsVariant : jsConflict["variants"]) {
                        if (jsVariant.value("record_sha256", "") == strSha) {
                            return;
                        }
                    }
                    jsConflict["variants"].push_back(
                        {{"record_sha256", strSha},
                         {"evidence_id", evidenceId(ctx.m_strProjectId,
                                                    record.m_strProducerComponent, strChildId,
                                                    strSha)},
                         {"record_id", strChildId},
                         {"producer", {{"component", record.m_strProducerComponent},
                                       {"version", record.m_strProducerVersion}}}});
                    jsConflict["revision"] = jsConflict.value("revision", uint64_t{1}) + 1;
                };
                for (const Json &jsChild : jsIndex["children"]) {
                    fnAddVariant(jsChild.value("record_id", ""),
                                 jsChild.value("record_sha256", ""));
                }
                ctx.m_mapConflicts[strConflictId] = jsConflict;
            }
        }
    }
    {
        const std::string strWaitKey = LineageStore::pendingKey(
            ctx.m_strProjectId, record.m_strProducerComponent + "|" + record.m_strRecordId);
        std::optional<Json> optWaiters;
        if (ctx.m_bBatchFirstWaiters && ctx.m_mapPuts.contains(strWaitKey)) {
            optWaiters = parseJsonStrict(ctx.m_mapPuts[strWaitKey], "pending waiters");
        } else {
            optWaiters = readJson(ctx.m_meta, strWaitKey);
        }
        if (optWaiters.has_value() && optWaiters->is_object()) {
            Json jsQueue = {{"project_id", ctx.m_strProjectId},
                            {"parent_record_id", record.m_strRecordId},
                            {"parent_seq", u64Seq},
                            {"items", Json::array()}};
            size_t nQueued = 0;
            for (const Json &jsWaiter : optWaiters->value("items", Json::array())) {
                if (nQueued >= ctx.m_nWaiterCap) {
                    break;
                }
                Json jsQueued = jsWaiter;
                jsQueued["expected_parent_sha256"] = prepared.m_strSha;
                jsQueue["items"].push_back(std::move(jsQueued));
                ++nQueued;
            }
            if (nQueued > 0) {
                ctx.m_mapPuts["lineage/review/" + encodeSegment(ctx.m_strProjectId) + "/" +
                              std::to_string(u64Seq)] = dumpJson(jsQueue);
            }
        }
    }

    std::vector<std::pair<Json, bool>> vRefs;
    if (!record.m_jsSubject.is_null()) {
        vRefs.emplace_back(record.m_jsSubject, true);
    }
    for (const Json &jsLink : record.m_vLinks) {
        vRefs.emplace_back(jsLink["from"], false);
        vRefs.emplace_back(jsLink["to"], false);
    }
    for (const auto &pairRef : vRefs) {
        const std::string strNodeId = nodeId(ctx.m_strProjectId, pairRef.first);
        const std::string strEntityKey = LineageStore::entityKey(ctx.m_strProjectId, strNodeId);
        const bool bSubject = pairRef.second;
        Json jsEntity = {{"schema_version", 1},
                         {"node_id", strNodeId},
                         {"ref", pairRef.first},
                         {"state", entityStateFor(bSubject)},
                         {"first_seq", u64Seq},
                         {"generation", ctx.m_u64Generation},
                         {"revisions",
                          Json::array({{{"seq", u64Seq}, {"state", entityStateFor(bSubject)}}})}};
        Json jsOld = Json::object();
        bool bHasOld = false;
        const auto iterBatch = ctx.m_mapEntityRecords.find(strEntityKey);
        if (iterBatch != ctx.m_mapEntityRecords.end()) {
            jsOld = iterBatch->second;
            bHasOld = true;
        } else {
            const std::optional<Json> optExisting = readJson(ctx.m_meta, strEntityKey);
            if (optExisting.has_value() && optExisting->is_object()) {
                jsOld = *optExisting;
                bHasOld = true;
            }
        }
        if (bHasOld) {
            const std::string strOldState = jsOld.value("state", "");
            if (strOldState == "KNOWN" || !bSubject) {
                continue;
            }
            jsEntity["first_seq"] = jsOld.value("first_seq", uint64_t{0});
            Json jsRevisions = jsOld.value("revisions", Json::array());
            if (jsRevisions.empty()) {
                jsRevisions.push_back({{"seq", jsEntity["first_seq"]}, {"state", strOldState}});
            }
            jsRevisions.push_back({{"seq", u64Seq}, {"state", entityStateFor(bSubject)}});
            jsEntity["revisions"] = jsRevisions;
        }
        ctx.m_mapEntityRecords[strEntityKey] = jsEntity;
        if (ctx.m_u64BuildingGeneration > 0) {
            ctx.m_mapPuts[LineageStore::buildingEntityKey(
                ctx.m_strProjectId, ctx.m_u64BuildingGeneration, strNodeId)] =
                dumpJson(jsEntity);
        }
        if (ctx.m_setEntityKeys.insert(strEntityKey).second) {
            ++ctx.m_outcome.m_nEntities;
        }
    }
    for (const Json &jsLink : record.m_vLinks) {
        const std::string strRelationId =
            relationId(ctx.m_strProjectId, jsLink["from"], jsLink["to"],
                       jsLink["type"].get<std::string>(), jsLink["scope"].get<std::string>(),
                       prepared.m_strSha);
        const std::string strEdgeKey =
            LineageStore::edgeKey(ctx.m_strProjectId, strRelationId);
        if ((ctx.m_bBatchFirstEdges && ctx.m_mapPuts.contains(strEdgeKey)) ||
            readJson(ctx.m_meta, strEdgeKey).has_value()) {
            continue;
        }
        const std::string strEvidence =
            evidenceId(ctx.m_strProjectId, record.m_strProducerComponent, record.m_strRecordId,
                       prepared.m_strSha);
        const Json jsEdge = {{"schema_version", 1},
                             {"relation_id", strRelationId},
                             {"type", jsLink["type"]},
                             {"from_node_id", nodeId(ctx.m_strProjectId, jsLink["from"])},
                             {"to_node_id", nodeId(ctx.m_strProjectId, jsLink["to"])},
                             {"scope", jsLink["scope"]},
                             {"input_roles", jsLink["input_roles"]},
                             {"record_type", record.m_strRecordType},
                             {"record_id", record.m_strRecordId},
                             {"producer_component", record.m_strProducerComponent},
                             {"evidence_id", strEvidence},
                             {"fact_sha256", prepared.m_strSha},
                             {"valid_from_seq", u64Seq},
                             {"valid_to_seq", nullptr},
                             {"generation", ctx.m_u64Generation}};
        ctx.m_mapPuts[strEdgeKey] = dumpJson(jsEdge);
        if (ctx.m_u64BuildingGeneration > 0) {
            ctx.m_mapPuts[LineageStore::buildingEdgeKey(
                ctx.m_strProjectId, ctx.m_u64BuildingGeneration, strRelationId)] =
                dumpJson(jsEdge);
        }
        if (ctx.m_setEdgeKeys.insert(strEdgeKey).second) {
            ++ctx.m_outcome.m_nEdges;
        }
    }
}

/** @brief 基础写集合 + plan extras + applyBatch 的共享提交逻辑。 */
bool commitBatchWithPlan(MetaState &meta, const MetaStateReadSnapshot &snapshot,
                         const std::string &strProjectId,
                         const std::map<std::string, std::string> &mapPuts,
                         const LineageWritePlan &plan, IngestOutcome &outcome,
                         std::string &strError) {
    const std::string &strBaseCf = MetaState::cfMeta();
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.reserve(mapPuts.size());
    for (const auto &pairPut : mapPuts) {
        vWrites.push_back(MetaState::rawPut(strBaseCf, pairPut.first, pairPut.second));
    }
    if (plan) {
        std::vector<MetaState::RawWrite> vExtras;
        std::string strPlanError;
        if (!plan(outcome, vExtras, strPlanError)) {
            strError = strPlanError.empty() ? "血缘写入计划拒绝" : strPlanError;
            return false;
        }
        struct SeenKey {
            std::string m_strCf;
            std::string m_strKey;
            bool operator<(const SeenKey &other) const {
                if (m_strCf != other.m_strCf) {
                    return m_strCf < other.m_strCf;
                }
                return m_strKey < other.m_strKey;
            }
        };
        std::set<SeenKey> setSeen;
        for (const auto &pairPut : mapPuts) {
            setSeen.insert(SeenKey{strBaseCf, pairPut.first});
        }
        for (const MetaState::RawWrite &writeExtra : vExtras) {
            if (writeExtra.m_strCf.empty() || writeExtra.m_strKey.empty()) {
                strError = "血缘写入计划给出了空 CF 或空键";
                return false;
            }
            if (!setSeen.insert(SeenKey{writeExtra.m_strCf, writeExtra.m_strKey}).second) {
                strError = writeExtra.m_bDelete
                               ? "血缘写入计划删除了本批已有键: " + writeExtra.m_strKey
                               : "血缘写入计划与基础写集合冲突: " + writeExtra.m_strKey;
                return false;
            }
        }
        vWrites.insert(vWrites.end(), vExtras.begin(), vExtras.end());
    }
    if (vWrites.empty()) {
        return true;
    }
    // CV46：canonical 实体/边变更必须与同批的 active/building 投影镜像一起提交。
    // 使用本次写入的同一读快照读取 selector，不按分页 EOF 决定是否镜像。
    {
        std::string strMirrorError;
        if (!lineage_projection::appendLineageProjectionMirrorWrites(
                snapshot, strProjectId, vWrites, strMirrorError)) {
            strError = strMirrorError.empty() ? "血缘投影镜像失败" : strMirrorError;
            return false;
        }
    }
    if (!meta.applyBatch(vWrites)) {
        strError = "血缘批次落盘失败";
        return false;
    }
    return true;
}

/**
 * @brief kConsistent 登记：依赖就绪队列 + 冻结身份 winner。
 *
 * 规则（与 legacy 的差异仅在 cv26 路径）：
 *   - 只有 DB 事实或本批**已实际接受并冻结**的 winner 才能作为父事实来源；
 *     不存在“先引用候选、后按输入序改判 winner”的二次裁决。
 *   - 就绪记录按输入序优先处理；同身份无依赖时首输入胜出；等待父的候选用
 *     确定性的 first-ready 规则（谁先就绪谁冻结 winner），冻结后不再改判。
 *   - 更正父未到达时按外部缺失 pending；批内候选全部无法到达且无 pending 可达时
 *     invalid（避免更正环永久 pending）。
 *   - 状态按原始输入序回填；事实/实体/边/队列仍走共享 writer，单次 applyBatch。
 */
bool ingestRecordsConsistent(
    LineageStore &store, MetaState &meta, const std::string &strProjectId,
    const std::vector<ProjectedRecord> &vRecords, const std::string &strReceivedAt,
    const std::vector<std::pair<std::string, std::string>> &vExtraPuts,
    const LineageWritePlan &plan, IngestOutcome &outcome, std::string &strError) {
    outcome = IngestOutcome{};
    MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
    if (!snapshot.valid()) {
        strError = "登记序号读取失败";
        return false;
    }
    if (!store.readRegistrationSeq(snapshot, strProjectId, outcome.m_u64RegistrationSeq)) {
        strError = "登记序号读取失败";
        return false;
    }
    std::vector<Prepared> vPrepared;
    if (!prepareRecords(vRecords, vPrepared, strError)) {
        return false;
    }
    const size_t nCount = vPrepared.size();
    std::vector<std::string> vStatus(nCount);  // 空 = 尚未裁决
    std::vector<bool> vQueued(nCount, false);
    std::vector<bool> vDeferredCrossProducer(nCount, false);
    std::map<std::string, std::vector<size_t>> mapCandidates;
    std::map<std::string, std::vector<size_t>> mapDependents;
    std::multimap<std::string, size_t> multimapByRecordId;
    for (size_t nIndex = 0; nIndex < nCount; ++nIndex) {
        const ProjectedRecord &record = vPrepared[nIndex].m_record;
        mapCandidates[LineageStore::identityKey(strProjectId, record.m_strProducerComponent,
                                                record.m_strRecordId)]
            .push_back(nIndex);
        multimapByRecordId.emplace(record.m_strRecordId, nIndex);
    }
    const auto fnSupersedes = [](const Prepared &prepared) -> std::string {
        const auto iter = prepared.m_record.m_jsCorrection.find("supersedes_record_id");
        if (iter == prepared.m_record.m_jsCorrection.end() || !iter->is_string()) {
            return std::string();
        }
        return iter->get<std::string>();
    };
    const auto fnFactSupersedes = [](const Json &jsFact) -> std::string {
        const auto iterCorrection = jsFact.find("correction");
        if (iterCorrection == jsFact.end() || !iterCorrection->is_object()) {
            return std::string();
        }
        const auto iter = iterCorrection->find("supersedes_record_id");
        if (iter == iterCorrection->end() || !iter->is_string()) {
            return std::string();
        }
        return iter->get<std::string>();
    };
    const auto fnFactSubject = [](const Json &jsFact) -> Json {
        const auto iter = jsFact.find("subject");
        return iter == jsFact.end() ? Json() : *iter;
    };
    const auto fnFactRecordId = [](const Json &jsFact) -> std::string {
        const auto iter = jsFact.find("record_id");
        return (iter != jsFact.end() && iter->is_string()) ? iter->get<std::string>()
                                                            : std::string();
    };
    const auto fnKeyOf = [&](size_t nIndex) {
        const ProjectedRecord &record = vPrepared[nIndex].m_record;
        return LineageStore::identityKey(strProjectId, record.m_strProducerComponent,
                                         record.m_strRecordId);
    };
    // 固定点外部不写 DB：本函数只在最后 applyBatch，点查可缓存。
    std::map<std::string, std::optional<Json>> mapDbIdentityCache;
    std::map<std::string, std::optional<Json>> mapDbFactCache;
    const auto fnDbIdentity = [&](const std::string &strKey) -> const std::optional<Json> & {
        const auto iter = mapDbIdentityCache.find(strKey);
        if (iter != mapDbIdentityCache.end()) {
            return iter->second;
        }
        return mapDbIdentityCache.emplace(strKey, readJson(meta, strKey)).first->second;
    };
    const auto fnDbFact = [&](const std::string &strKey) -> const std::optional<Json> & {
        const auto iter = mapDbFactCache.find(strKey);
        if (iter != mapDbFactCache.end()) {
            return iter->second;
        }
        return mapDbFactCache.emplace(strKey, readJson(meta, strKey)).first->second;
    };
    // 冻结的 winner：事实、摘要、原索引。只在首次接受时写入，之后不再改判。
    std::map<std::string, Json> mapFrozenFact;
    std::map<std::string, std::string> mapFrozenSha;
    std::map<std::string, size_t> mapFrozenIndex;
    std::set<std::string> setAcceptedIdentity;
    const auto fnLookupStoredFact = [&](const std::string &strComponent,
                                        const std::string &strRecordId) -> std::optional<Json> {
        const std::string strKey =
            LineageStore::identityKey(strProjectId, strComponent, strRecordId);
        const auto iterFrozen = mapFrozenFact.find(strKey);
        if (iterFrozen != mapFrozenFact.end()) {
            return iterFrozen->second;
        }
        const auto &optIdentity = fnDbIdentity(strKey);
        if (!optIdentity.has_value()) {
            return std::nullopt;
        }
        const std::string strSha = optIdentity->value("record_sha256", "");
        return fnDbFact(LineageStore::factKey(strProjectId, strRecordId, strSha));
    };

    std::priority_queue<size_t, std::vector<size_t>, std::greater<size_t>> ready;
    const auto fnPushReady = [&](size_t nIndex) {
        if (vStatus[nIndex].empty() && !vQueued[nIndex]) {
            vQueued[nIndex] = true;
            ready.push(nIndex);
        }
    };
    std::deque<size_t> pendingQueue;
    const auto fnMarkPending = [&](size_t nIndex) {
        if (vStatus[nIndex].empty()) {
            vStatus[nIndex] = "pending_reference";
            ++outcome.m_nPendingReference;
            pendingQueue.push_back(nIndex);
        }
    };
    const auto fnMarkInvalid = [&](size_t nIndex, const std::string &strWhy) {
        if (vStatus[nIndex].empty()) {
            vStatus[nIndex] = "invalid";
            strError = strWhy;
        }
    };

    // 依赖边：更正记录 -> 父身份。空/自指先裁决；其余留待就绪队列。
    for (size_t nIndex = 0; nIndex < nCount; ++nIndex) {
        const Prepared &prepared = vPrepared[nIndex];
        if (prepared.m_record.m_jsCorrection.is_null()) {
            continue;
        }
        const std::string strSupersedes = fnSupersedes(prepared);
        if (strSupersedes.empty()) {
            fnMarkPending(nIndex);
            continue;
        }
        if (strSupersedes == prepared.m_record.m_strRecordId) {
            fnMarkInvalid(nIndex, "更正链成环");
            continue;
        }
        mapDependents[LineageStore::identityKey(strProjectId,
                                                prepared.m_record.m_strProducerComponent,
                                                strSupersedes)]
            .push_back(nIndex);
    }

    // 初始就绪：普通记录、父已在 DB 的更正。父是本批候选的更正等待解锁。
    for (size_t nIndex = 0; nIndex < nCount; ++nIndex) {
        if (!vStatus[nIndex].empty()) {
            continue;
        }
        const Prepared &prepared = vPrepared[nIndex];
        const ProjectedRecord &record = prepared.m_record;
        if (record.m_jsCorrection.is_null()) {
            fnPushReady(nIndex);
            continue;
        }
        const std::string strSupersedes = fnSupersedes(prepared);
        const std::string strParentKey = LineageStore::identityKey(
            strProjectId, record.m_strProducerComponent, strSupersedes);
        const auto &optParentIdentity = fnDbIdentity(strParentKey);
        if (optParentIdentity.has_value()) {
            const std::string strParentSha = optParentIdentity->value("record_sha256", "");
            if (fnDbFact(LineageStore::factKey(strProjectId, strSupersedes, strParentSha))
                    .has_value()) {
                fnPushReady(nIndex);
            } else {
                fnMarkPending(nIndex);
            }
            continue;
        }
        if (!mapCandidates[strParentKey].empty()) {
            // 同 producer 的本批候选尚未裁决：等待，不因其它 producer 同名记录误判。
            continue;
        }
        // 只有权威 DB 或已 accepted 的本批事实能作为跨 producer 证据；未接受的
        // 本批同名候选只能延后裁决，不能把等待父的更正永久判 invalid。
        const auto optAny = findIdentityAnyProducer(meta, strProjectId, strSupersedes);
        if (optAny.has_value() &&
            optAny->first != record.m_strProducerComponent) {
            fnMarkInvalid(nIndex, "更正引用了其他 producer 的记录");
            continue;
        }
        bool bBatchOtherProducer = false;
        const auto range = multimapByRecordId.equal_range(strSupersedes);
        for (auto iter = range.first; iter != range.second; ++iter) {
            if (vPrepared[iter->second].m_record.m_strProducerComponent !=
                record.m_strProducerComponent) {
                bBatchOtherProducer = true;
            }
        }
        if (bBatchOtherProducer) {
            vDeferredCrossProducer[nIndex] = true;
            continue;
        }
        fnMarkPending(nIndex);
    }

    std::map<std::string, std::string> mapPuts;
    for (const auto &pairExtra : vExtraPuts) {
        mapPuts[pairExtra.first] = pairExtra.second;
    }
    uint64_t u64Generation = 1;
    uint64_t u64BuildingGeneration = 0;
    if (const auto optGen =
            readJson(meta, "lineage/generation/" + encodeSegment(strProjectId));
        optGen.has_value()) {
        u64Generation = optGen->value("active", uint64_t{1});
        const auto iterBuilding = optGen->find("building");
        if (iterBuilding != optGen->end() && iterBuilding->is_number_unsigned()) {
            u64BuildingGeneration = iterBuilding->get<uint64_t>();
        }
    }
    std::map<std::string, Json> mapEntityRecords;
    std::set<std::string> setEntityKeys;
    std::set<std::string> setEdgeKeys;
    std::map<std::string, Json> mapConflicts;
    const uint64_t u64StartSeq = outcome.m_u64RegistrationSeq;
    AcceptedWriteContext ctx{meta,
                             strProjectId,
                             strReceivedAt,
                             u64Generation,
                             u64BuildingGeneration,
                             mapPuts,
                             mapEntityRecords,
                             setEntityKeys,
                             setEdgeKeys,
                             mapConflicts,
                             outcome,
                             true,
                             std::numeric_limits<size_t>::max(),
                             true};

    while (!ready.empty()) {
        const size_t nIndex = ready.top();
        ready.pop();
        if (!vStatus[nIndex].empty()) {
            continue;
        }
        const Prepared &prepared = vPrepared[nIndex];
        const ProjectedRecord &record = prepared.m_record;
        // 更正链校验只读 DB 或已冻结 winner，绝不引用未裁决候选。
        if (!record.m_jsCorrection.is_null()) {
            const std::string strSupersedes = fnSupersedes(prepared);
            const std::optional<Json> optParentFact =
                fnLookupStoredFact(record.m_strProducerComponent, strSupersedes);
            if (!optParentFact.has_value()) {
                fnMarkPending(nIndex);
                continue;
            }
            std::vector<Json> vChain;
            vChain.push_back(*optParentFact);
            std::set<std::string> setSeen{strSupersedes};
            std::string strCurrent = fnFactSupersedes(*optParentFact);
            bool bAncestorError = false;
            std::string strAncestorError;
            while (!strCurrent.empty() && vChain.size() < 32) {
                if (!setSeen.insert(strCurrent).second) {
                    bAncestorError = true;
                    strAncestorError = "更正链成环";
                    break;
                }
                const std::optional<Json> optAncestor =
                    fnLookupStoredFact(record.m_strProducerComponent, strCurrent);
                if (!optAncestor.has_value()) {
                    break;
                }
                vChain.push_back(*optAncestor);
                strCurrent = fnFactSupersedes(*optAncestor);
            }
            if (bAncestorError) {
                fnMarkInvalid(nIndex, strAncestorError);
                continue;
            }
            std::vector<std::string> vAncestors;
            bool bBadSubject = false;
            for (size_t nAncestor = 1; nAncestor < vChain.size(); ++nAncestor) {
                if (!record.m_jsSubject.is_null() &&
                    canonicalJson(fnFactSubject(vChain[nAncestor])) !=
                        canonicalJson(record.m_jsSubject)) {
                    bBadSubject = true;
                    break;
                }
                vAncestors.push_back(fnFactRecordId(vChain[nAncestor]));
            }
            if (bBadSubject) {
                fnMarkInvalid(nIndex, "更正链跨主体");
                continue;
            }
            const auto iterCorrectedBy = record.m_jsCorrection.find("corrected_by");
            if (iterCorrectedBy != record.m_jsCorrection.end() &&
                !iterCorrectedBy->is_string()) {
                fnMarkInvalid(nIndex, "correction 字段类型非法");
                continue;
            }
            vAncestors.push_back(strSupersedes);
            std::string strCorrectionError;
            if (!validateCorrectionChain(record.m_jsCorrection, record.m_strRecordType,
                                         record.m_strProducerComponent, record.m_jsSubject,
                                         fnFactSubject(*optParentFact), vAncestors,
                                         strCorrectionError)) {
                fnMarkInvalid(nIndex, strCorrectionError);
                continue;
            }
        }

        const std::string strIdentityKey = fnKeyOf(nIndex);
        const auto &optDbIdentity = fnDbIdentity(strIdentityKey);
        if (optDbIdentity.has_value()) {
            const std::string strOldSha = optDbIdentity->value("record_sha256", "");
            if (strOldSha == prepared.m_strSha) {
                vStatus[nIndex] = "already_received";
                ++outcome.m_nAlreadyReceived;
            } else {
                vStatus[nIndex] = "conflict";
                ++outcome.m_nConflicts;
                appendIdentityConflict(prepared, strProjectId, strReceivedAt, meta, mapConflicts,
                                       strOldSha, record.m_strProducerComponent,
                                       record.m_strProducerVersion, record.m_strRecordId);
            }
            continue;
        }
        if (setAcceptedIdentity.contains(strIdentityKey)) {
            if (mapFrozenSha[strIdentityKey] == prepared.m_strSha) {
                vStatus[nIndex] = "already_received";
                ++outcome.m_nAlreadyReceived;
            } else {
                vStatus[nIndex] = "conflict";
                ++outcome.m_nConflicts;
                const Prepared &frozen = vPrepared[mapFrozenIndex[strIdentityKey]];
                appendIdentityConflict(prepared, strProjectId, strReceivedAt, meta, mapConflicts,
                                       frozen.m_strSha, frozen.m_record.m_strProducerComponent,
                                       frozen.m_record.m_strProducerVersion,
                                       frozen.m_record.m_strRecordId);
            }
            continue;
        }
        if (outcome.m_u64RegistrationSeq == UINT64_MAX) {
            strError = "登记序号溢出";
            return false;
        }
        const uint64_t u64Seq = ++outcome.m_u64RegistrationSeq;
        vStatus[nIndex] = "accepted";
        ++outcome.m_nAccepted;
        setAcceptedIdentity.insert(strIdentityKey);
        mapFrozenSha[strIdentityKey] = prepared.m_strSha;
        mapFrozenFact[strIdentityKey] = candidateFactJson(prepared);
        mapFrozenIndex[strIdentityKey] = nIndex;
        appendAcceptedRecord(prepared, u64Seq, ctx);
        const auto iterDependents = mapDependents.find(strIdentityKey);
        if (iterDependents != mapDependents.end()) {
            for (const size_t nDependent : iterDependents->second) {
                fnPushReady(nDependent);
            }
        }
    }

    // 本批其它 producer 候选只有在真正 accepted 后才作为跨源证据；否则按外部缺失 pending。
    std::map<std::string, std::set<std::string>> mapAcceptedComponentsByRecordId;
    for (const auto &pairFrozen : mapFrozenIndex) {
        const Prepared &preparedFrozen = vPrepared[pairFrozen.second];
        mapAcceptedComponentsByRecordId[preparedFrozen.m_record.m_strRecordId].insert(
            preparedFrozen.m_record.m_strProducerComponent);
    }
    for (size_t nIndex = 0; nIndex < nCount; ++nIndex) {
        if (!vStatus[nIndex].empty() || !vDeferredCrossProducer[nIndex]) {
            continue;
        }
        const Prepared &prepared = vPrepared[nIndex];
        const std::string strSupersedes = fnSupersedes(prepared);
        bool bAcceptedOtherProducer = false;
        const auto iterAccepted = mapAcceptedComponentsByRecordId.find(strSupersedes);
        if (iterAccepted != mapAcceptedComponentsByRecordId.end()) {
            for (const std::string &strComponent : iterAccepted->second) {
                if (strComponent != prepared.m_record.m_strProducerComponent) {
                    bAcceptedOtherProducer = true;
                }
            }
        }
        if (bAcceptedOtherProducer) {
            fnMarkInvalid(nIndex, "更正引用了其他 producer 的记录");
        } else {
            fnMarkPending(nIndex);
        }
    }

    // pending 可达性：父身份存在外部可到达的 pending 候选时，依赖它的项保持 pending。
    while (!pendingQueue.empty()) {
        const size_t nIndex = pendingQueue.front();
        pendingQueue.pop_front();
        const std::string strIdentityKey = fnKeyOf(nIndex);
        if (setAcceptedIdentity.contains(strIdentityKey)) {
            continue;
        }
        const auto iterDependents = mapDependents.find(strIdentityKey);
        if (iterDependents == mapDependents.end()) {
            continue;
        }
        for (const size_t nDependent : iterDependents->second) {
            fnMarkPending(nDependent);
        }
    }
    // 到此仍无裁决的项没有任何 pending 可达路径：批内更正环/全失效父，判 invalid。
    for (size_t nIndex = 0; nIndex < nCount; ++nIndex) {
        if (vStatus[nIndex].empty()) {
            vStatus[nIndex] = "invalid";
            if (strError.empty()) {
                strError = "更正链无法在本批解析";
            }
        }
    }
    // 外部缺失父的更正仍要写等待索引，供父到达后的复核队列使用。
    for (size_t nIndex = 0; nIndex < nCount; ++nIndex) {
        if (vStatus[nIndex] != "pending_reference") {
            continue;
        }
        const Prepared &prepared = vPrepared[nIndex];
        appendPendingWaiter(prepared, strProjectId, fnSupersedes(prepared), strReceivedAt, true,
                            meta, mapPuts);
    }

    if (outcome.m_u64RegistrationSeq != u64StartSeq) {
        mapPuts[LineageStore::seqKey(strProjectId)] =
            std::to_string(outcome.m_u64RegistrationSeq);
    }
    for (const auto &pairEntity : mapEntityRecords) {
        mapPuts[pairEntity.first] = dumpJson(pairEntity.second);
    }
    for (const auto &pairConflict : mapConflicts) {
        mapPuts[LineageStore::conflictKey(strProjectId, pairConflict.first)] =
            dumpJson(pairConflict.second);
    }
    outcome.m_vStatuses.reserve(nCount);
    for (const std::string &strStatus : vStatus) {
        outcome.m_vStatuses.push_back(strStatus);
    }
    return commitBatchWithPlan(meta, snapshot, strProjectId, mapPuts, plan, outcome,
                               strError);
}

}  // namespace

LineageStore::LineageStore(MetaState &meta) : m_meta(meta) {}

std::string LineageStore::featureKey() { return "lineage/feature"; }

std::string LineageStore::seqKey(const std::string &strProjectId) {
    return "lineage/seq/" + encodeSegment(strProjectId);
}

std::string LineageStore::factKey(const std::string &strProjectId,
                                  const std::string &strNativeId,
                                  const std::string &strRecordSha256) {
    return "lineage/fact/" + encodeSegment(strProjectId) + "/" + encodeSegment(strNativeId) + "/" +
           strRecordSha256;
}

std::string LineageStore::identityKey(const std::string &strProjectId,
                                      const std::string &strProducerComponent,
                                      const std::string &strRecordId) {
    return "lineage/record/" + encodeSegment(strProjectId) + "/" +
           encodeSegment(strProducerComponent) + "/" + encodeSegment(strRecordId);
}

std::string LineageStore::pendingKey(const std::string &strProjectId,
                                     const std::string &strParentRef) {
    return "lineage/pending/" + encodeSegment(strProjectId) + "/" +
           sha256Hex(strParentRef).substr(0, 32);
}

std::string LineageStore::correctionIndexKey(const std::string &strProjectId,
                                            const std::string &strParentRef) {
    return "lineage/corrections/" + encodeSegment(strProjectId) + "/" +
           sha256Hex(strParentRef).substr(0, 32);
}

std::string LineageStore::buildingPrefix(const std::string &strProjectId,
                                         uint64_t u64Generation) {
    return "lineage/building/" + encodeSegment(strProjectId) + "/" + std::to_string(u64Generation) +
           "/";
}

std::string LineageStore::buildingEntityKey(const std::string &strProjectId,
                                            uint64_t u64Generation,
                                            const std::string &strNodeId) {
    return buildingPrefix(strProjectId, u64Generation) + "entity/" + strNodeId;
}

std::string LineageStore::buildingEdgeKey(const std::string &strProjectId,
                                          uint64_t u64Generation,
                                          const std::string &strRelationId) {
    return buildingPrefix(strProjectId, u64Generation) + "edge/" + strRelationId;
}

std::string LineageStore::entityKey(const std::string &strProjectId,
                                    const std::string &strNodeId) {
    return "lineage/entity/" + encodeSegment(strProjectId) + "/" + strNodeId;
}

std::string LineageStore::edgeKey(const std::string &strProjectId,
                                  const std::string &strRelationId) {
    return "lineage/edge/" + encodeSegment(strProjectId) + "/" + strRelationId;
}

std::string LineageStore::conflictKey(const std::string &strProjectId,
                                      const std::string &strConflictId) {
    return "lineage/conflict/" + encodeSegment(strProjectId) + "/" + strConflictId;
}

bool LineageStore::readFeature(FeatureState &state) {
    state = FeatureState{};
    // 兼容口径（旧路径）：缺键与整体 JSON 畸形都按历史 disabled 缺省处理。CV45 正确性
    // 关键路径必须改用 readFeatureStrict，后者把两者严格分开并 fail-closed。
    const std::optional<Json> optRecord = readJson(m_meta, featureKey());
    if (!optRecord.has_value()) {
        return true;
    }
    const Json &jsRecord = *optRecord;
    if (!jsRecord.is_object()) {
        return false;
    }
    state.m_bEnabled = jsRecord.value("enabled", false);
    const auto iterRevision = jsRecord.find("revision");
    if (iterRevision != jsRecord.end() && iterRevision->is_number_unsigned()) {
        state.m_u64Revision = iterRevision->get<uint64_t>();
    } else if (iterRevision != jsRecord.end() && iterRevision->is_number_integer()) {
        const int64_t i64Revision = iterRevision->get<int64_t>();
        state.m_u64Revision = i64Revision < 0 ? 0 : static_cast<uint64_t>(i64Revision);
    }
    // 标记一旦出现就必须是布尔：畸形标记不得被普通读取当成「未启用」而静默清除。
    // 历史 cv11 记录没有该字段，因此旧编码/回放语义不受影响。
    const auto iterAtomic = jsRecord.find("atomic_outbox");
    if (iterAtomic != jsRecord.end()) {
        if (!iterAtomic->is_boolean()) {
            return false;
        }
        state.m_bAtomicOutbox = iterAtomic->get<bool>();
    }
    return true;
}

bool LineageStore::readFeature(const MetaStateReadSnapshot &snapshot, FeatureState &state) {
    state = FeatureState{};
    std::string strValue;
    const MetaStateReadSnapshot::LookupStatus status =
        snapshot.get(metastate_detail::kCfMeta, featureKey(), strValue);
    if (status == MetaStateReadSnapshot::LookupStatus::kError) {
        return false;
    }
    if (status == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        return true;
    }
    Json jsRecord;
    try {
        jsRecord = parseJsonStrict(strValue, "lineage feature");
    } catch (const std::exception &) {
        return false;
    }
    if (!jsRecord.is_object()) {
        return false;
    }
    state.m_bEnabled = jsRecord.value("enabled", false);
    const auto iterRevision = jsRecord.find("revision");
    if (iterRevision != jsRecord.end() && iterRevision->is_number_unsigned()) {
        state.m_u64Revision = iterRevision->get<uint64_t>();
    } else if (iterRevision != jsRecord.end() && iterRevision->is_number_integer()) {
        const int64_t i64Revision = iterRevision->get<int64_t>();
        state.m_u64Revision = i64Revision < 0 ? 0 : static_cast<uint64_t>(i64Revision);
    }
    // 与 readFeature 保持同一兼容口径：标记一旦出现就必须是布尔。
    const auto iterAtomic = jsRecord.find("atomic_outbox");
    if (iterAtomic != jsRecord.end()) {
        if (!iterAtomic->is_boolean()) {
            return false;
        }
        state.m_bAtomicOutbox = iterAtomic->get<bool>();
    }
    return true;
}

FeatureReadStatus LineageStore::readFeatureStrict(FeatureState &state, std::string &strError) {
    state = FeatureState{};
    strError.clear();
    const auto fnCorrupt = [&](const std::string &strReason) {
        strError = strReason;
        logWarn("engine.lineage_feature_corrupt", {{"error", strReason}});
        return FeatureReadStatus::kCorrupt;
    };
    std::optional<std::string> optValue;
    try {
        optValue = m_meta.getGeneric(metastate_detail::kCfMeta, featureKey());
    } catch (const std::exception &ex) {
        return fnCorrupt(std::string("全局功能记录读取失败: ") + ex.what());
    }
    if (!optValue.has_value()) {
        return FeatureReadStatus::kAbsent;
    }
    Json jsRecord;
    try {
        jsRecord = parseJsonStrict(*optValue, "lineage feature");
    } catch (const std::exception &ex) {
        return fnCorrupt(std::string("全局功能记录不可解析: ") + ex.what());
    }
    if (!jsRecord.is_object()) {
        return fnCorrupt("全局功能记录不是 JSON 对象");
    }
    const auto fnReadUnsignedField = [&](const char *szField, uint64_t &u64Out) {
        const auto iterField = jsRecord.find(szField);
        return iterField != jsRecord.end() &&
               lineage_cv13::detail::readUnsigned(*iterField, &u64Out);
    };
    // 所有合法旧写入器（writeFeature/encodeFeatureRecord）都持久化 schema_version=1；
    // 严格路径只接受这一已知版本，缺失/其他版本按损坏失败关闭。
    uint64_t u64SchemaVersion = 0;
    if (!fnReadUnsignedField("schema_version", u64SchemaVersion) || u64SchemaVersion != 1) {
        return fnCorrupt("全局功能记录 schema_version 必须为 1");
    }
    uint64_t u64Revision = 0;
    if (!fnReadUnsignedField("revision", u64Revision)) {
        return fnCorrupt("全局功能记录缺少合法 revision");
    }
    const auto iterEnabled = jsRecord.find("enabled");
    if (iterEnabled == jsRecord.end() || !iterEnabled->is_boolean()) {
        return fnCorrupt("全局功能记录缺少合法 enabled");
    }
    state.m_u64Revision = u64Revision;
    state.m_bEnabled = iterEnabled->get<bool>();
    const auto iterAtomic = jsRecord.find("atomic_outbox");
    if (iterAtomic != jsRecord.end()) {
        if (!iterAtomic->is_boolean()) {
            return fnCorrupt("全局功能记录 atomic_outbox 类型非法");
        }
        state.m_bAtomicOutbox = iterAtomic->get<bool>();
    }
    return FeatureReadStatus::kOk;
}

bool readAtomicOutboxGate(MetaState &meta, AtomicOutboxGateState &state,
                          std::string &strError) {
    state = AtomicOutboxGateState{};
    strError.clear();
    LineageStore store(meta);
    FeatureState feature;
    const FeatureReadStatus eStatus = store.readFeatureStrict(feature, strError);
    if (eStatus == FeatureReadStatus::kCorrupt) {
        return false;
    }
    if (eStatus == FeatureReadStatus::kOk) {
        state.m_bMarker = feature.m_bAtomicOutbox;
        state.m_bEnabled = feature.m_bEnabled;
    }
    if (state.m_bMarker && meta.maxCommandVersion() < cmd::kAtomicOutboxCommandVersion) {
        strError = "原子 outbox 标记存在但已应用命令版本水位低于 45";
        return false;
    }
    return true;
}

AtomicOutboxReceiptStatus readAtomicOutboxReceipt(
    MetaState &meta, const std::string &strTenant, const std::string &strKey,
    const std::string &strExpectedFingerprint, uint64_t u64ExpectedRevision,
    bool bExpectedEnabled, AtomicOutboxReceipt &receipt, std::string &strError) {
    receipt = AtomicOutboxReceipt{};
    strError.clear();
    const auto fnCorrupt = [&](const std::string &strReason) {
        strError = strReason;
        return AtomicOutboxReceiptStatus::kCorrupt;
    };
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfIdempotency(),
                                 keyIdempotency(strTenant, strKey));
    } catch (const std::exception &errRead) {
        return fnCorrupt(std::string("激活回执读取失败: ") + errRead.what());
    }
    if (!optRaw.has_value()) {
        return AtomicOutboxReceiptStatus::kAbsent;
    }
    Json jsReceipt;
    try {
        jsReceipt = parseJsonStrict(*optRaw, "activation idempotency");
    } catch (const std::exception &errParse) {
        return fnCorrupt(std::string("激活回执不可解析: ") + errParse.what());
    }
    if (!jsReceipt.is_object()) {
        return fnCorrupt("激活回执不是 JSON 对象");
    }
    const auto iterStatus = jsReceipt.find("status");
    const bool bStatusOk =
        iterStatus != jsReceipt.end() &&
        ((iterStatus->is_number_unsigned() && iterStatus->get<uint64_t>() == 200) ||
         (iterStatus->is_number_integer() && iterStatus->get<int64_t>() == 200));
    if (!bStatusOk) {
        return fnCorrupt("激活回执 status 不是 200");
    }
    const auto iterFp = jsReceipt.find("fingerprint");
    if (iterFp == jsReceipt.end() || !iterFp->is_string()) {
        return fnCorrupt("激活回执缺少 fingerprint");
    }
    if (iterFp->get<std::string>() != strExpectedFingerprint) {
        return AtomicOutboxReceiptStatus::kIdentityMismatch;
    }
    const auto iterTenant = jsReceipt.find("tenant");
    const auto iterKey = jsReceipt.find("key");
    if ((iterTenant != jsReceipt.end() &&
         (!iterTenant->is_string() || iterTenant->get<std::string>() != strTenant)) ||
        (iterKey != jsReceipt.end() &&
         (!iterKey->is_string() || iterKey->get<std::string>() != strKey))) {
        return fnCorrupt("激活回执 tenant/key 与存储身份不一致");
    }
    const auto iterResponse = jsReceipt.find("response");
    if (iterResponse == jsReceipt.end() || !iterResponse->is_object()) {
        return fnCorrupt("激活回执缺少 response 对象");
    }
    const Json &jsResponse = *iterResponse;
    const auto iterAtomic = jsResponse.find("atomic_outbox");
    const auto iterEnabled = jsResponse.find("enabled");
    const auto iterRevision = jsResponse.find("revision");
    if (iterAtomic == jsResponse.end() || !iterAtomic->is_boolean() ||
        !iterAtomic->get<bool>()) {
        return fnCorrupt("激活回执 response.atomic_outbox 非 true");
    }
    if (iterEnabled == jsResponse.end() || !iterEnabled->is_boolean()) {
        return fnCorrupt("激活回执 response.enabled 类型非法");
    }
    uint64_t u64Revision = 0;
    if (iterRevision != jsResponse.end() && iterRevision->is_number_unsigned()) {
        u64Revision = iterRevision->get<uint64_t>();
    } else if (iterRevision != jsResponse.end() && iterRevision->is_number_integer() &&
               iterRevision->get<int64_t>() > 0) {
        u64Revision = static_cast<uint64_t>(iterRevision->get<int64_t>());
    } else {
        return fnCorrupt("激活回执 response.revision 非正数");
    }
    if (u64Revision == 0) {
        return fnCorrupt("激活回执 response.revision 非正数");
    }
    if (u64ExpectedRevision == std::numeric_limits<uint64_t>::max() ||
        u64Revision != u64ExpectedRevision + 1) {
        return fnCorrupt("激活回执 revision 与请求 expected_revision+1 不一致");
    }
    const bool bEnabled = iterEnabled->get<bool>();
    if (bEnabled != bExpectedEnabled) {
        return fnCorrupt("激活回执 enabled 与请求不一致");
    }
    receipt.m_jsResponse = jsResponse;
    receipt.m_u64Revision = u64Revision;
    receipt.m_bEnabled = bEnabled;
    return AtomicOutboxReceiptStatus::kOk;
}

bool LineageStore::writeFeature(bool bEnabled, uint64_t u64ExpectedRevision,
                                uint64_t &u64NewRevision) {
    FeatureState state;
    if (!readFeature(state)) {
        return false;
    }
    if (state.m_u64Revision != u64ExpectedRevision || u64ExpectedRevision == UINT64_MAX) {
        return false;
    }
    u64NewRevision = u64ExpectedRevision + 1;
    // 普通 cv11 开关写也必须保留已有原子标记；缺席/未激活时编码与历史逐字节一致。
    return m_meta.putGenericBatch(
        metastate_detail::kCfMeta,
        {{featureKey(), encodeFeatureRecord(bEnabled, u64NewRevision, state.m_bAtomicOutbox)}});
}

bool LineageStore::buildFeatureWrite(bool bEnabled, bool bAtomicOutboxRequest,
                                     uint64_t u64ExpectedRevision,
                                     std::vector<MetaState::RawWrite> &vWrites,
                                     FeatureState &stateOut, std::string &strError) {
    stateOut = FeatureState{};
    strError.clear();
    const auto fnFail = [&](const std::string &strReason) {
        strError = strReason;
        return false;
    };
    FeatureState state;
    const FeatureReadStatus eStatus = readFeatureStrict(state, strError);
    if (eStatus == FeatureReadStatus::kCorrupt) {
        return false;
    }
    if (eStatus == FeatureReadStatus::kAbsent) {
        state = FeatureState{};  // 缺键 = 旧语义默认 disabled/revision=0/atomic=false
    }
    // 精确 CAS：缺键只接受 expected=0；已有记录必须与当前 revision 完全一致。
    if (state.m_u64Revision != u64ExpectedRevision || u64ExpectedRevision == UINT64_MAX) {
        return fnFail("全局功能记录 revision CAS 不匹配");
    }
    const uint64_t u64NewRevision = u64ExpectedRevision + 1;
    const bool bAtomicOutbox = state.m_bAtomicOutbox || bAtomicOutboxRequest;
    // 功能记录必须在本批中唯一：重复 key 会让后写覆盖前写，绕过本次 CAS 裁决。
    for (const MetaState::RawWrite &write : vWrites) {
        if (write.m_strCf == MetaState::cfMeta() && write.m_strKey == featureKey()) {
            return fnFail("功能记录写入已存在于本批");
        }
    }
    state.m_bEnabled = bEnabled;
    state.m_u64Revision = u64NewRevision;
    state.m_bAtomicOutbox = bAtomicOutbox;
    // 只在全部校验通过后追加唯一一条功能记录写入；调用方负责同一批加入幂等回执等。
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), featureKey(),
                                       encodeFeatureRecord(bEnabled, u64NewRevision,
                                                           bAtomicOutbox)));
    stateOut = state;
    return true;
}

bool LineageStore::readRegistrationSeq(const std::string &strProjectId, uint64_t &u64Seq) {
    u64Seq = 0;
    const std::optional<std::string> optValue =
        m_meta.getGeneric(metastate_detail::kCfMeta, seqKey(strProjectId));
    if (!optValue.has_value()) {
        return true;
    }
    return decodeU64(*optValue, u64Seq);
}

bool LineageStore::readRegistrationSeq(const MetaStateReadSnapshot &snapshot,
                                       const std::string &strProjectId, uint64_t &u64Seq) {
    u64Seq = 0;
    std::string strValue;
    const MetaStateReadSnapshot::LookupStatus status =
        snapshot.get(metastate_detail::kCfMeta, seqKey(strProjectId), strValue);
    if (status == MetaStateReadSnapshot::LookupStatus::kError) {
        return false;
    }
    if (status == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        return true;
    }
    return decodeU64(strValue, u64Seq);
}

bool LineageStore::ingestFacts(const std::string &strProjectId, const std::vector<Json> &vFacts,
                               const std::string &strReceivedAt, IngestOutcome &outcome,
                               std::string &strError, IngestSemantics eSemantics) {
    std::vector<ProjectedRecord> vRecords;
    vRecords.reserve(vFacts.size());
    for (size_t nIndex = 0; nIndex < vFacts.size(); ++nIndex) {
        const Json &jsFact = vFacts[nIndex];
        std::string strFactError;
        if (!validateNativeFact(jsFact, strFactError)) {
            strError = "事实 " + std::to_string(nIndex) + " 非法：" + strFactError;
            return false;
        }
        ProjectedRecord record;
        record.m_strRecordType = jsFact.value("record_type", "");
        record.m_strRecordId = jsFact.value("native_id", "");
        record.m_strProducerComponent = "platform/" + record.m_strRecordType;
        record.m_strProducerVersion = kNativeProducerVersion;
        record.m_jsSource = jsFact.value("source", Json::object());
        record.m_jsSubject = jsFact["subject"];
        record.m_vLinks = jsFact["links"];
        record.m_vGaps = jsFact["gaps"];
        record.m_jsPayload = jsFact;
        vRecords.push_back(std::move(record));
    }
    return ingestRecords(strProjectId, vRecords, strReceivedAt, {}, outcome, strError,
                         eSemantics);
}

bool LineageStore::ingestRecords(
    const std::string &strProjectId, const std::vector<ProjectedRecord> &vRecords,
    const std::string &strReceivedAt,
    const std::vector<std::pair<std::string, std::string>> &vExtraPuts, IngestOutcome &outcome,
    std::string &strError, IngestSemantics eSemantics) {
    // 旧路径 = 空计划的新路径：最终 KV 与错误文案逐字一致（U0 不改变旧行为）。
    return ingestRecordsWithPlan(strProjectId, vRecords, strReceivedAt, vExtraPuts,
                                 LineageWritePlan(), outcome, strError, eSemantics);
}

bool LineageStore::ingestRecordsWithPlan(
    const std::string &strProjectId, const std::vector<ProjectedRecord> &vRecords,
    const std::string &strReceivedAt,
    const std::vector<std::pair<std::string, std::string>> &vExtraPuts,
    const LineageWritePlan &plan, IngestOutcome &outcome, std::string &strError,
    IngestSemantics eSemantics) {
    if (eSemantics == IngestSemantics::kConsistent) {
        return ingestRecordsConsistent(*this, m_meta, strProjectId, vRecords, strReceivedAt,
                                       vExtraPuts, plan, outcome, strError);
    }
    outcome = IngestOutcome{};
    MetaStateReadSnapshot snapshot = m_meta.beginReadSnapshot();
    if (!snapshot.valid()) {
        strError = "登记序号读取失败";
        return false;
    }
    if (!readRegistrationSeq(snapshot, strProjectId, outcome.m_u64RegistrationSeq)) {
        strError = "登记序号读取失败";
        return false;
    }
    std::vector<Prepared> vPrepared;
    if (!prepareRecords(vRecords, vPrepared, strError)) {
        return false;
    }

    std::map<std::string, std::string> mapPuts;
    for (const auto &pairExtra : vExtraPuts) {
        mapPuts[pairExtra.first] = pairExtra.second;
    }
    // 索引代次：新写入必须带当前 active 代，否则重建后会被查询过滤掉。
    uint64_t u64Generation = 1;
    uint64_t u64BuildingGeneration = 0;
    if (const auto optGen = readJson(m_meta, "lineage/generation/" +
                                                 encodeSegment(strProjectId));
        optGen.has_value()) {
        u64Generation = optGen->value("active", uint64_t{1});
        // building 可能是 null（无重建）：只有无符号整数才当有效代。
        const auto iterBuilding = optGen->find("building");
        if (iterBuilding != optGen->end() && iterBuilding->is_number_unsigned()) {
            u64BuildingGeneration = iterBuilding->get<uint64_t>();
        }
    }
    std::map<std::string, Json> mapEntityRecords;
    std::set<std::string> setEntityKeys;
    std::set<std::string> setEdgeKeys;
    std::map<std::string, Json> mapConflicts;
    const uint64_t u64StartSeq = outcome.m_u64RegistrationSeq;
    outcome.m_vStatuses.reserve(vPrepared.size());
    AcceptedWriteContext ctx{m_meta,
                             strProjectId,
                             strReceivedAt,
                             u64Generation,
                             u64BuildingGeneration,
                             mapPuts,
                             mapEntityRecords,
                             setEntityKeys,
                             setEdgeKeys,
                             mapConflicts,
                             outcome,
                             false,
                             100,
                             false};

    for (size_t nIndex = 0; nIndex < vPrepared.size(); ++nIndex) {
        const Prepared &prepared = vPrepared[nIndex];
        const ProjectedRecord &record = prepared.m_record;
        const std::string strIdentityKey =
            identityKey(strProjectId, record.m_strProducerComponent, record.m_strRecordId);
        // §12.4：更正链以明确父引用定序。父未到登记等待索引并保持 pending_reference；
        // 父已到时校验同 producer/同主体/无环，失败即 invalid，绝不静默覆盖。
        if (!record.m_jsCorrection.is_null()) {
            const std::string strSupersedes =
                record.m_jsCorrection.is_object()
                    ? record.m_jsCorrection.value("supersedes_record_id", "")
                    : std::string();
            std::optional<Json> optParentSubject;
            std::vector<std::string> vAncestors;
            bool bParentArrived = false;
            bool bCrossProducer = false;
            if (!strSupersedes.empty()) {
                const auto optParentIdentity = readJson(
                    m_meta, identityKey(strProjectId, record.m_strProducerComponent,
                                        strSupersedes));
                if (optParentIdentity.has_value()) {
                    const std::string strParentSha =
                        optParentIdentity->value("record_sha256", "");
                    const auto optParentFact = readJson(
                        m_meta, factKey(strProjectId, strSupersedes, strParentSha));
                    if (optParentFact.has_value()) {
                        bParentArrived = true;
                        optParentSubject = optParentFact->value("subject", Json());
                        // 多跳祖先：父链每层主体都要与更正方一致，且不得重复。
                        std::vector<Json> vChain;
                        std::string strChainError;
                        if (!collectCorrectionAncestors(m_meta, strProjectId,
                                                        record.m_strProducerComponent,
                                                        strSupersedes, vChain, strChainError)) {
                            outcome.m_vStatuses.push_back("invalid");
                            strError = strChainError;
                            continue;
                        }
                        bool bChainBad = false;
                        // vChain[0] 是父本身，父已单独判同主体；祖先集合从第二层开始。
                        for (size_t nAncestor = 1; nAncestor < vChain.size(); ++nAncestor) {
                            const Json &jsAncestor = vChain[nAncestor];
                            const Json jsAncestorSubject = jsAncestor.value("subject", Json());
                            if (!record.m_jsSubject.is_null() &&
                                canonicalJson(jsAncestorSubject) !=
                                    canonicalJson(record.m_jsSubject)) {
                                bChainBad = true;
                                break;
                            }
                            vAncestors.push_back(
                                jsAncestor.value("record_id", std::string()));
                        }
                        if (bChainBad) {
                            outcome.m_vStatuses.push_back("invalid");
                            strError = "更正链跨主体";
                            continue;
                        }
                        vAncestors.push_back(strSupersedes);
                    }
                } else {
                    // 同 producer 找不到父，但别处存在同名记录 → 跨 producer 伪造。
                    const auto optAny =
                        findIdentityAnyProducer(m_meta, strProjectId, strSupersedes);
                    // 只有带不同 producer 的同名记录才算跨 producer 伪造；
                    // 同 producer 但 identity 未命中说明记录尚未落盘，按 pending 处理。
                    if (optAny.has_value() &&
                        optAny->first != record.m_strProducerComponent) {
                        bCrossProducer = true;
                    }
                }
            }
            std::string strCorrectionError;
            if (bCrossProducer) {
                outcome.m_vStatuses.push_back("invalid");
                strError = "更正引用了其他 producer 的记录";
                continue;
            }
            if (!strSupersedes.empty() && strSupersedes == record.m_strRecordId) {
                outcome.m_vStatuses.push_back("invalid");
                strError = "更正链成环";
                continue;
            }
            if (!bParentArrived) {
                outcome.m_vStatuses.push_back("pending_reference");
                ++outcome.m_nPendingReference;
                appendPendingWaiter(prepared, strProjectId, strSupersedes, strReceivedAt, false,
                                    m_meta, mapPuts);
                continue;
            }
            if (!validateCorrectionChain(record.m_jsCorrection, record.m_strRecordType,
                                         record.m_strProducerComponent, record.m_jsSubject,
                                         optParentSubject, vAncestors, strCorrectionError)) {
                outcome.m_vStatuses.push_back("invalid");
                strError = strCorrectionError;
                continue;
            }
        }
        const std::optional<Json> optIdentity = readJson(m_meta, strIdentityKey);
        if (optIdentity.has_value()) {
            const std::string strOldSha = optIdentity->value("record_sha256", "");
            if (strOldSha == prepared.m_strSha) {
                outcome.m_vStatuses.push_back("already_received");
                ++outcome.m_nAlreadyReceived;
                continue;
            }
            outcome.m_vStatuses.push_back("conflict");
            ++outcome.m_nConflicts;
            if (record.m_jsSubject.is_null()) {
                continue;
            }
            appendIdentityConflict(prepared, strProjectId, strReceivedAt, m_meta, mapConflicts,
                                   strOldSha, record.m_strProducerComponent,
                                   record.m_strProducerVersion, record.m_strRecordId);
            continue;
        }
        if (outcome.m_u64RegistrationSeq == UINT64_MAX) {
            strError = "登记序号溢出";
            return false;
        }
        const uint64_t u64Seq = ++outcome.m_u64RegistrationSeq;
        ++outcome.m_nAccepted;
        outcome.m_vStatuses.push_back("accepted");
        appendAcceptedRecord(prepared, u64Seq, ctx);
    }
    if (outcome.m_u64RegistrationSeq != u64StartSeq) {
        mapPuts[seqKey(strProjectId)] = std::to_string(outcome.m_u64RegistrationSeq);
    }
    for (const auto &pairEntity : mapEntityRecords) {
        mapPuts[pairEntity.first] = dumpJson(pairEntity.second);
    }
    for (const auto &pairConflict : mapConflicts) {
        mapPuts[conflictKey(strProjectId, pairConflict.first)] = dumpJson(pairConflict.second);
    }
    return commitBatchWithPlan(m_meta, snapshot, strProjectId, mapPuts, plan, outcome,
                               strError);
}
bool LineageStore::hasPendingReview(const std::string &strProjectId) {
    return !m_meta.scanGeneric(metastate_detail::kCfMeta,
                               "lineage/review/" + encodeSegment(strProjectId) + "/")
                .empty();
}

bool LineageStore::processReviewQueue(const std::string &strProjectId,
                                      const std::string &strReceivedAt, size_t &nProcessed,
                                      std::string &strError) {
    nProcessed = 0;
    std::vector<ProjectedRecord> vRecords;
    std::vector<std::string> vQueueKeys;
    for (const MetaState::RawEntry &entry :
         m_meta.scanGenericWithKeys(metastate_detail::kCfMeta,
                                    "lineage/review/" + encodeSegment(strProjectId) + "/")) {
        if (vRecords.size() >= 100) {
            break;
        }
        Json jsQueue;
        try {
            jsQueue = parseJsonStrict(entry.m_strValue, "review queue");
        } catch (const std::exception &) {
            continue;
        }
        for (const Json &jsItem : jsQueue.value("items", Json::array())) {
            if (vRecords.size() >= 100) {
                break;
            }
            if (!jsItem.contains("record")) {
                continue;
            }
            Json jsEnvelope;
            try {
                if (jsItem["record"].is_string()) {
                    jsEnvelope = parseJsonStrict(jsItem["record"].get<std::string>(), "waiter");
                } else if (jsItem["record"].is_object()) {
                    jsEnvelope = jsItem["record"];
                } else {
                    continue;
                }
            } catch (const std::exception &) {
                continue;
            }
            if (!jsEnvelope.is_object()) {
                continue;
            }
            // CAS：父记录若已在入队后被新声明替换，本轮跳过，保留队列。
            const std::string strExpectedParentSha =
                jsItem.value("expected_parent_sha256", "");
            if (!strExpectedParentSha.empty()) {
                const std::string strSupersedes =
                    jsEnvelope.contains("correction") && jsEnvelope["correction"].is_object()
                        ? jsEnvelope["correction"].value("supersedes_record_id", "")
                        : std::string();
                if (!strSupersedes.empty() && jsEnvelope.contains("producer")) {
                    const auto optParentIdentity = readJson(
                        m_meta, identityKey(strProjectId,
                                           jsEnvelope["producer"].value("component", ""),
                                           strSupersedes));
                    if (!optParentIdentity.has_value() ||
                        optParentIdentity->value("record_sha256", "") != strExpectedParentSha) {
                        continue;
                    }
                }
            }
            ProjectedRecord record;
            record.m_strRecordType = jsEnvelope.value("record_type", "");
            record.m_strRecordId = jsEnvelope.value("record_id", "");
            if (jsEnvelope.contains("producer")) {
                record.m_strProducerComponent =
                    jsEnvelope["producer"].value("component", "");
                record.m_strProducerVersion = jsEnvelope["producer"].value("version", "");
            }
            record.m_jsOccurredAt = jsEnvelope.value("occurred_at", Json());
            record.m_jsEventSeq = jsEnvelope.value("event_seq", Json());
            record.m_jsCorrection = jsEnvelope.value("correction", Json());
            record.m_jsPayload = jsEnvelope.value("payload", Json::object());
            record.m_jsSubject = jsItem.value("subject", Json());
            record.m_vLinks = jsItem.value("links", Json::array());
            record.m_vGaps = jsItem.value("gaps", Json::array());
            vRecords.push_back(std::move(record));
        }
        vQueueKeys.push_back(entry.m_strKey);
    }
    if (vRecords.empty()) {
        return true;
    }
    // 先失效队列，再登记；父已到达的更正不再入队，避免同一项被反复消费。
    std::vector<std::pair<std::string, std::string>> vTombstones;
    for (const std::string &strKey : vQueueKeys) {
        vTombstones.emplace_back(strKey, dumpJson({{"state", "CONSUMED"},
                                                   {"consumed_at", strReceivedAt}}));
    }
    if (!m_meta.putGenericBatch(metastate_detail::kCfMeta, vTombstones)) {
        strError = "待复核队列失效失败";
        return false;
    }
    IngestOutcome outcome;
    if (!ingestRecords(strProjectId, vRecords, strReceivedAt, {}, outcome, strError)) {
        return false;
    }
    nProcessed = outcome.m_nAccepted;
    return true;
}

bool LineageStore::processReviewQueueConsistent(const std::string &strProjectId,
                                                const std::string &strReceivedAt, size_t nLimit,
                                                uint64_t u64ApplyIndex, size_t &nProcessed,
                                                std::string &strError) {
    nProcessed = 0;
    if (nLimit == 0) {
        return true;
    }
    const auto fnString = [](const Json &js, const char *pszKey,
                             const std::string &strDefault = std::string()) {
        const auto iter = js.find(pszKey);
        if (iter == js.end() || !iter->is_string()) {
            return strDefault;
        }
        return iter->get<std::string>();
    };
    const auto fnUInt = [](const Json &js, const char *pszKey, uint64_t u64Default = 0) {
        const auto iter = js.find(pszKey);
        if (iter == js.end()) {
            return u64Default;
        }
        if (iter->is_number_unsigned()) {
            return iter->get<uint64_t>();
        }
        if (iter->is_number_integer()) {
            const int64_t i64Value = iter->get<int64_t>();
            return i64Value < 0 ? u64Default : static_cast<uint64_t>(i64Value);
        }
        return u64Default;
    };
    const auto fnBool = [](const Json &js, const char *pszKey, bool bDefault = false) {
        const auto iter = js.find(pszKey);
        return (iter != js.end() && iter->is_boolean()) ? iter->get<bool>() : bDefault;
    };

    const std::string strProgressKey =
        "lineage/review/progress/" + encodeSegment(strProjectId);
    std::string strResumeKey;
    size_t nResumeOffset = 0;
    bool bSkipResumeKey = false;
    const std::optional<Json> optMarker = readJson(m_meta, strProgressKey);
    if (optMarker.has_value() && optMarker->is_object()) {
        const uint64_t u64MarkerApply = fnUInt(*optMarker, "apply_index");
        if (u64ApplyIndex != 0 && u64MarkerApply == u64ApplyIndex) {
            nProcessed = static_cast<size_t>(fnUInt(*optMarker, "processed"));
            return true;
        }
        strResumeKey = fnString(*optMarker, "resume_key");
        nResumeOffset = static_cast<size_t>(fnUInt(*optMarker, "resume_offset"));
        bSkipResumeKey = fnBool(*optMarker, "skip_resume_key");
    }

    struct SelectedItem {
        std::string m_strQueueKey;
        size_t m_nItemIndex = 0;
        ProjectedRecord m_record;
    };
    std::vector<SelectedItem> vSelected;
    std::map<std::string, Json> mapTouchedQueues;
    const std::string strPrefix = "lineage/review/" + encodeSegment(strProjectId) + "/";
    const size_t nPage = std::min<size_t>(std::max<size_t>(nLimit, 64), 1024);
    const size_t nScanBudget =
        (nLimit > (std::numeric_limits<size_t>::max() / 4))
            ? std::numeric_limits<size_t>::max()
            : std::max<size_t>(nLimit * 4, 256) + 64;
    const size_t nKeyBudget =
        (nLimit > (std::numeric_limits<size_t>::max() / 4))
            ? std::numeric_limits<size_t>::max()
            : std::max<size_t>(nLimit * 4, 256);
    size_t nScanned = 0;
    size_t nKeysScanned = 0;
    std::string strNextResumeKey = strResumeKey;
    size_t nNextResumeOffset = nResumeOffset;
    bool bNextSkipResumeKey = bSkipResumeKey;
    bool bStopped = false;
    bool bExaminedAny = false;
    std::string strLastExaminedKey;
    size_t nLastExaminedIndex = 0;
    std::string strLastKeyProcessed;
    const auto fnMarkExamined = [&](const std::string &strKey, size_t nItemIndex) {
        bExaminedAny = true;
        strLastExaminedKey = strKey;
        nLastExaminedIndex = nItemIndex;
        strLastKeyProcessed = strKey;
    };
    const auto fnMarkKeyProcessed = [&](const std::string &strKey) {
        strLastKeyProcessed = strKey;
    };

    const auto fnBuildSelected = [&](const std::string &strKey, const Json &jsItem,
                                     size_t nItemIndex, SelectedItem &selected) {
        if (!jsItem.is_object()) {
            return false;
        }
        const auto iterRecord = jsItem.find("record");
        if (iterRecord == jsItem.end()) {
            return false;
        }
        Json jsEnvelope;
        try {
            if (iterRecord->is_string()) {
                jsEnvelope = parseJsonStrict(iterRecord->get<std::string>(), "waiter");
            } else if (iterRecord->is_object()) {
                jsEnvelope = *iterRecord;
            } else {
                return false;
            }
        } catch (const std::exception &) {
            return false;
        }
        if (!jsEnvelope.is_object()) {
            return false;
        }
        const auto iterProducer = jsEnvelope.find("producer");
        if (iterProducer == jsEnvelope.end() || !iterProducer->is_object()) {
            return false;
        }
        const std::string strComponent = fnString(*iterProducer, "component");
        const std::string strVersion = fnString(*iterProducer, "version");
        if (strComponent.empty() || strVersion.empty()) {
            return false;
        }
        const auto iterExpected = jsItem.find("expected_parent_sha256");
        if (iterExpected != jsItem.end() && !iterExpected->is_string()) {
            return false;
        }
        const std::string strExpectedParentSha =
            (iterExpected != jsItem.end()) ? iterExpected->get<std::string>() : std::string();
        const auto iterCorrection = jsEnvelope.find("correction");
        const bool bHasCorrection =
            iterCorrection != jsEnvelope.end() && !iterCorrection->is_null();
        std::string strSupersedes;
        if (bHasCorrection) {
            if (!iterCorrection->is_object()) {
                return false;  // retained malformed: non-object correction
            }
            const auto iterSupersedes = iterCorrection->find("supersedes_record_id");
            if (iterSupersedes == iterCorrection->end() || !iterSupersedes->is_string()) {
                return false;  // retained malformed: missing/wrong-typed supersedes
            }
            strSupersedes = iterSupersedes->get<std::string>();
            if (strSupersedes.empty()) {
                return false;
            }
            const auto iterCorrectedBy = iterCorrection->find("corrected_by");
            if (iterCorrectedBy != iterCorrection->end() &&
                !iterCorrectedBy->is_string()) {
                return false;  // retained malformed: wrong-typed corrected_by
            }
        }
        if (!strExpectedParentSha.empty()) {
            if (!bHasCorrection || strSupersedes.empty()) {
                return false;  // expected parent but no valid correction parent
            }
            const auto optParentIdentity = readJson(
                m_meta, identityKey(strProjectId, strComponent, strSupersedes));
            if (!optParentIdentity.has_value() ||
                fnString(*optParentIdentity, "record_sha256") != strExpectedParentSha) {
                return false;
            }
        }
        ProjectedRecord record;
        record.m_strRecordType = fnString(jsEnvelope, "record_type");
        record.m_strRecordId = fnString(jsEnvelope, "record_id");
        record.m_strProducerComponent = strComponent;
        record.m_strProducerVersion = strVersion;
        record.m_jsOccurredAt = jsEnvelope.contains("occurred_at") ? jsEnvelope["occurred_at"]
                                                                   : Json();
        record.m_jsEventSeq = jsEnvelope.contains("event_seq") ? jsEnvelope["event_seq"] : Json();
        record.m_jsCorrection = jsEnvelope.contains("correction") ? jsEnvelope["correction"]
                                                                  : Json();
        if (jsEnvelope.contains("payload") && !jsEnvelope["payload"].is_object()) {
            return false;
        }
        record.m_jsPayload = jsEnvelope.contains("payload") ? jsEnvelope["payload"]
                                                            : Json::object();
        if (jsItem.contains("subject") && !jsItem["subject"].is_object() &&
            !jsItem["subject"].is_null()) {
            return false;
        }
        record.m_jsSubject = jsItem.contains("subject") ? jsItem["subject"] : Json();
        if (jsItem.contains("links") && !jsItem["links"].is_array()) {
            return false;
        }
        record.m_vLinks = jsItem.contains("links") ? jsItem["links"] : Json::array();
        if (jsItem.contains("gaps") && !jsItem["gaps"].is_array()) {
            return false;
        }
        record.m_vGaps = jsItem.contains("gaps") ? jsItem["gaps"] : Json::array();
        if (jsEnvelope.contains("source") && !jsEnvelope["source"].is_object()) {
            return false;
        }
        if (jsItem.contains("source") && !jsItem["source"].is_object()) {
            return false;
        }
        if (jsEnvelope.contains("source")) {
            record.m_jsSource = jsEnvelope["source"];
        } else if (jsItem.contains("source")) {
            record.m_jsSource = jsItem["source"];
        }
        if (jsItem.contains("received_at")) {
            if (!jsItem["received_at"].is_string()) {
                return false;
            }
            record.m_strReceivedAt = jsItem["received_at"].get<std::string>();
        } else if (jsEnvelope.contains("received_at")) {
            if (!jsEnvelope["received_at"].is_string()) {
                return false;
            }
            record.m_strReceivedAt = jsEnvelope["received_at"].get<std::string>();
        }
        if (record.m_strRecordType.empty() || record.m_strRecordId.empty() ||
            record.m_strProducerComponent.empty() || record.m_strProducerVersion.empty() ||
            !record.m_jsPayload.is_object() || !record.m_vLinks.is_array() ||
            !record.m_vGaps.is_array()) {
            return false;
        }
        try {
            std::vector<ProjectedRecord> vProbe{record};
            std::vector<Prepared> vPreparedProbe;
            std::string strProbeError;
            if (!prepareRecords(vProbe, vPreparedProbe, strProbeError)) {
                return false;
            }
        } catch (const std::exception &) {
            return false;
        }
        selected = SelectedItem{strKey, nItemIndex, std::move(record)};
        return true;
    };

    const auto fnProcessQueueJson = [&](const std::string &strKey, const Json &jsQueue,
                                        size_t nStartItem) {
        if (!jsQueue.is_object()) {
            return false;
        }
        const auto iterItems = jsQueue.find("items");
        if (iterItems == jsQueue.end() || !iterItems->is_array()) {
            return false;
        }
        const Json &vItems = *iterItems;
        for (size_t nItem = nStartItem; nItem < vItems.size(); ++nItem) {
            if (vSelected.size() >= nLimit || nScanned >= nScanBudget) {
                bStopped = true;
                return true;
            }
            ++nScanned;
            SelectedItem selected;
            if (fnBuildSelected(strKey, vItems[nItem], nItem, selected)) {
                mapTouchedQueues.emplace(strKey, jsQueue);
                vSelected.push_back(std::move(selected));
            }
            fnMarkExamined(strKey, nItem);
        }
        return false;
    };

    // 先处理游标所在 key 的剩余部分，再按 key 字典序续扫。
    bool bResumeKeyDone = false;
    if (!strResumeKey.empty() && !bSkipResumeKey) {
        ++nKeysScanned;
        const auto optValue = m_meta.getGeneric(metastate_detail::kCfMeta, strResumeKey);
        if (optValue.has_value()) {
            Json jsQueue;
            try {
                jsQueue = parseJsonStrict(*optValue, "review queue");
            } catch (const std::exception &) {
                fnMarkKeyProcessed(strResumeKey);
                bResumeKeyDone = true;
            }
            if (!bResumeKeyDone) {
                const auto iterItems = jsQueue.find("items");
                if (iterItems != jsQueue.end() && iterItems->is_array()) {
                    const size_t nStartItem =
                        std::min(nResumeOffset, iterItems->size());
                    if (nStartItem >= iterItems->size()) {
                        fnMarkKeyProcessed(strResumeKey);
                        bResumeKeyDone = true;
                    } else {
                        (void)fnProcessQueueJson(strResumeKey, jsQueue, nStartItem);
                        bResumeKeyDone = true;
                    }
                } else {
                    fnMarkKeyProcessed(strResumeKey);
                    bResumeKeyDone = true;
                }
            }
        } else {
            fnMarkKeyProcessed(strResumeKey);
            bResumeKeyDone = true;
        }
    }

    std::string strAfter = strResumeKey;
    while (!bStopped) {
        const MetaState::ScanPage page = m_meta.scanGenericWithKeysFrom(
            metastate_detail::kCfMeta, strPrefix, strAfter, nPage);
        if (page.m_bError) {
            strError = "待复核队列读取失败";
            return false;
        }
        if (page.m_vEntries.empty()) {
            break;
        }
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            if (bStopped) {
                break;
            }
            if (nKeysScanned >= nKeyBudget) {
                bStopped = true;
                break;
            }
            ++nKeysScanned;
            Json jsQueue;
            try {
                jsQueue = parseJsonStrict(entry.m_strValue, "review queue");
            } catch (const std::exception &) {
                fnMarkKeyProcessed(entry.m_strKey);
                strAfter = entry.m_strKey;
                continue;
            }
            const auto iterItems = jsQueue.find("items");
            if (iterItems == jsQueue.end() || !iterItems->is_array()) {
                fnMarkKeyProcessed(entry.m_strKey);
                strAfter = entry.m_strKey;
                continue;
            }
            (void)fnProcessQueueJson(entry.m_strKey, jsQueue, 0);
            fnMarkKeyProcessed(entry.m_strKey);
            strAfter = entry.m_strKey;
        }
        if (!page.m_bTruncated) {
            break;
        }
    }
    if (!bStopped) {
        // 扫到尾部没有触发上限：下一轮从头部开始（绕回）。
        strNextResumeKey.clear();
        nNextResumeOffset = 0;
        bNextSkipResumeKey = false;
    } else if (bExaminedAny) {
        // 单点位置：下一轮从最后已检查项的下一项继续；plan 内再换算成重写后 offset。
        strNextResumeKey = strLastExaminedKey;
        nNextResumeOffset = nLastExaminedIndex + 1;
        bNextSkipResumeKey = false;
    } else if (!strLastKeyProcessed.empty()) {
        strNextResumeKey = strLastKeyProcessed;
        nNextResumeOffset = 0;
        bNextSkipResumeKey = true;
    }

    Json jsMarker = {{"apply_index", u64ApplyIndex},
                     {"processed", uint64_t{0}},
                     {"resume_key", strNextResumeKey},
                     {"resume_offset", nNextResumeOffset},
                     {"skip_resume_key", bNextSkipResumeKey},
                     {"updated_at", strReceivedAt}};
    if (vSelected.empty()) {
        if (u64ApplyIndex == 0) {
            return true;
        }
        jsMarker["processed"] = uint64_t{0};
        if (!m_meta.applyBatch({MetaState::rawPut(MetaState::cfMeta(), strProgressKey,
                                                  dumpJson(jsMarker))})) {
            strError = "血缘批次落盘失败";
            return false;
        }
        return true;
    }

    std::vector<ProjectedRecord> vRecords;
    vRecords.reserve(vSelected.size());
    for (const SelectedItem &selected : vSelected) {
        vRecords.push_back(selected.m_record);
    }
    size_t nSettled = 0;
    const LineageWritePlan plan = [&](const IngestOutcome &result,
                                      std::vector<MetaState::RawWrite> &vExtras,
                                      std::string &strPlanError) {
        if (result.m_vStatuses.size() != vSelected.size()) {
            // 逐项裁决数量异常：阻断整批，不落事实/队列/游标 marker。
            strPlanError = "复核逐项裁决数量与记录不一致";
            return false;
        }
        std::map<std::string, std::set<size_t>> mapRemoved;
        for (size_t nIndex = 0; nIndex < vSelected.size() && nIndex < result.m_vStatuses.size();
             ++nIndex) {
            if (result.m_vStatuses[nIndex] == "pending_reference") {
                continue;
            }
            mapRemoved[vSelected[nIndex].m_strQueueKey].insert(
                vSelected[nIndex].m_nItemIndex);
            ++nSettled;
        }
        // 游标从“原数组最后检查项之后”换算到同批重写后的 offset。
        if (!strNextResumeKey.empty() && !bNextSkipResumeKey) {
            const auto iterRemoved = mapRemoved.find(strNextResumeKey);
            if (iterRemoved != mapRemoved.end()) {
                size_t nRemovedBefore = 0;
                for (const size_t nRemovedIndex : iterRemoved->second) {
                    if (nRemovedIndex < nNextResumeOffset) {
                        ++nRemovedBefore;
                    }
                }
                nNextResumeOffset = nNextResumeOffset > nRemovedBefore
                                        ? nNextResumeOffset - nRemovedBefore
                                        : 0;
            }
        }
        for (const auto &pairRemoved : mapRemoved) {
            const auto iterQueue = mapTouchedQueues.find(pairRemoved.first);
            if (iterQueue == mapTouchedQueues.end()) {
                continue;
            }
            Json jsQueue = iterQueue->second;
            Json vRemaining = Json::array();
            const auto iterItems = jsQueue.find("items");
            if (iterItems != jsQueue.end() && iterItems->is_array()) {
                for (size_t nItem = 0; nItem < iterItems->size(); ++nItem) {
                    if (!pairRemoved.second.contains(nItem)) {
                        vRemaining.push_back((*iterItems)[nItem]);
                    }
                }
            }
            if (vRemaining.empty()) {
                vExtras.push_back(MetaState::rawDelete(MetaState::cfMeta(), pairRemoved.first));
            } else {
                jsQueue["items"] = vRemaining;
                vExtras.push_back(
                    MetaState::rawPut(MetaState::cfMeta(), pairRemoved.first, dumpJson(jsQueue)));
            }
        }
        if (u64ApplyIndex != 0) {
            jsMarker["processed"] = static_cast<uint64_t>(nSettled);
            jsMarker["resume_key"] = strNextResumeKey;
            jsMarker["resume_offset"] = nNextResumeOffset;
            jsMarker["skip_resume_key"] = bNextSkipResumeKey;
            vExtras.push_back(MetaState::rawPut(MetaState::cfMeta(), strProgressKey,
                                                dumpJson(jsMarker)));
        }
        return true;
    };
    IngestOutcome outcome;
    if (!ingestRecordsWithPlan(strProjectId, vRecords, strReceivedAt, {}, plan, outcome,
                               strError, IngestSemantics::kConsistent)) {
        return false;
    }
    nProcessed = nSettled;
    return true;
}

std::optional<Json> LineageStore::readIdentity(const std::string &strProjectId,
                                               const std::string &strProducerComponent,
                                               const std::string &strRecordId) {
    return readJson(m_meta, identityKey(strProjectId, strProducerComponent, strRecordId));
}

std::optional<Json> LineageStore::readFact(const std::string &strProjectId,
                                           const std::string &strNativeId,
                                           const std::string &strRecordSha256) {
    return readJson(m_meta, factKey(strProjectId, strNativeId, strRecordSha256));
}

std::optional<Json> LineageStore::readEntity(const std::string &strProjectId,
                                             const std::string &strNodeId) {
    return readJson(m_meta, entityKey(strProjectId, strNodeId));
}

std::optional<Json> LineageStore::readEdge(const std::string &strProjectId,
                                           const std::string &strRelationId) {
    return readJson(m_meta, edgeKey(strProjectId, strRelationId));
}

bool LineageStore::listFacts(const std::string &strProjectId, std::vector<Json> &vFacts) {
    vFacts.clear();
    for (const std::string &strValue :
         m_meta.scanGeneric(metastate_detail::kCfMeta,
                            "lineage/fact/" + encodeSegment(strProjectId) + "/")) {
        try {
            vFacts.push_back(parseJsonStrict(strValue, "血缘事实"));
        } catch (const std::exception &) {
            return false;
        }
    }
    return true;
}

bool LineageStore::listFacts(const MetaStateReadSnapshot &snapshot,
                             const std::string &strProjectId, std::vector<Json> &vFacts) {
    vFacts.clear();
    std::vector<MetaStateReadSnapshot::Entry> vEntries;
    if (!scanSnapshotPrefix(snapshot, "lineage/fact/" + encodeSegment(strProjectId) + "/",
                            vEntries)) {
        return false;
    }
    vFacts.reserve(vEntries.size());
    for (const MetaStateReadSnapshot::Entry &entry : vEntries) {
        try {
            vFacts.push_back(parseJsonStrict(entry.m_strValue, "血缘事实"));
        } catch (const std::exception &) {
            vFacts.clear();
            return false;
        }
    }
    return true;
}

bool LineageStore::listConflicts(const std::string &strProjectId,
                                 std::vector<Json> &vConflicts) {
    vConflicts.clear();
    for (const std::string &strValue :
         m_meta.scanGeneric(metastate_detail::kCfMeta,
                            "lineage/conflict/" + encodeSegment(strProjectId) + "/")) {
        try {
            vConflicts.push_back(parseJsonStrict(strValue, "血缘矛盾组"));
        } catch (const std::exception &) {
            return false;
        }
    }
    return true;
}

std::optional<Json> LineageStore::readConflict(const std::string &strProjectId,
                                               const std::string &strConflictId) {
    return readJson(m_meta, conflictKey(strProjectId, strConflictId));
}

bool LineageStore::scanGraph(const std::string &strProjectId, std::vector<Json> &vEntities,
                             std::vector<Json> &vEdges) {
    vEntities.clear();
    vEdges.clear();
    for (const std::string &strValue :
         m_meta.scanGeneric(metastate_detail::kCfMeta,
                            "lineage/entity/" + encodeSegment(strProjectId) + "/")) {
        try {
            vEntities.push_back(parseJsonStrict(strValue, "血缘实体"));
        } catch (const std::exception &) {
            return false;
        }
    }
    for (const std::string &strValue :
         m_meta.scanGeneric(metastate_detail::kCfMeta,
                            "lineage/edge/" + encodeSegment(strProjectId) + "/")) {
        try {
            vEdges.push_back(parseJsonStrict(strValue, "血缘边"));
        } catch (const std::exception &) {
            return false;
        }
    }
    return true;
}

bool LineageStore::scanGraph(const MetaStateReadSnapshot &snapshot,
                             const std::string &strProjectId, std::vector<Json> &vEntities,
                             std::vector<Json> &vEdges) {
    vEntities.clear();
    vEdges.clear();
    std::vector<MetaStateReadSnapshot::Entry> vEntries;
    if (!scanSnapshotPrefix(snapshot, "lineage/entity/" + encodeSegment(strProjectId) + "/",
                            vEntries)) {
        return false;
    }
    vEntities.reserve(vEntries.size());
    for (const MetaStateReadSnapshot::Entry &entry : vEntries) {
        try {
            vEntities.push_back(parseJsonStrict(entry.m_strValue, "血缘实体"));
        } catch (const std::exception &) {
            vEntities.clear();
            vEdges.clear();
            return false;
        }
    }
    if (!scanSnapshotPrefix(snapshot, "lineage/edge/" + encodeSegment(strProjectId) + "/",
                            vEntries)) {
        vEntities.clear();
        vEdges.clear();
        return false;
    }
    vEdges.reserve(vEntries.size());
    for (const MetaStateReadSnapshot::Entry &entry : vEntries) {
        try {
            vEdges.push_back(parseJsonStrict(entry.m_strValue, "血缘边"));
        } catch (const std::exception &) {
            vEntities.clear();
            vEdges.clear();
            return false;
        }
    }
    return true;
}

}  // namespace sp::engine::lineage
