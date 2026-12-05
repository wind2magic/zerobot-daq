/**
 * @file engine_lineage_report_audit_unit.cpp
 * @brief 血缘报告只读判定的逐项单测：七条判据与负例。
 *
 * 约束：
 *   - 只测纯值函数：不启引擎、不开目录、不读时钟、不写键。
 *   - 记录形状照抄 engine_lineage.cpp 的写入路径（v1 内联 2376、v2 Blob 2330、
 *     墓碑 2424），摘要用同一路径重算，避免测试臆造契约。
 *   - 报告 owner 只测未来/候选合约；现有 o/s 与 blob-owner 只测"不是报告保护"的负例。
 */

#include <iostream>
#include <string>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/lineage_report_audit.h"
#include "engine/keycodec.h"
#include "support/engine_unit_support.h"

using sp::Json;
using namespace sp::engine::lineage_report_audit;

namespace {

constexpr char kProject[] = "proj-a";

/** @brief 查询键：`lineage/query/<len>:<project>/<query_id>`。 */
std::string makeKey(const std::string &strProjectId, const std::string &strQueryId) {
    return "lineage/query/" + sp::engine::encodeSegment(strProjectId) + "/" + strQueryId;
}

/** @brief 与写入路径一致的正文（query_id 在摘要后写入）。 */
Json buildBody(const std::string &strProjectId) {
    return {{"schema_version", 1},
            {"query_id", ""},
            {"project_id", strProjectId},
            {"direction", "TRACE"},
            {"nodes", Json::array()},
            {"edges", Json::array()},
            {"counts", {{"nodes", 0}, {"edges", 0}}}};
}

/**
 * @brief 按生产顺序造正文：先用 pre-id 哈希派生 query_id，再算含 ID 的最终摘要。
 *
 * - 历史 v1 内联：apply 对实际完整 `*iterReport` 算 sha（engine_lineage.cpp:2360）。
 * - 现役发布：先填 query_id 再算最终 report_sha256（engine_lineage.cpp:2743-2745）。
 * - pre-id 哈希只用于**派生 ID**，绝不能当成已存摘要。
 */
Json buildFinalReport(const std::string &strProjectId, std::string &strQueryId,
                      std::string &strStoredSha) {
    Json jsReport = buildBody(strProjectId);
    const std::string strPreIdSha = sp::sha256Hex(sp::canonicalJson(jsReport));
    strQueryId = strPreIdSha.substr(0, 32);  // 只用于派生 ID。
    jsReport["query_id"] = strQueryId;
    strStoredSha = sp::sha256Hex(sp::canonicalJson(jsReport));  // 覆盖含 ID 的完整正文。
    return jsReport;
}

/** @brief 历史 v1 内联记录：摘要覆盖完整正文（已含 query_id）。 */
Json buildV1(const std::string &strProjectId, std::string &strQueryId) {
    std::string strSha;
    Json jsReport = buildFinalReport(strProjectId, strQueryId, strSha);
    return {{"schema_version", 1},    {"query_id", strQueryId},
            {"revision", 1},          {"report", jsReport},
            {"report_sha256", strSha}, {"observed_at", "2026-01-01T00:00:00Z"},
            {"purged", false}};
}

/** @brief v2 Blob 记录：摘要同样覆盖含 query_id 的完整正文。 */
Json buildV2(const std::string &strProjectId, std::string &strQueryId,
             std::string &strBlobId) {
    std::string strSha;
    Json jsReport = buildFinalReport(strProjectId, strQueryId, strSha);
    Json jsHeader = jsReport;
    for (const char *pszKey : {"nodes", "edges"}) {
        jsHeader.erase(pszKey);
    }
    strBlobId = "blob-0001";
    return {{"schema_version", 2},       {"query_id", strQueryId},
            {"revision", 1},             {"header", jsHeader},
            {"report_blob_id", strBlobId}, {"report_sha256", strSha},
            {"observed_at", "2026-01-01T00:00:00Z"}, {"purged", false}};
}

/** @brief 墓碑：purge 固定写 schema_version=1，与报告原版本无关（engine_lineage.cpp:2432）。 */
Json buildTombstone(const std::string &strProjectId, int nSchemaVersion, uint64_t u64Revision,
                    std::string &strQueryId) {
    Json jsReport = buildBody(strProjectId);
    strQueryId = sp::sha256Hex(sp::canonicalJson(jsReport)).substr(0, 32);
    return {{"schema_version", nSchemaVersion},
            {"query_id", strQueryId},
            {"revision", u64Revision},
            {"purged", true},
            {"purged_at", "2026-02-01T00:00:00Z"},
            {"reason", "retention"}};
}

/** @brief 候选 report owner：精确指向本报告。 */
ReportOwnerObservation reportOwner(const std::string &strProjectId,
                                   const std::string &strQueryId) {
    ReportOwnerObservation owner;
    owner.m_eState = OwnerObservation::kPresent;
    owner.m_eShape = OwnerShape::kReportCandidate;
    owner.m_strProjectId = strProjectId;
    owner.m_strOwnerId = strQueryId;
    return owner;
}

/** @brief 一条已核清的 v1 观察。 */
ReportRecordObservation goodV1() {
    ReportRecordObservation obs;
    std::string strQueryId;
    obs.m_optRecord = buildV1(kProject, strQueryId);
    obs.m_strKey = makeKey(kProject, strQueryId);
    obs.m_strExpectedProjectId = kProject;
    obs.m_strExpectedQueryId = strQueryId;
    obs.m_owner = reportOwner(kProject, strQueryId);
    return obs;
}

/** @brief 一条 v2 观察：正文对象与 record 的 report_blob_id 关联。 */
ReportRecordObservation goodV2() {
    ReportRecordObservation obs;
    std::string strQueryId;
    std::string strBlobId;
    obs.m_optRecord = buildV2(kProject, strQueryId, strBlobId);
    obs.m_strKey = makeKey(kProject, strQueryId);
    obs.m_strExpectedProjectId = kProject;
    obs.m_strExpectedQueryId = strQueryId;
    obs.m_owner = reportOwner(kProject, strQueryId);
    obs.m_eObject = ObjectObservation::kPresent;
    obs.m_strObservedObjectId = strBlobId;
    obs.m_strObjectTenant = kProject;
    obs.m_strObjectStateName = "COMMITTED";
    return obs;
}

std::string queryIdOf(const ReportRecordObservation &obs) {
    return (*obs.m_optRecord)["query_id"].get<std::string>();
}

// ---- 1) v1 内联：canonical 验证；owner 不适用 ----------------------------

void testV1Inline() {
    const ReportRecordObservation obs = goodV1();
    const ReportAuditResult result = auditReportRecord(obs);
    check(result.m_eShape == ReportShape::kV1Inline, "v1：归为内联形状");
    check(result.m_eDigest == Verdict::kOk, "v1：canonical 重算一致");
    check(result.m_eContent == Verdict::kOk, "v1：正文已验证");
    check(result.m_eOwnership == Ownership::kConsistent, "v1：候选 owner 精确指向");

    // - 内联记录不存在"缺 Blob owner"：确证无 owner 是 NotApplicable，不是 legacy。
    ReportRecordObservation noOwner = obs;
    noOwner.m_owner = ReportOwnerObservation();
    noOwner.m_owner.m_eState = OwnerObservation::kAbsent;
    const ReportAuditResult resultNoOwner = auditReportRecord(noOwner);
    check(resultNoOwner.m_eOwnership == Ownership::kNotApplicable,
          "v1 无 owner：NotApplicable，不套 Blob owner 语义");
    check(resultNoOwner.m_eOwnership != Ownership::kLegacyUnprotected,
          "v1 无 owner：不误报 legacy_unprotected");
    check(resultNoOwner.m_strReason != "legacy_owner_missing", "v1 无 owner：不给缺 owner 原因");

    // - 生产语义：pre-id 哈希只用于派生 ID，已存摘要覆盖含 ID 的完整正文。
    {
        std::string strQueryId;
        Json jsRecord = buildV1(kProject, strQueryId);
        Json jsPreId = buildBody(kProject);
        const std::string strPreIdSha = sp::sha256Hex(sp::canonicalJson(jsPreId));
        const std::string strStored = jsRecord["report_sha256"].get<std::string>();
        check(jsPreId["query_id"].get<std::string>().empty(),
              "v1 语义：pre-id 正文尚无 query_id");
        check(strPreIdSha.substr(0, 32) == strQueryId,
              "v1 语义：query_id 由 pre-id 哈希派生");
        check(strStored != strPreIdSha,
              "v1 语义：已存摘要不是 pre-id 哈希");
        check(strStored == sp::sha256Hex(
                               sp::canonicalJson(jsRecord["report"])),
              "v1 语义：已存摘要覆盖含 ID 的完整正文");
    }

    // - 篡改正文不改摘要：mismatch。
    ReportRecordObservation tampered = obs;
    (*tampered.m_optRecord)["report"]["direction"] = "IMPACT";
    check(auditReportRecord(tampered).m_eDigest == Verdict::kMismatch, "v1 篡改：摘要不一致");

    // - 若错误地把 pre-id 哈希当已存摘要：校验必须失败，不能被当成通过。
    {
        ReportRecordObservation wrong = obs;
        Json jsPreId = buildBody(kProject);
        (*wrong.m_optRecord)["report_sha256"] =
            sp::sha256Hex(sp::canonicalJson(jsPreId));
        check(auditReportRecord(wrong).m_eDigest == Verdict::kMismatch,
              "v1 负例：pre-id 当摘要 -> 不一致");
    }
}

// ---- 2) v2：正文未读 -> 未验；候选 owner 缺失 -> legacy ------------------

void testV2BodyAndLegacy() {
    ReportRecordObservation obs = goodV2();
    obs.m_eObject = ObjectObservation::kNotObserved;
    const ReportAuditResult result = auditReportRecord(obs);
    check(result.m_eShape == ReportShape::kV2Blob, "v2：归为 Blob 形状");
    check(result.m_eDigest == Verdict::kNotApplicable, "v2：header 不能重算正文摘要");
    check(result.m_eContent == Verdict::kUnknown, "v2：正文未读即未验");
    // - 对象**未观察**是比"正文未验"更具体的事实，必须报它，而不是被兜底吞掉。
    check(result.m_strReason == "blob_unobserved", "v2：对象未观察的原因码优先于正文兜底");
    check(result.m_strReason != "blob_content_unverified", "v2：不被正文兜底遮蔽");

    // - 当前生产没有 report owner：确证缺失照实 legacy_unprotected。
    ReportRecordObservation legacy = goodV2();
    legacy.m_owner = ReportOwnerObservation();
    legacy.m_owner.m_eState = OwnerObservation::kAbsent;
    const ReportAuditResult resultLegacy = auditReportRecord(legacy);
    check(resultLegacy.m_eOwnership == Ownership::kLegacyUnprotected,
          "v2 无 report owner：legacy_unprotected");
    // - 具体 owner 诊断必须胜过兜底：不能退化成 blob_content_unverified。
    //   本观察已给出可核的键与已关联且 COMMITTED 的正文对象，所以原因只能是 owner。
    check(resultLegacy.m_strReason != "blob_content_unverified",
          "v2 无 owner：不被正文兜底遮蔽");
    check(resultLegacy.m_strReason == "legacy_owner_missing", "v2 无 owner：原因码明确");
    check(resultLegacy.m_eContent == Verdict::kUnknown, "v2 无 owner：正文仍未验（不因 owner 缺失变成已验证）");
}

// ---- 3) 现有 o / s / blob-owner 都不是报告保护 ---------------------------

void testForeignOwnerShapes() {
    const ReportRecordObservation base = goodV2();
    const std::string strQueryId = queryIdOf(base);

    // - chunkrefs 的 o：owner_id 是 Blob/object ID，不是 query_id。
    ReportRecordObservation chunkRefObject = base;
    chunkRefObject.m_owner.m_eShape = OwnerShape::kChunkRefObject;
    chunkRefObject.m_owner.m_strOwnerId = "blob-0001";
    const ReportAuditResult resultObject = auditReportRecord(chunkRefObject);
    check(resultObject.m_eOwnership == Ownership::kNotReportOwner,
          "chunkref o：不是报告 owner");
    check(resultObject.m_eOwnership != Ownership::kConsistent, "chunkref o：不构成保护");

    // - 即便某个 o 的 owner_id 恰好等于 query_id，也不是报告引用。
    ReportRecordObservation coincidence = base;
    coincidence.m_owner.m_eShape = OwnerShape::kChunkRefObject;
    coincidence.m_owner.m_strOwnerId = strQueryId;
    check(auditReportRecord(coincidence).m_eOwnership == Ownership::kNotReportOwner,
          "chunkref o 撞值：仍不是报告 owner");

    // - 上传会话分片 s。
    ReportRecordObservation session = base;
    session.m_owner.m_eShape = OwnerShape::kChunkRefSession;
    check(auditReportRecord(session).m_eOwnership == Ownership::kNotReportOwner,
          "chunkref s：不是报告 owner");

    // - blob-owner/：数据包归属，带 package 维度，不是报告引用。
    ReportRecordObservation blobOwner = base;
    blobOwner.m_owner.m_eShape = OwnerShape::kBlobOwner;
    check(auditReportRecord(blobOwner).m_eOwnership == Ownership::kNotReportOwner,
          "blob-owner：不是报告 owner");

    // - 无法识别的形状：不作保护。
    ReportRecordObservation unrecognized = base;
    unrecognized.m_owner.m_eShape = OwnerShape::kUnrecognized;
    check(auditReportRecord(unrecognized).m_eOwnership == Ownership::kConflict,
          "未知 owner 形状：不作保护");
}

// ---- 4) 候选 report owner 的精确性负例 -----------------------------------

void testReportOwnerExactness() {
    const ReportRecordObservation base = goodV2();
    const std::string strQueryId = queryIdOf(base);

    // - project 为空：不能判一致。
    ReportRecordObservation emptyProject = base;
    emptyProject.m_owner.m_strProjectId.clear();
    const ReportAuditResult resultEmpty = auditReportRecord(emptyProject);
    check(resultEmpty.m_eOwnership != Ownership::kConsistent, "空 project：不判一致");
    check(resultEmpty.m_eOwnership == Ownership::kConflict, "空 project：判冲突");
    check(resultEmpty.m_strReason == "owner_project_missing", "空 project：原因码明确");
    check(resultEmpty.m_strReason != "blob_content_unverified",
          "空 project：不被正文兜底遮蔽");

    // - project 指向别处。
    ReportRecordObservation foreignProject = base;
    foreignProject.m_owner.m_strProjectId = "proj-b";
    const ReportAuditResult resultForeignOwner = auditReportRecord(foreignProject);
    check(resultForeignOwner.m_eOwnership == Ownership::kConflict, "异项目 owner：判冲突");
    check(resultForeignOwner.m_strReason == "owner_foreign_project",
          "异项目 owner：原因码明确");
    check(resultForeignOwner.m_strReason != "blob_content_unverified",
          "异项目 owner：不被正文兜底遮蔽");

    // - owner_id 指向别的报告。
    ReportRecordObservation wrongId = base;
    wrongId.m_owner.m_strOwnerId = std::string(32, 'b');
    check(auditReportRecord(wrongId).m_eOwnership == Ownership::kConflict,
          "错 owner_id：判冲突");

    // - query_id 严格小写：大写形态不算同一 ID。
    ReportRecordObservation upper = base;
    upper.m_owner.m_strOwnerId = strQueryId;
    for (char &cChar : upper.m_owner.m_strOwnerId) {
        if (cChar >= 'a' && cChar <= 'f') {
            cChar = static_cast<char>(cChar - 'a' + 'A');
        }
    }
    check(upper.m_owner.m_strOwnerId != strQueryId, "用例前提：构造出大小写不同的 ID");
    check(auditReportRecord(upper).m_eOwnership == Ownership::kConflict,
          "大写 query_id：不折叠，判冲突");

    // - owner 指向正确：一致。
    check(auditReportRecord(base).m_eOwnership == Ownership::kConsistent, "精确 owner：一致");
}

// ---- 5) 对象必须与 report_blob_id 关联 -----------------------------------

void testObjectMustLinkToBlobId() {
    const ReportRecordObservation base = goodV2();

    // - 同项目但另一个对象：关联未建立，正文仍不可判。
    ReportRecordObservation otherObject = base;
    otherObject.m_strObservedObjectId = "blob-other";
    const ReportAuditResult resultOther = auditReportRecord(otherObject);
    check(resultOther.m_eContent == Verdict::kUnknown,
          "同项目他对象：正文仍不可判");
    check(resultOther.m_strReason == "object_not_linked_to_report_blob",
          "同项目他对象：原因码明确");
    check(resultOther.m_strReason != "blob_content_unverified",
          "同项目他对象：不被正文兜底遮蔽");

    // - 未给出 object id：无法建立关联。
    ReportRecordObservation noId = base;
    noId.m_strObservedObjectId.clear();
    const ReportAuditResult resultNoId = auditReportRecord(noId);
    check(resultNoId.m_eContent == Verdict::kUnknown, "缺 object id：正文不可判");
    check(resultNoId.m_strReason == "object_not_linked_to_report_blob",
          "缺 object id：关联未建立");
    check(resultNoId.m_strReason != "blob_content_unverified",
          "缺 object id：不被正文兜底遮蔽");

    // - 关联成立但项目不符：foreign（关联已建立，错误在租户）。
    ReportRecordObservation foreign = base;
    foreign.m_strObjectTenant = "proj-b";
    const ReportAuditResult resultForeign = auditReportRecord(foreign);
    check(resultForeign.m_eContent == Verdict::kMismatch, "关联成立但异项目：正文判不一致");
    check(resultForeign.m_strReason == "blob_foreign_project",
          "关联成立但异项目：判 foreign");
    check(resultForeign.m_strReason != "blob_content_unverified",
          "关联成立但异项目：不被正文兜底遮蔽");

    // - 关联成立但未提交：not committed。
    ReportRecordObservation deleted = base;
    deleted.m_strObjectStateName = "DELETED";
    const ReportAuditResult resultDeleted = auditReportRecord(deleted);
    check(resultDeleted.m_eContent == Verdict::kMismatch, "关联成立但未提交：正文判不一致");
    check(resultDeleted.m_strReason == "blob_not_committed",
          "关联成立但未提交：判 not committed");
    check(resultDeleted.m_strReason != "blob_content_unverified",
          "关联成立但未提交：不被正文兜底遮蔽");

    // - 对象缺失 / 读失败：各自原因，同样不被兜底遮蔽。
    ReportRecordObservation absent = base;
    absent.m_eObject = ObjectObservation::kAbsent;
    const ReportAuditResult resultAbsent = auditReportRecord(absent);
    check(resultAbsent.m_eContent == Verdict::kMismatch, "正文对象缺失：判不一致");
    check(resultAbsent.m_strReason == "blob_missing", "正文对象缺失：原因码明确");

    ReportRecordObservation failed = base;
    failed.m_eObject = ObjectObservation::kReadFailed;
    const ReportAuditResult resultFailed = auditReportRecord(failed);
    check(resultFailed.m_eContent == Verdict::kUnknown, "正文读失败：不得折算成已验证");
    check(resultFailed.m_bReadFailure, "正文读失败：置读失败标记");
    check(resultFailed.m_strReason == "blob_read_failed", "正文读失败：原因码明确");

    // - 唯一没有被更具体诊断覆盖的情形（对象未观察）才落到正文兜底。
    ReportRecordObservation unobserved = base;
    unobserved.m_eObject = ObjectObservation::kNotObserved;
    const ReportAuditResult resultUnobserved = auditReportRecord(unobserved);
    check(resultUnobserved.m_eContent == Verdict::kUnknown, "正文对象未观察：正文未验");
    check(resultUnobserved.m_strReason == "blob_unobserved", "正文对象未观察：原因码明确");

    // - 关联成立且同项目已提交：正文对象层面无阻断。
    check(auditReportRecord(base).m_eContent == Verdict::kUnknown,
          "关联成立：正文仍未读，保持未验");
    check(auditReportRecord(base).m_strReason == "blob_content_unverified",
          "关联成立：未验原因仍是正文未读");
}

// ---- 6) 键格式 / 期望项目 / 槽位 ------------------------------------------

void testKeyAndExpectation() {
    const ReportRecordObservation base = goodV1();

    ReportRecordObservation mismatch = base;
    mismatch.m_strExpectedProjectId = "proj-b";
    const ReportAuditResult result = auditReportRecord(mismatch);
    check(result.m_eLookup == Verdict::kMismatch, "期望项目不符：判不对应");
    check(result.m_strReason == "expected_project_mismatch", "期望项目不符：原因码明确");

    // - 键格式无效：判 malformed，不冒充"不对应"。
    ReportRecordObservation badKey = base;
    badKey.m_strKey = "lineage/query/99:proj-a/" + queryIdOf(base);
    const ReportAuditResult resultBadKey = auditReportRecord(badKey);
    check(resultBadKey.m_eKeyFormat == Verdict::kMalformed, "坏键：格式非法");
    check(resultBadKey.m_eLookup == Verdict::kUnknown, "坏键：项目期望未核 -> unknown");
    check(resultBadKey.m_eOwnership != Ownership::kConsistent, "坏键：owner 不凭字符串判一致");

    // - 记录槽位错放。
    ReportRecordObservation displaced = base;
    (*displaced.m_optRecord)["query_id"] = std::string(32, 'd');
    check(auditReportRecord(displaced).m_eLookup == Verdict::kMismatch,
          "槽位错放：记录 ID 与键不符");
}

// ---- 7) 形状严格拒绝 + 墓碑 ---------------------------------------------

/** @brief 形状判据被接受：确实归族（而不是被当成形状损坏）。 */
void checkShapeAccepted(const ReportAuditResult &result, const char *szWhat) {
    check(result.m_eShape != ReportShape::kUnknown, std::string(szWhat) + "：形状应归族");
    check(result.m_strReason != "tombstone_schema_version_invalid" &&
              result.m_strReason != "blob_schema_version_invalid" &&
              result.m_strReason != "inline_schema_version_invalid",
          std::string(szWhat) + "：不因版本号被判形状非法");
}

/** @brief 形状判据被明确拒绝：Unknown + Malformed，且不冒充资产缺失或通过。 */
void checkShapeRejected(const ReportAuditResult &result, const char *szWhat) {
    check(result.m_eShape == ReportShape::kUnknown, std::string(szWhat) + "：形状不归族");
    check(result.m_eDigest == Verdict::kNotApplicable ||
              result.m_eDigest == Verdict::kUnknown || result.m_eDigest == Verdict::kMalformed,
          std::string(szWhat) + "：摘要不判通过");
    check(result.m_eContent != Verdict::kOk, std::string(szWhat) + "：正文不判通过");
}

void testStrictShapes() {
    // - 缺 purged。
    ReportRecordObservation noPurged = goodV1();
    noPurged.m_optRecord->erase("purged");
    const ReportAuditResult resultNoPurged = auditReportRecord(noPurged);
    checkShapeRejected(resultNoPurged, "缺 purged");
    check(resultNoPurged.m_strReason == "purged_missing", "缺 purged：原因码明确");

    // - purged 非 bool。
    ReportRecordObservation notBool = goodV1();
    (*notBool.m_optRecord)["purged"] = "false";
    checkShapeRejected(auditReportRecord(notBool), "purged 非 bool");

    // - 内联与 Blob 同时出现。
    ReportRecordObservation mixed = goodV2();
    (*mixed.m_optRecord)["report"] = buildBody(kProject);
    const ReportAuditResult resultMixed = auditReportRecord(mixed);
    checkShapeRejected(resultMixed, "内联与 Blob 混合");
    check(resultMixed.m_strReason == "shape_inline_and_blob", "混合：原因码明确");

    // - blob_id 为空串 / 非字符串。
    ReportRecordObservation emptyBlob = goodV2();
    (*emptyBlob.m_optRecord)["report_blob_id"] = "";
    const ReportAuditResult resultEmptyBlob = auditReportRecord(emptyBlob);
    checkShapeRejected(resultEmptyBlob, "blob_id 空");
    check(resultEmptyBlob.m_strReason == "report_blob_id_invalid", "blob_id 空：原因码明确");

    ReportRecordObservation nonStringBlob = goodV2();
    (*nonStringBlob.m_optRecord)["report_blob_id"] = 42;
    checkShapeRejected(auditReportRecord(nonStringBlob), "blob_id 非字符串");

    // - schema_version 不符。
    ReportRecordObservation v1WrongVersion = goodV1();
    (*v1WrongVersion.m_optRecord)["schema_version"] = 2;
    checkShapeRejected(auditReportRecord(v1WrongVersion), "内联 schema 非 1");

    ReportRecordObservation v2WrongVersion = goodV2();
    (*v2WrongVersion.m_optRecord)["schema_version"] = 1;
    checkShapeRejected(auditReportRecord(v2WrongVersion), "Blob schema 非 2");
}

void testTombstoneShapeOnly() {
    // - purge 固定写 schema_version=1：是 v2 报告也要写 1。
    ReportRecordObservation obs;
    std::string strQueryId;
    obs.m_optRecord = buildTombstone(kProject, 1, 2, strQueryId);
    obs.m_strKey = makeKey(kProject, strQueryId);
    obs.m_strExpectedProjectId = kProject;
    obs.m_strExpectedQueryId = strQueryId;
    obs.m_owner = ReportOwnerObservation();
    obs.m_owner.m_eState = OwnerObservation::kAbsent;

    const ReportAuditResult result = auditReportRecord(obs);
    check(result.m_eShape == ReportShape::kPurged, "墓碑：归为 purged");
    check(result.m_eTombstone == Verdict::kOk, "墓碑：轻量形状合法");
    check(result.m_eDigest == Verdict::kNotApplicable, "墓碑：无摘要可核");
    check(result.m_eOwnership == Ownership::kLegacyUnprotected, "墓碑无 owner：legacy");

    // - 墓碑写 schema_version=2（误以为保留原版本）：形状非法。
    //   本用例是**单因子**（只错版本号），因此必须给与记录内 query_id 匹配的合法键：
    //   空键会先触发 key_project_unverified，把真正的版本错误遮住，测到的就不是本因子。
    ReportRecordObservation wrongVersion;
    std::string strQueryId2;
    wrongVersion.m_optRecord = buildTombstone(kProject, 2, 2, strQueryId2);
    wrongVersion.m_strKey = makeKey(kProject, strQueryId2);
    wrongVersion.m_strExpectedProjectId = kProject;
    wrongVersion.m_strExpectedQueryId = strQueryId2;
    const ReportAuditResult resultWrong = auditReportRecord(wrongVersion);
    check(resultWrong.m_eKeyFormat == Verdict::kOk, "墓碑版本单因子：键合法，不被键错误遮盖"); 
    checkShapeRejected(resultWrong, "墓碑 schema 非 1");
    // - 形状被拒后墓碑明细不适用：版本非法先让 bShapeCorrupt 成立，m_eShape 归为
    //   kUnknown，⑦ 墓碑段以 m_eShape == kPurged 为前置，因此不再参与判定，
    //   m_eTombstone 保持 kNotApplicable。这不是"放行"，形状拒绝本身已由上一行证明。
    check(resultWrong.m_eTombstone == Verdict::kNotApplicable,
          "墓碑 schema 非 1：形状已被拒，墓碑明细不适用");
    check(resultWrong.m_strReason == "tombstone_schema_version_invalid",
          "墓碑 schema 非 1：原因码明确");

    // - 精确数值正控：signed 与 unsigned 的 1 都必须被接受。
    //   构造器直接写 {"schema_version", 1}（signed）；被赋值 1u 时是 unsigned。
    //   两者都是精确的 1，只认 unsigned 会把 signed 形态误判成非法版本。
    ReportRecordObservation signedOne;
    std::string strQueryIdSigned;
    signedOne.m_optRecord = buildTombstone(kProject, 1, 2, strQueryIdSigned);
    (*signedOne.m_optRecord)["schema_version"] = 1;  // signed integer
    signedOne.m_strKey = makeKey(kProject, strQueryIdSigned);
    signedOne.m_strExpectedProjectId = kProject;
    signedOne.m_strExpectedQueryId = strQueryIdSigned;
    const ReportAuditResult resultSignedOne = auditReportRecord(signedOne);
    check(resultSignedOne.m_eTombstone == Verdict::kOk, "墓碑 schema signed 1：合法");
    check(resultSignedOne.m_strReason != "tombstone_schema_version_invalid",
          "墓碑 schema signed 1：不误判版本非法");

    ReportRecordObservation unsignedOne;
    std::string strQueryIdUnsigned;
    unsignedOne.m_optRecord = buildTombstone(kProject, 1, 2, strQueryIdUnsigned);
    (*unsignedOne.m_optRecord)["schema_version"] = static_cast<unsigned>(1);
    unsignedOne.m_strKey = makeKey(kProject, strQueryIdUnsigned);
    unsignedOne.m_strExpectedProjectId = kProject;
    unsignedOne.m_strExpectedQueryId = strQueryIdUnsigned;
    const ReportAuditResult resultUnsignedOne = auditReportRecord(unsignedOne);
    check(resultUnsignedOne.m_eTombstone == Verdict::kOk, "墓碑 schema unsigned 1：合法");

    // - blob / inline 同样接受 signed 版本号（构造器本就是 signed）。
    ReportRecordObservation v2Signed = goodV2();
    (*v2Signed.m_optRecord)["schema_version"] = 2;  // signed
    checkShapeAccepted(auditReportRecord(v2Signed), "Blob schema signed 2：合法");
    ReportRecordObservation v1Signed = goodV1();
    (*v1Signed.m_optRecord)["schema_version"] = 1;  // signed
    checkShapeAccepted(auditReportRecord(v1Signed), "Inline schema signed 1：合法");

    // - 精确数值：2^32+1 若被 get<int>() 窄化会折回 1 而被误判合法。必须原样拒绝。
    ReportRecordObservation hugeVersion;
    std::string strQueryId3;
    hugeVersion.m_optRecord = buildTombstone(kProject, 1, 2, strQueryId3);
    (*hugeVersion.m_optRecord)["schema_version"] = static_cast<uint64_t>(4294967297ULL);
    hugeVersion.m_strKey = makeKey(kProject, strQueryId3);
    hugeVersion.m_strExpectedProjectId = kProject;
    hugeVersion.m_strExpectedQueryId = strQueryId3;
    const ReportAuditResult resultHuge = auditReportRecord(hugeVersion);
    check(resultHuge.m_eKeyFormat == Verdict::kOk, "墓碑超大版本：键合法前提成立");
    checkShapeRejected(resultHuge, "墓碑 schema=2^32+1：判形状非法");
    check(resultHuge.m_strReason == "tombstone_schema_version_invalid",
          "墓碑 schema=2^32+1：不被窄化成 1");

    // - 负数版本：signed 走 int64_t 取原值后先挡负值，绝不经无符号回绕折回正整数。
    ReportRecordObservation negVersion;
    std::string strQueryId4;
    negVersion.m_optRecord = buildTombstone(kProject, 1, 2, strQueryId4);
    (*negVersion.m_optRecord)["schema_version"] = static_cast<int64_t>(-4294967295LL);
    negVersion.m_strKey = makeKey(kProject, strQueryId4);
    negVersion.m_strExpectedProjectId = kProject;
    negVersion.m_strExpectedQueryId = strQueryId4;
    const ReportAuditResult resultNeg = auditReportRecord(negVersion);
    check(resultNeg.m_eKeyFormat == Verdict::kOk, "墓碑负数版本：键合法前提成立");
    checkShapeRejected(resultNeg, "墓碑 schema 负数：判形状非法");
    check(resultNeg.m_strReason == "tombstone_schema_version_invalid",
          "墓碑 schema 负数：原因码明确（不回绕成 1）");

    // - 浮点版本：不是版本号，即使数值恰为 1.0 也要拒绝（浮点不等于整数语义）。
    ReportRecordObservation floatVersion;
    std::string strQueryId5;
    floatVersion.m_optRecord = buildTombstone(kProject, 1, 2, strQueryId5);
    (*floatVersion.m_optRecord)["schema_version"] = 1.0;  // 浮点 1.0
    floatVersion.m_strKey = makeKey(kProject, strQueryId5);
    floatVersion.m_strExpectedProjectId = kProject;
    floatVersion.m_strExpectedQueryId = strQueryId5;
    const ReportAuditResult resultFloat = auditReportRecord(floatVersion);
    check(resultFloat.m_eKeyFormat == Verdict::kOk, "墓碑浮点版本：键合法前提成立");
    checkShapeRejected(resultFloat, "墓碑 schema 浮点 1.0：判形状非法");
    check(resultFloat.m_strReason == "tombstone_schema_version_invalid",
          "墓碑 schema 浮点 1.0：原因码明确");

    // - 浮点 2.0 同样拒绝。
    ReportRecordObservation floatTwo;
    std::string strQueryId6;
    floatTwo.m_optRecord = buildTombstone(kProject, 1, 2, strQueryId6);
    (*floatTwo.m_optRecord)["schema_version"] = 2.0;
    floatTwo.m_strKey = makeKey(kProject, strQueryId6);
    floatTwo.m_strExpectedProjectId = kProject;
    floatTwo.m_strExpectedQueryId = strQueryId6;
    checkShapeRejected(auditReportRecord(floatTwo), "墓碑 schema 浮点 2.0：判形状非法");

    // - 多故障优先级：键错误与版本错误同时在场时，身份/键错误先报，不重排。
    ReportRecordObservation multi;
    std::string strQueryIdMulti;
    multi.m_optRecord = buildTombstone(kProject, 2, 2, strQueryIdMulti);
    multi.m_strExpectedQueryId = strQueryIdMulti;  // 故意不给键：键不可核
    const ReportAuditResult resultMulti = auditReportRecord(multi);
    check(resultMulti.m_strReason == "key_project_unverified",
          "多故障：键不可核优先于版本错误");

    // - 墓碑带正文：形状非法。
    ReportRecordObservation carries = obs;
    (*carries.m_optRecord)["report_sha256"] = std::string(64, 'a');
    check(auditReportRecord(carries).m_eTombstone == Verdict::kMalformed,
          "墓碑带正文：判形状非法");

    // - 墓碑缺 reason：形状非法。
    ReportRecordObservation noReason = obs;
    noReason.m_optRecord->erase("reason");
    check(auditReportRecord(noReason).m_eTombstone == Verdict::kMalformed,
          "墓碑缺 reason：判形状非法");
}

// ---- 8) 读失败与缺失 -----------------------------------------------------

void testReadFailureAndAbsent() {
    ReportRecordObservation readFailed;
    readFailed.m_bRecordReadFailed = true;
    const ReportAuditResult resultFailed = auditReportRecord(readFailed);
    check(resultFailed.m_bReadFailure, "记录读失败：置标记");
    check(resultFailed.m_strReason == "record_read_failed", "记录读失败：原因码明确");

    const ReportAuditResult resultAbsent = auditReportRecord(ReportRecordObservation());
    check(!resultAbsent.m_bReadFailure, "记录缺失：不是读失败");
    check(resultAbsent.m_strReason == "record_absent", "记录缺失：原因码明确");

    // - owner 读失败与确证不存在严格分开。
    const ReportRecordObservation base = goodV2();
    ReportRecordObservation ownerFailed = base;
    ownerFailed.m_owner = ReportOwnerObservation();
    ownerFailed.m_owner.m_eState = OwnerObservation::kReadFailed;
    const ReportAuditResult resultOwner = auditReportRecord(ownerFailed);
    check(resultOwner.m_eOwnership == Ownership::kUnobserved, "owner 读失败：未观察");
    check(resultOwner.m_eOwnership != Ownership::kLegacyUnprotected,
          "owner 读失败：不并入 legacy");
    check(resultOwner.m_bReadFailure, "owner 读失败：置读失败标记");
}

// ---- 9) 正文兜底只做最后兜底；不引入"可删除"或"正文已验" ----------------

void testBlobContentFallbackOnly() {
    // - 正文在 Blob、对象已关联且 COMMITTED、owner 精确、键与期望全对：
    //   此时没有任何具体诊断，唯一事实就是"正文没读到"，兜底才生效。
    const ReportRecordObservation base = goodV2();
    const ReportAuditResult result = auditReportRecord(base);
    check(result.m_eShape == ReportShape::kV2Blob, "兜底：归为 Blob 形状");
    check(result.m_eContent == Verdict::kUnknown, "兜底：正文未验");
    check(result.m_eDigest == Verdict::kNotApplicable, "兜底：header 不能重算正文摘要");
    check(result.m_eContent != Verdict::kOk, "兜底：绝不表示正文已验证");
    check(result.m_strReason == "blob_content_unverified", "兜底：原因码为正文未验");

    // - 正文未验的记录绝不能被当成"可删除授权"：legacy 也不等于可删。
    check(result.m_eOwnership == Ownership::kConsistent, "兜底：owner 一致");
    check(result.m_eOwnership != Ownership::kLegacyUnprotected,
          "兜底：一致 owner 不判 legacy");

    // - 具体诊断在场时兜底让位（再证一次，避免回归时被 weak 断言放过）。
    ReportRecordObservation foreign = base;
    foreign.m_strObjectTenant = "proj-b";
    check(auditReportRecord(foreign).m_strReason == "blob_foreign_project",
          "兜底让位：他项目正文对象优先于正文未验");

    // - v1 内联仍是完整正文重算，不受本次兜底改动影响。
    const ReportRecordObservation v1 = goodV1();
    check(auditReportRecord(v1).m_eContent == Verdict::kOk, "v1：正文仍按完整正文重算为已验证");
}

}  // namespace

int main() {
    testV1Inline();
    testV2BodyAndLegacy();
    testForeignOwnerShapes();
    testReportOwnerExactness();
    testObjectMustLinkToBlobId();
    testKeyAndExpectation();
    testStrictShapes();
    testTombstoneShapeOnly();
    testReadFailureAndAbsent();
    testBlobContentFallbackOnly();
    std::cout << "血缘报告只读判定：" << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures
              << " 项\n";
    return g_nEngineFailures == 0 ? 0 : 1;
}
