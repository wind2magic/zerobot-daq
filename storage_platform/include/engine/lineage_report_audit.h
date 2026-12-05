/**
 * @file lineage_report_audit.h
 * @brief 血缘报告记录的只读一致性判定（纯值核心）。
 *
 * 判据只有七条，其余一律不判：
 *   - 记录形状：v1 内联 / v2 Blob / purged 墓碑；族外形状不作判断。
 *     缺 `purged`、`purged` 非 bool、schema_version 不符、内联与 Blob 混合、
 *     blob_id 空或非字符串，一律判记录损坏，不当作资产缺失，也不当作验证通过。
 *   - 正文摘要：v1 按 `canonicalJson(report)` 重算；v2 正文未读即未验，不由 header 推断。
 *   - 键与期望 ID：`query_id` 必须与真实解析出的键一致；格式无效与不对应分开报。
 *     `query_id` 由 sha256Hex 生成（严格小写），任何大小写等价都按"不对应"处理。
 *   - owner：生产代码目前**没有**任何 report owner 形状。本模块只认未来/候选合约
 *     `owner_kind="report"`、`project_id=<exact>`、`owner_id=<exact query_id>`；
 *     现有 `o`（chunkrefs 的对象 owner，指向 Blob/object ID）与 `s`（上传会话分片）
 *     以及 `blob-owner/`（数据包归属）都不是报告引用，不得当成报告保护。
 *   - owner 观察缺失（读失败/未读）与确证缺失严格分开，二者都不等于"已核清"。
 *   - 墓碑：purge 固定写 schema_version=1，只判断轻量形状合法；
 *     引用与可回收性不在本模块结论内。
 *   - 只读：不读时钟/文件/网络，不写键，不授权 GC、purge 或索引改动。
 *
 * 实现留在头文件内 inline：引擎单测按"一域一 .cpp"组织，接入生产前不必新增源文件。
 */
#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "common/crypto.h"
#include "common/jsonutil.h"

namespace sp::engine::lineage_report_audit {

/** @brief 记录家族；族外形状不猜。 */
enum class ReportShape { kUnknown, kV1Inline, kV2Blob, kPurged };

/** @brief 一条判据的结论。 */
enum class Verdict {
    kNotApplicable,  ///< 该记录不适用这条判据。
    kOk,             ///< 已核且一致。
    kMismatch,       ///< 已核且不一致。
    kMalformed,      ///< 形状非法，无法按本判据核。
    kUnknown,        ///< 读失败或必要的观察缺失；不得折算成 ok。
};

/** @brief 归属结论；`kLegacyUnprotected` 只是"没有落盘事实兜底"，不是可删除授权。 */
enum class Ownership {
    kNotApplicable,     ///< 该类记录没有 owner 语义（v1 内联记录不存在 Blob owner）。
    kUnobserved,        ///< 没有可用的 owner 观察，或缺 owner 且读失败未排除。
    kConsistent,        ///< 候选 report owner 精确指向本报告。
    kConflict,          ///< 观察到的 owner 自相矛盾，或候选形状不精确。
    kLegacyUnprotected, ///< 确证不存在任何 report owner；只是待迁移，不是可删除。
    kNotReportOwner,    ///< 观察到的 owner 已知属于别的用途（chunkrefs / 数据包归属）。
};

/** @brief `lineage/query/<len>:<project>/<query_id>` 的解析结果。 */
struct RecordKeyFacts {
    bool m_bParsed = false;
    bool m_bProjectSegmentValid = false;  ///< 项目段按长度前缀完整解码。
    std::string m_strProjectId;
    std::string m_strQueryId;
};

/** @brief 显式 owner 观察；`kAbsent` 表示已确证不存在，`kNotObserved` 不是。 */
enum class OwnerObservation { kNotObserved, kPresent, kAbsent, kReadFailed };

/** @brief owner 观察到的形状；区分"像报告 owner"与"已知是别的东西"。 */
enum class OwnerShape {
    kNone,           ///< 没有形状信息。
    kReportCandidate, ///< 未来/候选合约：`owner_kind="report"`。
    kChunkRefObject, ///< chunkrefs 的 `o`：指向 Blob/object ID，不是报告引用。
    kChunkRefSession, ///< chunkrefs 的 `s`：上传会话分片，不是报告引用。
    kBlobOwner,      ///< `blob-owner/`：数据包归属（package 维度），不是报告引用。
    kUnrecognized,   ///< 无法归到任何已知形状；不作保护。
};

/** @brief 一条 report owner 观察；字段都取自实际读到的 owner 记录。 */
struct ReportOwnerObservation {
    OwnerObservation m_eState = OwnerObservation::kNotObserved;
    OwnerShape m_eShape = OwnerShape::kNone;
    std::string m_strProjectId;  ///< 候选合约要求精确等于键项目；空值不算一致。
    std::string m_strOwnerId;    ///< 候选合约要求精确等于键 query_id。
};

/** @brief 正文对象观察；读失败与缺失分开。 */
enum class ObjectObservation { kNotObserved, kPresent, kAbsent, kReadFailed };

/** @brief 一条报告记录的全部输入；所有观察默认"未观察"。 */
struct ReportRecordObservation {
    std::optional<Json> m_optRecord;  ///< 已解析记录值；无原始字节时使用。
    std::string m_strRawRecord;       ///< 原始记录字节；非空时以它为准。
    bool m_bRecordReadFailed = false; ///< 记录本身读取失败。

