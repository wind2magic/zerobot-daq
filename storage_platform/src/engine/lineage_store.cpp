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

#include <charconv>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/log.h"
#include "engine/keycodec.h"
#include "engine/lineage.h"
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

bool decodeU64(const std::string &strValue, uint64_t &u64Out) {
    const char *pBegin = strValue.data();
    const char *pEnd = pBegin + strValue.size();
    const auto result = std::from_chars(pBegin, pEnd, u64Out);
    return result.ec == std::errc() && result.ptr == pEnd;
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
    return true;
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
    const Json jsRecord = {{"schema_version", 1},
                           {"enabled", bEnabled},
                           {"revision", u64NewRevision}};
    return m_meta.putGenericBatch(metastate_detail::kCfMeta,
                                  {{featureKey(), dumpJson(jsRecord)}});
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

bool LineageStore::ingestFacts(const std::string &strProjectId, const std::vector<Json> &vFacts,
                               const std::string &strReceivedAt, IngestOutcome &outcome,
                               std::string &strError) {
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
    return ingestRecords(strProjectId, vRecords, strReceivedAt, {}, outcome, strError);
}

bool LineageStore::ingestRecords(
    const std::string &strProjectId, const std::vector<ProjectedRecord> &vRecords,
    const std::string &strReceivedAt,
    const std::vector<std::pair<std::string, std::string>> &vExtraPuts, IngestOutcome &outcome,
    std::string &strError) {
    // 旧路径 = 空计划的新路径：最终 KV 与错误文案逐字一致（U0 不改变旧行为）。
    return ingestRecordsWithPlan(strProjectId, vRecords, strReceivedAt, vExtraPuts,
                                 LineageWritePlan(), outcome, strError);
}

bool LineageStore::ingestRecordsWithPlan(
    const std::string &strProjectId, const std::vector<ProjectedRecord> &vRecords,
    const std::string &strReceivedAt,
    const std::vector<std::pair<std::string, std::string>> &vExtraPuts,
    const LineageWritePlan &plan, IngestOutcome &outcome, std::string &strError) {
    outcome = IngestOutcome{};
    if (!readRegistrationSeq(strProjectId, outcome.m_u64RegistrationSeq)) {
        strError = "登记序号读取失败";
        return false;
    }
    struct Prepared {
        ProjectedRecord m_record;
        std::string m_strSha;
        std::string m_strEnvelope;
    };
    std::vector<Prepared> vPrepared;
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
                const std::string strWaitKey = pendingKey(
                    strProjectId, record.m_strProducerComponent + "|" + strSupersedes);
                Json jsWait = mapPuts.contains(strWaitKey)
                                  ? parseJsonStrict(mapPuts[strWaitKey], "pending waiters")
                                  : readJson(m_meta, strWaitKey).value_or(Json::object());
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
                    // 等待者必须保留完整记录体，父到达后才能原样重放；
                    // 首次接收状态与证据由原事实保持，不因重试改写。
                    jsWait["items"].push_back(
                        {{"record_type", record.m_strRecordType},
                         {"record_id", record.m_strRecordId},
                         {"producer_component", record.m_strProducerComponent},
                         {"producer_version", record.m_strProducerVersion},
                         {"supersedes_record_id", strSupersedes},
                         {"record", parseJsonStrict(prepared.m_strEnvelope, "waiter record")},
                         {"subject", record.m_jsSubject},
                         {"links", record.m_vLinks},
                         {"gaps", record.m_vGaps},
                         {"received_at", strReceivedAt}});
                }
                mapPuts[strWaitKey] = dumpJson(jsWait);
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
            const std::string strConflictId = conflictIdFor(
                strProjectId, record.m_strProducerComponent, record.m_strRecordId);
            Json jsConflict = mapConflicts.contains(strConflictId)
                                  ? mapConflicts[strConflictId]
                                  : readJson(m_meta, conflictKey(strProjectId, strConflictId))
                                        .value_or(Json::object());
            const auto fnVariant = [&](const std::string &strSha) {
                return Json{{"record_sha256", strSha},
                            {"evidence_id", evidenceId(strProjectId,
                                                       record.m_strProducerComponent,
                                                       record.m_strRecordId, strSha)},
                            {"record_id", record.m_strRecordId},
                            {"producer", {{"component", record.m_strProducerComponent},
                                          {"version", record.m_strProducerVersion}}}};
            };
            if (jsConflict.empty()) {
                jsConflict = {{"schema_version", 1},
                              {"conflict_id", strConflictId},
                              {"project_id", strProjectId},
                              {"revision", 1},
                              {"subject", record.m_jsSubject},
                              {"state", "OPEN"},
                              {"reason_code", "IMMUTABLE_CONFLICT"},
                              {"variants", Json::array()},
                              {"history", Json::array()},
                              {"created_at", strReceivedAt}};
                jsConflict["variants"].push_back(fnVariant(strOldSha));
            }
            bool bVariantExists = false;
            for (const Json &jsVariant : jsConflict["variants"]) {
                if (jsVariant.value("record_sha256", "") == prepared.m_strSha) {
                    bVariantExists = true;
                }
            }
            if (!bVariantExists) {
                jsConflict["variants"].push_back(fnVariant(prepared.m_strSha));
                jsConflict["revision"] = jsConflict.value("revision", uint64_t{1}) + 1;
            }
            mapConflicts[strConflictId] = jsConflict;
            continue;
        }
        if (outcome.m_u64RegistrationSeq == UINT64_MAX) {
            strError = "登记序号溢出";
            return false;
        }
        const uint64_t u64Seq = outcome.m_u64RegistrationSeq + 1;
        outcome.m_u64RegistrationSeq = u64Seq;
        ++outcome.m_nAccepted;
        outcome.m_vStatuses.push_back("accepted");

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
        mapPuts[factKey(strProjectId, record.m_strRecordId, prepared.m_strSha)] =
            dumpJson(jsFactRecord);
        mapPuts[strIdentityKey] = dumpJson(
            {{"record_sha256", prepared.m_strSha}, {"first_seq", u64Seq}});
        // 父→更正子反向索引；同一父出现两条不相容更正时，主体进冲突组（§12.4）。
        if (!record.m_jsCorrection.is_null() && record.m_jsCorrection.is_object() &&
            !record.m_jsSubject.is_null()) {
            const std::string strSupersedes =
                record.m_jsCorrection.value("supersedes_record_id", "");
            if (!strSupersedes.empty()) {
                const std::string strIndexKey = correctionIndexKey(
                    strProjectId, record.m_strProducerComponent + "|" + strSupersedes);
                Json jsIndex = mapPuts.contains(strIndexKey)
                                   ? parseJsonStrict(mapPuts[strIndexKey], "correction index")
                                   : readJson(m_meta, strIndexKey).value_or(Json::object());
                if (jsIndex.empty()) {
                    jsIndex = {{"project_id", strProjectId}, {"children", Json::array()}};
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
                    jsIndex["children"].push_back(
                        {{"record_id", record.m_strRecordId},
                         {"record_sha256", prepared.m_strSha},
                         {"first_seq", u64Seq}});
                }
                mapPuts[strIndexKey] = dumpJson(jsIndex);
                if (!vOtherChildren.empty()) {
                    // 两条并行更正：两条分支都不作为无争议当前依据。
                    const std::string strConflictId = conflictIdFor(
                        strProjectId, record.m_strProducerComponent, strSupersedes);
                    Json jsConflict = mapConflicts.contains(strConflictId)
                                          ? mapConflicts[strConflictId]
                                          : readJson(m_meta, conflictKey(strProjectId,
                                                                         strConflictId))
                                                .value_or(Json::object());
                    if (jsConflict.empty()) {
                        jsConflict = {{"schema_version", 1},
                                      {"conflict_id", strConflictId},
                                      {"project_id", strProjectId},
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
                             {"evidence_id", evidenceId(strProjectId,
                                                        record.m_strProducerComponent,
                                                        strChildId, strSha)},
                             {"record_id", strChildId},
                             {"producer", {{"component", record.m_strProducerComponent},
                                           {"version", record.m_strProducerVersion}}}});
                        jsConflict["revision"] =
                            jsConflict.value("revision", uint64_t{1}) + 1;
                    };
                    for (const Json &jsChild : jsIndex["children"]) {
                        fnAddVariant(jsChild.value("record_id", ""),
                                     jsChild.value("record_sha256", ""));
                    }
                    mapConflicts[strConflictId] = jsConflict;
                }
            }
        }
        // 父记录到达：把等待它的更正项放入待复核队列（每轮最多 100 项）。
        {
            const std::string strWaitKey = pendingKey(
                strProjectId, record.m_strProducerComponent + "|" + record.m_strRecordId);
            const auto optWaiters = readJson(m_meta, strWaitKey);
            if (optWaiters.has_value() && optWaiters->is_object()) {
                Json jsQueue = {{"project_id", strProjectId},
                                {"parent_record_id", record.m_strRecordId},
                                {"parent_seq", u64Seq},
                                {"items", Json::array()}};
                size_t nQueued = 0;
                for (const Json &jsWaiter : optWaiters->value("items", Json::array())) {
                    if (nQueued >= 100) {
                        break;
                    }
                    Json jsQueued = jsWaiter;
                    // CAS 依据：父记录在入队时的修订（sha）；消费时若已变化则跳过。
                    jsQueued["expected_parent_sha256"] = prepared.m_strSha;
                    jsQueue["items"].push_back(std::move(jsQueued));
                    ++nQueued;
                }
                if (nQueued > 0) {
                    mapPuts["lineage/review/" + encodeSegment(strProjectId) + "/" +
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
            const std::string strNodeId = nodeId(strProjectId, pairRef.first);
            const std::string strEntityKey = entityKey(strProjectId, strNodeId);
            const bool bSubject = pairRef.second;
            Json jsEntity = {{"schema_version", 1},
                              {"node_id", strNodeId},
                              {"ref", pairRef.first},
                              {"state", entityStateFor(bSubject)},
                              {"first_seq", u64Seq},
                              {"generation", u64Generation},
                              {"revisions",
                               Json::array({{{"seq", u64Seq},
                                             {"state", entityStateFor(bSubject)}}})}};
            // 修订链：状态变更追加而非原地覆盖，跨水位回溯才有依据。
            Json jsOld = Json::object();
            bool bHasOld = false;
            const auto iterBatch = mapEntityRecords.find(strEntityKey);
            if (iterBatch != mapEntityRecords.end()) {
                jsOld = iterBatch->second;
                bHasOld = true;
            } else {
                const std::optional<Json> optExisting = readJson(m_meta, strEntityKey);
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
                    jsRevisions.push_back(
                        {{"seq", jsEntity["first_seq"]}, {"state", strOldState}});
                }
                jsRevisions.push_back(
                    {{"seq", u64Seq}, {"state", entityStateFor(bSubject)}});
                jsEntity["revisions"] = jsRevisions;
            }
            mapEntityRecords[strEntityKey] = jsEntity;
            if (u64BuildingGeneration > 0) {
                mapPuts[buildingEntityKey(strProjectId, u64BuildingGeneration, strNodeId)] =
                    dumpJson(jsEntity);
            }
            if (setEntityKeys.insert(strEntityKey).second) {
                ++outcome.m_nEntities;
            }
        }
        for (const Json &jsLink : record.m_vLinks) {
            const std::string strRelationId =
                relationId(strProjectId, jsLink["from"], jsLink["to"],
                           jsLink["type"].get<std::string>(), jsLink["scope"].get<std::string>(),
                           prepared.m_strSha);
            const std::string strEdgeKey = edgeKey(strProjectId, strRelationId);
            if (readJson(m_meta, strEdgeKey).has_value()) {
                continue;
            }
            const std::string strEvidence =
                evidenceId(strProjectId, record.m_strProducerComponent, record.m_strRecordId,
                           prepared.m_strSha);
            const Json jsEdge = {{"schema_version", 1},
                                 {"relation_id", strRelationId},
                                 {"type", jsLink["type"]},
                                 {"from_node_id", nodeId(strProjectId, jsLink["from"])},
                                 {"to_node_id", nodeId(strProjectId, jsLink["to"])},
                                 {"scope", jsLink["scope"]},
                                 {"input_roles", jsLink["input_roles"]},
                                 {"record_type", record.m_strRecordType},
                                 {"record_id", record.m_strRecordId},
                                 {"producer_component", record.m_strProducerComponent},
                                 {"evidence_id", strEvidence},
                                 {"fact_sha256", prepared.m_strSha},
                                 {"valid_from_seq", u64Seq},
                                 {"valid_to_seq", nullptr},
                                 {"generation", u64Generation}};
            mapPuts[strEdgeKey] = dumpJson(jsEdge);
            if (u64BuildingGeneration > 0) {
                mapPuts[buildingEdgeKey(strProjectId, u64BuildingGeneration, strRelationId)] =
                    dumpJson(jsEdge);
            }
            if (setEdgeKeys.insert(strEdgeKey).second) {
                ++outcome.m_nEdges;
            }
        }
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
    // 基础写集合一律落在 cfMeta；顺序取 mapPuts 的字典序，与旧 putGenericBatch 逐键一致。
    const std::string &strBaseCf = MetaState::cfMeta();
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.reserve(mapPuts.size());
    for (const auto &pairPut : mapPuts) {
        vWrites.push_back(MetaState::rawPut(strBaseCf, pairPut.first, pairPut.second));
    }
    if (plan) {
        // 空基础集合也必须执行计划：全 already_received 的批次仍要能只写幂等/回执。
        std::vector<MetaState::RawWrite> vExtras;
        std::string strPlanError;
        if (!plan(outcome, vExtras, strPlanError)) {
            strError = strPlanError.empty() ? "血缘写入计划拒绝" : strPlanError;
            return false;
        }
        // 冲突即拒绝：(CF,key) 与基础集合同键、或 extras 内部重复。统一覆盖 put 与 delete，
        // 不做「后者胜」——那会让计划偷偷改写或删掉本批事实/序号/实体。
        // 允许的形态只有「删除本批未写、但已存在的键」（例如终结时释放 pin）；
        // 删除本批基础记录一律拒绝。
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
            // delete 与 put 用同一判据：同批之内同一 (CF,key) 只允许出现一次。
            //   - delete 撞基础集合 → 计划试图删掉本批事实/序号/实体，拒绝；
            //   - put→delete、delete→put、delete→delete 同键 → 同样命中已登记键，拒绝；
            //   - 因此唯一合法的 delete 是本批未写、已存在的独立键（如释放 pin）。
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
    if (!m_meta.applyBatch(vWrites)) {
        strError = "血缘批次落盘失败";
        return false;
    }
    return true;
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

}  // namespace sp::engine::lineage