    std::string m_strKey;             ///< 实际读到的键。
    std::string m_strExpectedProjectId;
    std::string m_strExpectedQueryId;

    ReportOwnerObservation m_owner;  ///< 报告 owner 观察；默认未观察。

    ObjectObservation m_eObject = ObjectObservation::kNotObserved;
    /** 被观察对象的 ID；必须等于记录里的 `report_blob_id` 才算关联。
     *
     * 只凭 tenant 相同就当成报告的正文对象会把任意同项目对象误认成报告正文。
     */
    std::string m_strObservedObjectId;
    std::string m_strObjectTenant;
    std::string m_strObjectStateName;  ///< 对象记录里的 `state`（COMMITTED 等）。
};

/** @brief 判定结论；只含事实名，不含任何动作建议。 */
struct ReportAuditResult {
    ReportShape m_eShape = ReportShape::kUnknown;
    Verdict m_eLookup = Verdict::kUnknown;    ///< query_id 与键/期望 ID 的对应。
    Verdict m_eKeyFormat = Verdict::kUnknown; ///< 键是否按当前布局可解析。
    Verdict m_eDigest = Verdict::kNotApplicable;  ///< v1 正文摘要重算。
    Verdict m_eContent = Verdict::kNotApplicable; ///< 正文是否已验证。
    Ownership m_eOwnership = Ownership::kUnobserved;
    Verdict m_eTombstone = Verdict::kNotApplicable; ///< 墓碑轻量形状。
    bool m_bReadFailure = false;
    std::string m_strReason; ///< 首个阻断原因码；空表示没有阻断。
};

/** @brief 解析报告记录键；格式无效时 `m_bParsed=false`，不猜段边界。 */
inline RecordKeyFacts parseReportRecordKey(const std::string &strKey) {
    RecordKeyFacts facts;
    static const std::string kPrefix = "lineage/query/";
    if (strKey.compare(0, kPrefix.size(), kPrefix) != 0 || strKey.size() <= kPrefix.size()) {
        return facts;
    }
    const std::string strRest = strKey.substr(kPrefix.size());
    const size_t nColon = strRest.find(':');
    if (nColon == std::string::npos || nColon == 0 || nColon > 10) {
        return facts;
    }
    size_t nLength = 0;
    for (size_t nIndex = 0; nIndex < nColon; ++nIndex) {
        if (strRest[nIndex] < '0' || strRest[nIndex] > '9') {
            return facts;
        }
        nLength = nLength * 10 + static_cast<size_t>(strRest[nIndex] - '0');
    }
    const size_t nBodyStart = nColon + 1;
    if (nLength == 0 || nLength > strRest.size() - nBodyStart) {
        return facts;
    }
    facts.m_strProjectId = strRest.substr(nBodyStart, nLength);
    const size_t nAfter = nBodyStart + nLength;
    // - 项目段后必须是唯一 `/`，否则无法唯一确定 query_id 段。
    if (nAfter >= strRest.size() || strRest[nAfter] != '/') {
        return facts;
    }
    facts.m_strQueryId = strRest.substr(nAfter + 1);
    if (facts.m_strQueryId.empty() || facts.m_strQueryId.find('/') != std::string::npos) {
        return facts;
    }
    facts.m_bProjectSegmentValid = true;
    facts.m_bParsed = true;
    return facts;
}

namespace detail {

/** @brief 32/64 位十六进制（大小写同值）。 */
inline bool isHex(const std::string &strValue, size_t nLength) {
    if (strValue.size() != nLength) {
        return false;
    }
    for (const char cChar : strValue) {
        const bool bLower = cChar >= 'a' && cChar <= 'f';
        const bool bUpper = cChar >= 'A' && cChar <= 'F';
        const bool bDigit = cChar >= '0' && cChar <= '9';
        if (!bDigit && !bLower && !bUpper) {
            return false;
        }
    }
    return true;
}

inline std::string lower(std::string strValue) {
    for (char &cChar : strValue) {
        if (cChar >= 'A' && cChar <= 'Z') {
            cChar = static_cast<char>(cChar - 'A' + 'a');
        }
    }
    return strValue;
}

/** @brief (判据, 原因码) 只在尚未记录阻断时落第一条。 */
inline void fail(Verdict &eTarget, ReportAuditResult &result, Verdict eVerdict,
                 const char *szReason) {
    eTarget = eVerdict;
    if (result.m_strReason.empty() && eVerdict != Verdict::kOk &&
        eVerdict != Verdict::kNotApplicable) {
        result.m_strReason = szReason;
    }
}

/**
 * @brief 兜底原因：同样只在尚无阻断时落，且**永不遮蔽**更具体的诊断。
 *
 * `blob_content_unverified` 只表示"v2 正文在 Blob 里、本轮没有读到"，是**最后兜底**：
 * 记录形状、键/期望、正文对象关联（未关联 / 异项目 / 未提交 / 缺失）、owner 观察任何一条
 * 给出具体原因时，都必须保留那条原因，不能退化成"正文未验"。因此本函数在所有分段判定
 * 之后调用，等价于"仅当仍为空才写"。
 */
inline void failFallback(ReportAuditResult &result, const char *szReason) {
    if (result.m_strReason.empty()) {
        result.m_strReason = szReason;
    }
}

/**
 * @brief 取 `schema_version` 的**精确**整数值（按精确数值语义比较）。
 *
 * 直接 `get<int>()` 会把大于 `INT_MAX` 的整数实现定义地窄化（例如 2^32+1 可能折回 1），
 * 于是 `4294967297` 这类版本号会被误判成合法的 1/2。这里按精确数值比较：
 *
 * - **unsigned 与 signed 都必须接受**：生产与测试的构造器直接写字面量 `1`/`2`
 *   （`{"schema_version", 1}`），nlohmann 对这类字面量给的是 **signed** integer，
 *   只认 unsigned 会把合法的 1/2 全部误判为非法。
 * - 判定顺序固定为 **先 unsigned、再 integer**：`is_number_integer()` 对无符号值同样为真，
 *   先问 unsigned 才能拿到不会回绕的 `uint64_t`。
 * - signed 走 `int64_t`：负值先被挡掉，**绝不窄化**，因此不会出现 -4294967295 折回 1。
 * - 浮点、字符串、布尔与非数值一律拒绝：版本号不是可以四舍五入的数量。
 *
 * @return true 仅当该字段是整数值且恰等于 `u64Expected`。
 */
inline bool exactSchemaVersion(const Json &jsRecord, uint64_t u64Expected) {
    if (!jsRecord.contains("schema_version")) {
        return false;
    }
    const Json &jsVersion = jsRecord["schema_version"];
    if (jsVersion.is_number_unsigned()) {
        return jsVersion.get<uint64_t>() == u64Expected;
    }
    if (jsVersion.is_number_integer()) {
        // - 先按 64 位 signed 取原值；负版本号一律非法，不经任何无符号回绕。
        const int64_t nSigned = jsVersion.get<int64_t>();
        if (nSigned < 0) {
            return false;
        }
        return static_cast<uint64_t>(nSigned) == u64Expected;
    }
    // - 浮点/字符串/布尔/null：不是版本号。
    return false;
}

/** @brief 记录形状阻断的原因；形状本身在归族结束后统一落 kUnknown。 */
inline void failShape(ReportAuditResult &result, const char *szReason) {
    if (result.m_strReason.empty()) {
        result.m_strReason = szReason;
    }
}

}  // namespace detail

/** @brief 判定一条已读报告记录；只读，不产生动作。 */
inline ReportAuditResult auditReportRecord(const ReportRecordObservation &obs) {
    ReportAuditResult result;
    result.m_bReadFailure = obs.m_bRecordReadFailed;

    // ① 取记录：读失败不能当成"没有字段"。
    std::optional<Json> optRecord;
    if (!obs.m_strRawRecord.empty()) {
        try {
            optRecord = parseJsonStrict(obs.m_strRawRecord, "血缘报告记录");
        } catch (const std::exception &) {
            result.m_strReason = "record_unparsable";
            result.m_eContent = Verdict::kMalformed;
        }
    } else {
        optRecord = obs.m_optRecord;
    }
    if (!optRecord.has_value()) {
        if (result.m_strReason.empty()) {
            result.m_strReason = result.m_bReadFailure ? "record_read_failed" : "record_absent";
        }
        result.m_eLookup = Verdict::kUnknown;
        result.m_eOwnership = Ownership::kUnobserved;
        return result;
    }
    if (!optRecord->is_object()) {
        result.m_strReason = "record_not_object";
        return result;
    }
    const Json &jsRecord = *optRecord;

    // ② 键格式与期望 ID：格式无效与不对应分开报。
    const RecordKeyFacts keyFacts = parseReportRecordKey(obs.m_strKey);
    const bool bHasExpected = !obs.m_strExpectedProjectId.empty() ||
                              !obs.m_strExpectedQueryId.empty();
    if (obs.m_strKey.empty()) {
        result.m_eKeyFormat = bHasExpected ? Verdict::kUnknown : Verdict::kNotApplicable;
    } else if (!keyFacts.m_bParsed) {
        detail::fail(result.m_eKeyFormat, result, Verdict::kMalformed, "key_malformed");
    } else {
        result.m_eKeyFormat = Verdict::kOk;
    }
    const std::string strRecordQueryId =
        jsRecord.contains("query_id") && jsRecord["query_id"].is_string()
            ? jsRecord["query_id"].get<std::string>()
            : std::string();
    if (!detail::isHex(strRecordQueryId, 32)) {
        detail::fail(result.m_eLookup, result, Verdict::kMalformed, "query_id_malformed");
    } else if (keyFacts.m_bParsed && !obs.m_strExpectedQueryId.empty() &&
               keyFacts.m_strQueryId != obs.m_strExpectedQueryId) {
        // - query_id 由 sha256Hex 生成，严格小写：大小写差异就是不同 ID，不折叠。
        // 先核键与期望：期望 ID 就是调用方要找的那一份报告。
        detail::fail(result.m_eLookup, result, Verdict::kMismatch, "expected_query_mismatch");
    } else if (keyFacts.m_bParsed && !obs.m_strExpectedProjectId.empty() &&
               keyFacts.m_strProjectId != obs.m_strExpectedProjectId) {
        detail::fail(result.m_eLookup, result, Verdict::kMismatch, "expected_project_mismatch");
    } else if (!keyFacts.m_bParsed && bHasExpected) {
        detail::fail(result.m_eLookup, result, Verdict::kUnknown, "key_project_unverified");
    } else if (keyFacts.m_bParsed && strRecordQueryId != keyFacts.m_strQueryId) {
        // 记录自称的 ID 与它所在的键不符：记录被放进了别人的槽位。
        detail::fail(result.m_eLookup, result, Verdict::kMismatch, "query_id_key_mismatch");
    } else if (result.m_eLookup == Verdict::kUnknown) {
        result.m_eLookup = Verdict::kOk;
    }

    // ③ 形状归族：先做严格的轻量结构校验，不合格直接判记录损坏。
    //
    // - purge 固定写 schema_version=1（engine_lineage.cpp:2432），与本记录是否曾是 v2 无关。
    // - 缺 `purged`、`purged` 非 bool、版本号不符、内联与 Blob 同时出现、blob_id 空或非字符串，
    //   都是记录形状错误，不是"资产缺失"，也不许当成验证通过。
    bool bShapeCorrupt = false;
    const bool bHasPurged = jsRecord.contains("purged");
    if (bHasPurged && !jsRecord["purged"].is_boolean()) {
        detail::failShape(result, "purged_not_boolean");
        bShapeCorrupt = true;
    }
    const bool bPurged = bHasPurged && jsRecord["purged"].is_boolean() &&
                         jsRecord["purged"].get<bool>() == true;
    const bool bHasInline = jsRecord.contains("report");
    const bool bHasBlob = jsRecord.contains("report_blob_id");
    if (bHasInline && bHasBlob) {
        // - 正文不可能既内联又在 Blob 里：混合形状不猜哪一份是真的。
        detail::failShape(result, "shape_inline_and_blob");
        bShapeCorrupt = true;
    }
    // - 版本号按**精确数值**比较：不允许 get<int>() 把 2^32+1 这类大整数窄化成 1/2。
    const bool bSchemaIs1 = detail::exactSchemaVersion(jsRecord, 1);
    const bool bSchemaIs2 = detail::exactSchemaVersion(jsRecord, 2);
    if (bPurged) {
        if (bHasInline || bHasBlob) {
            detail::failShape(result, "tombstone_carries_body");
            bShapeCorrupt = true;
        }
        if (!bSchemaIs1) {
            detail::failShape(result, "tombstone_schema_version_invalid");
            bShapeCorrupt = true;
        }
        if (!bShapeCorrupt) {
            result.m_eShape = ReportShape::kPurged;
        }
    } else if (bHasBlob) {
        const bool bBlobIdOk = jsRecord["report_blob_id"].is_string() &&
                               !jsRecord["report_blob_id"].get<std::string>().empty();
        if (!bBlobIdOk) {
            detail::failShape(result, "report_blob_id_invalid");
            bShapeCorrupt = true;
        }
        if (!bSchemaIs2) {
            detail::failShape(result, "blob_schema_version_invalid");
            bShapeCorrupt = true;
        }
        // - 内联与 Blob 同时出现已在上面记过原因；这里只需保证不归族。
        if (!bShapeCorrupt) {
            result.m_eShape = ReportShape::kV2Blob;
        }
    } else if (bHasInline) {
        if (!bSchemaIs1) {
            detail::failShape(result, "inline_schema_version_invalid");
            bShapeCorrupt = true;
        }
        if (!bShapeCorrupt) {
            result.m_eShape = ReportShape::kV1Inline;
        }
    } else {
        detail::failShape(result, "shape_unrecognized");
        bShapeCorrupt = true;
    }
    // - 生产写入路径一律写 `purged` 布尔：缺字段就是形状损坏，不按默认 false 处理。
    if (!bHasPurged) {
        detail::failShape(result, "purged_missing");
        bShapeCorrupt = true;
    }
    if (bShapeCorrupt) {
        result.m_eShape = ReportShape::kUnknown;
    }

    // ④ v1 摘要按写入路径重算；v2 正文未读就是未验，不由 header 反推。
    if (result.m_eShape == ReportShape::kV1Inline) {
        const bool bHasDigest = jsRecord.contains("report_sha256") &&
                                jsRecord["report_sha256"].is_string();
        if (!jsRecord["report"].is_object()) {
            detail::fail(result.m_eDigest, result, Verdict::kMalformed, "inline_report_not_object");
        } else if (!bHasDigest ||
                   !detail::isHex(jsRecord["report_sha256"].get<std::string>(), 64)) {
            detail::fail(result.m_eDigest, result, Verdict::kMalformed, "report_sha256_malformed");
        } else {
            // - 生产先填 query_id 再算最终摘要（engine_lineage.cpp:2360、2743-2745）。
            const std::string strRecomputed = sha256Hex(canonicalJson(jsRecord["report"]));
            if (strRecomputed == detail::lower(jsRecord["report_sha256"].get<std::string>())) {
                result.m_eDigest = Verdict::kOk;
                result.m_eContent = Verdict::kOk;
            } else {
                detail::fail(result.m_eDigest, result, Verdict::kMismatch,
                             "inline_report_digest_mismatch");
                detail::fail(result.m_eContent, result, Verdict::kMismatch,
                             "inline_report_digest_mismatch");
            }
        }
    } else if (result.m_eShape == ReportShape::kV2Blob) {
        const bool bHasDigest = jsRecord.contains("report_sha256") &&
                                jsRecord["report_sha256"].is_string() &&
                                detail::isHex(jsRecord["report_sha256"].get<std::string>(), 64);
        const bool bHasHeader = jsRecord.contains("header") && jsRecord["header"].is_object();
        if (!bHasDigest || !bHasHeader) {
            detail::fail(result.m_eDigest, result, Verdict::kMalformed, "blob_header_malformed");
        } else {
            // - 正文在 Blob 中：header 不能重算正文摘要，只能标未验。
            //   注意这里**不落原因码**：正文未验是事实，但"为什么没验上"必须由后面的
            //   对象关联段给出（未关联 / 异项目 / 未提交 / 缺失 / 读失败）。若在此处就写
            //   blob_content_unverified，它会把那些更具体的诊断全部遮蔽掉。
            result.m_eDigest = Verdict::kNotApplicable;
            result.m_eContent = Verdict::kUnknown;
        }
    } else if (result.m_eShape == ReportShape::kPurged) {
        result.m_eDigest = Verdict::kNotApplicable;
        result.m_eContent = Verdict::kNotApplicable;
    }

    // ⑤ 正文对象关联：必须就是记录里 report_blob_id 指的那个对象。
    //
    // - 只凭 tenant 相同会把任意同项目对象误认成报告正文，因此先核 ID 关联。
    if (result.m_eShape == ReportShape::kV2Blob) {
        const std::string strDeclaredBlobId =
            jsRecord.contains("report_blob_id") && jsRecord["report_blob_id"].is_string()
                ? jsRecord["report_blob_id"].get<std::string>()
                : std::string();
        const bool bLinked = !obs.m_strObservedObjectId.empty() && !strDeclaredBlobId.empty() &&
                             obs.m_strObservedObjectId == strDeclaredBlobId;
        switch (obs.m_eObject) {
            case ObjectObservation::kNotObserved:
                detail::fail(result.m_eContent, result, Verdict::kUnknown, "blob_unobserved");
                break;
            case ObjectObservation::kReadFailed:
                result.m_bReadFailure = true;
                detail::fail(result.m_eContent, result, Verdict::kUnknown, "blob_read_failed");
                break;
            case ObjectObservation::kAbsent:
                detail::fail(result.m_eContent, result, Verdict::kMismatch, "blob_missing");
                break;
            case ObjectObservation::kPresent:
                if (!bLinked) {
                    // - 观察到的对象不是本报告声明的那个：关联未建立，正文仍不可判。
                    detail::fail(result.m_eContent, result, Verdict::kUnknown,
                                 "object_not_linked_to_report_blob");
                } else if (keyFacts.m_bParsed && !obs.m_strObjectTenant.empty() &&
                           obs.m_strObjectTenant != keyFacts.m_strProjectId) {
                    detail::fail(result.m_eContent, result, Verdict::kMismatch,
                                 "blob_foreign_project");
                } else if (obs.m_strObjectTenant.empty() ||
                           obs.m_strObjectStateName != "COMMITTED") {
                    detail::fail(result.m_eContent, result, Verdict::kMismatch,
                                 "blob_not_committed");
                }
                break;
        }
    }

    // ⑥ 归属：只认未来/候选的 report owner 合约；现有 o/s 与 blob-owner 都不是报告引用。
    //
    // - 身份锚来自真实解析出的键；query_id 由 sha256Hex 生成，严格小写，不做大小写折叠。
    // - 空 project 不构成一致；任何非 report 形状的 owner 都不能保护报告。
    const bool bAnchorUsable = keyFacts.m_bParsed;
    const ReportOwnerObservation &owner = obs.m_owner;
    switch (owner.m_eState) {
        case OwnerObservation::kPresent: {
            const std::string &strKeyQueryId = keyFacts.m_strQueryId;
            const bool bReportShape = owner.m_eShape == OwnerShape::kReportCandidate;
            // - 已知的别用途 owner：如实判"不是报告保护"，而不是指向冲突。
            const bool bForeignShape = owner.m_eShape == OwnerShape::kChunkRefObject ||
                                       owner.m_eShape == OwnerShape::kChunkRefSession ||
                                       owner.m_eShape == OwnerShape::kBlobOwner;
            const bool bIdExact =
                bAnchorUsable && !owner.m_strOwnerId.empty() && owner.m_strOwnerId == strKeyQueryId;
            const bool bProjectExact = bAnchorUsable && !owner.m_strProjectId.empty() &&
                                       !keyFacts.m_strProjectId.empty() &&
                                       owner.m_strProjectId == keyFacts.m_strProjectId;
            if (bForeignShape) {
                result.m_eOwnership = Ownership::kNotReportOwner;
                if (result.m_strReason.empty()) {
                    result.m_strReason = "owner_not_report_shape";
                }
            } else if (!bReportShape || !bIdExact || !bProjectExact) {
                result.m_eOwnership = Ownership::kConflict;
                if (result.m_strReason.empty()) {
                    // - 空 project 与空 owner_id 各自给原因，不合并成"指向别处"。
                    if (!bReportShape) {
                        result.m_strReason = "owner_shape_unrecognized";
                    } else if (!bAnchorUsable) {
                        result.m_strReason = "owner_unverifiable_without_key";
                    } else if (owner.m_strProjectId.empty()) {
                        result.m_strReason = "owner_project_missing";
                    } else if (!bProjectExact) {
                        result.m_strReason = "owner_foreign_project";
                    } else {
                        result.m_strReason = "owner_not_this_report";
                    }
                }
            } else {
                result.m_eOwnership = Ownership::kConsistent;
            }
            break;
        }
        case OwnerObservation::kAbsent:
            // - 确证不存在 owner：按记录家族给结论，不把"缺 Blob owner"套到内联记录上。
            if (result.m_eShape == ReportShape::kV1Inline) {
                result.m_eOwnership = Ownership::kNotApplicable;
            } else {
                result.m_eOwnership = Ownership::kLegacyUnprotected;
                if (result.m_strReason.empty()) {
                    result.m_strReason = "legacy_owner_missing";
                }
            }
            break;
        case OwnerObservation::kReadFailed:
            result.m_bReadFailure = true;
            result.m_eOwnership = Ownership::kUnobserved;
            if (result.m_strReason.empty()) {
                result.m_strReason = "owner_read_failed";
            }
            break;
        case OwnerObservation::kNotObserved:
            result.m_eOwnership = Ownership::kUnobserved;
            if (result.m_strReason.empty()) {
                result.m_strReason = "owner_unobserved";
            }
            break;
    }

    // ⑦ 墓碑：只判轻量形状，不判引用与可回收性。
    if (result.m_eShape == ReportShape::kPurged) {
        const bool bHasPurgedAt = jsRecord.contains("purged_at") &&
                                  jsRecord["purged_at"].is_string() &&
                                  !jsRecord["purged_at"].get<std::string>().empty();
        const bool bHasReason = jsRecord.contains("reason") && jsRecord["reason"].is_string() &&
                                !jsRecord["reason"].get<std::string>().empty();
        const bool bCarriesBody = jsRecord.contains("report") ||
                                  jsRecord.contains("report_blob_id") ||
                                  jsRecord.contains("header") ||
                                  jsRecord.contains("report_sha256");
        if (!bHasPurgedAt || !bHasReason || bCarriesBody) {
            detail::fail(result.m_eTombstone, result, Verdict::kMalformed,
                         bCarriesBody ? "tombstone_carries_body" : "tombstone_incomplete");
        } else {
            result.m_eTombstone = Verdict::kOk;
        }
    }

    // ⑧ 最后兜底：v2 正文仍在 Blob 里且本轮没有读到（content 仍为 kUnknown）时，
    //    只有前面所有分段（形状/键/期望/对象关联/owner）都没给出具体原因，才落
    //    `blob_content_unverified`。它绝不遮蔽任何更具体的诊断。
    if (result.m_eShape == ReportShape::kV2Blob && result.m_eContent == Verdict::kUnknown) {
        detail::failFallback(result, "blob_content_unverified");
    }
    return result;
}

}  // namespace sp::engine::lineage_report_audit
