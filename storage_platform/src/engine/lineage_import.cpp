/**
 * @file lineage_import.cpp
 * @brief 血缘导入计划：index 与 transfer manifest 的整批校验与逐项裁决。
 *
 * 约束：
 *   - 不做文件/网络 I/O；输入是已解析 JSON，字节校验由读取阶段完成（§12.1）。
 *   - 整批失败只返回首个确定性原因；逐项失败不终止整批（§11.2、§12.2）。
 *   - 输出与对象键顺序无关：消息只用序号和固定字段名，计划项按 index 顺序生成。
 *   - 本文件只裁决索引级问题；FILE_MISSING/HASH_MISMATCH 由引擎读文件后回填。
 */

#include "engine/lineage_import.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/pathcheck.h"
#include "common/timeutil.h"
#include "engine/lineage.h"

namespace sp::engine::lineage {
namespace {

constexpr int64_t kMaxSafeInteger = 9007199254740991LL;
constexpr int64_t kPayloadSchemaVersion = 1;
constexpr size_t kMaxBatchEntries = 10000;
constexpr size_t kMaxRecordTypeBytes = 64;
constexpr size_t kMaxProducerComponentBytes = 256;
constexpr size_t kMaxProducerVersionBytes = 128;
constexpr size_t kMaxPathBytes = 1024;
constexpr size_t kMaxPointerBytes = 2048;
constexpr size_t kMaxReasonBytes = 512;
constexpr size_t kMaxTimeBytes = 64;

constexpr char kPlatformRecordPrefix[] = "platform_";
constexpr char kPlatformProducerPrefix[] = "platform/";

// 整批错误码；与 §11.2 的 lineage_invalid_index/lineage_invalid_manifest/
// lineage_capacity_exceeded 对齐。
constexpr char kCodeInvalidIndex[] = "lineage_invalid_index";
constexpr char kCodeInvalidManifest[] = "lineage_invalid_manifest";
constexpr char kCodeCapacityExceeded[] = "lineage_capacity_exceeded";

// 逐项原因码（§11.2）；accepted 项的原因码留空，线上为 null。
constexpr char kReasonInvalidPayload[] = "INVALID_PAYLOAD";
constexpr char kReasonUnsupportedParser[] = "UNSUPPORTED_PARSER";
constexpr char kReasonForbiddenRecordType[] = "FORBIDDEN_RECORD_TYPE";
constexpr char kReasonInvalidCorrection[] = "INVALID_CORRECTION";

// 字段集合同时承担"允许字段"与"必填字段"：这些 Schema 对象都没有可选键，
// 可空语义通过字段值为 null 表达（occurred_at/event_seq/correction）。
const std::vector<std::string> &manifestFields() {
    static const std::vector<std::string> s_vFields = {
        "schema_version", "transfer_id", "created_at", "files", "external_refs"};
    return s_vFields;
}

const std::vector<std::string> &indexFields() {
    static const std::vector<std::string> s_vFields = {
        "schema_version", "transfer_id", "created_at", "records"};
    return s_vFields;
}

const std::vector<std::string> &recordFields() {
    static const std::vector<std::string> s_vFields = {
        "record_type", "payload_schema_version", "record_id", "producer", "occurred_at",
        "event_seq", "source", "correction"};
    return s_vFields;
}

const std::vector<std::string> &fileFields() {
    static const std::vector<std::string> s_vFields = {"path", "size_bytes", "sha256"};
    return s_vFields;
}

const std::vector<std::string> &producerFields() {
    static const std::vector<std::string> s_vFields = {"component", "version"};
    return s_vFields;
}

const std::vector<std::string> &sourceFields() {
    static const std::vector<std::string> s_vFields = {"path", "sha256", "locator"};
    return s_vFields;
}

const std::vector<std::string> &locatorFields() {
    static const std::vector<std::string> s_vFields = {"kind", "value"};
    return s_vFields;
}

const std::vector<std::string> &correctionFields() {
    static const std::vector<std::string> s_vFields = {
        "supersedes_record_id", "corrected_by", "corrected_at", "reason"};
    return s_vFields;
}

bool isLowerHex(const std::string &strValue, size_t nLength) {
    if (strValue.size() != nLength) {
        return false;
    }
    for (const char cChar : strValue) {
        const bool bDigit = cChar >= '0' && cChar <= '9';
        const bool bLower = cChar >= 'a' && cChar <= 'f';
        if (!bDigit && !bLower) {
            return false;
        }
    }
    return true;
}

bool startsWith(const std::string &strValue, const std::string &strPrefix) {
    return strValue.size() >= strPrefix.size() &&
           strValue.compare(0, strPrefix.size(), strPrefix) == 0;
}

bool isAnyInteger(const Json &jsValue) {
    return jsValue.is_number_unsigned() || jsValue.is_number_integer();
}

bool isIntegerEqual(const Json &jsValue, int64_t i64Expected) {
    if (jsValue.is_number_unsigned()) {
        return jsValue.get<uint64_t>() == static_cast<uint64_t>(i64Expected);
    }
    if (jsValue.is_number_integer()) {
        return jsValue.get<int64_t>() == i64Expected;
    }
    return false;
}

// 读取 [i64Min, i64Max] 内的整数；浮点、布尔与字符串一律拒绝。
bool readInteger(const Json &jsValue, int64_t i64Min, int64_t i64Max, int64_t &i64Out) {
    if (jsValue.is_number_unsigned()) {
        const uint64_t u64Value = jsValue.get<uint64_t>();
        if (u64Value > static_cast<uint64_t>(i64Max)) {
            return false;
        }
        const int64_t i64Value = static_cast<int64_t>(u64Value);
        if (i64Value < i64Min) {
            return false;
        }
        i64Out = i64Value;
        return true;
    }
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value < i64Min || i64Value > i64Max) {
            return false;
        }
        i64Out = i64Value;
        return true;
    }
    return false;
}

// 对象字段集合校验：未知字段只报告字节序最小的一个，保证与键顺序无关。
bool hasExactFields(const Json &jsObject, const std::vector<std::string> &vFields,
                    const std::string &strWhat, std::string &strError) {
    if (!jsObject.is_object()) {
        strError = strWhat + " 必须是对象";
        return false;
    }
    for (const std::string &strField : vFields) {
        if (!jsObject.contains(strField)) {
            strError = strWhat + " 缺少字段：" + strField;
            return false;
        }
    }
    std::string strUnknown;
    for (auto iter = jsObject.begin(); iter != jsObject.end(); ++iter) {
        if (std::find(vFields.begin(), vFields.end(), iter.key()) != vFields.end()) {
            continue;
        }
        if (strUnknown.empty() || iter.key() < strUnknown) {
            strUnknown = iter.key();
        }
    }
    if (!strUnknown.empty()) {
        strError = strWhat + " 含未知字段：" + strUnknown;
        return false;
    }
    return true;
}

bool requireStringValue(const Json &jsObject, const std::string &strField, size_t nMinBytes,
                        size_t nMaxBytes, const std::string &strWhat, std::string &strOut,
                        std::string &strError) {
    const auto iter = jsObject.find(strField);
    if (iter == jsObject.end() || !iter->is_string()) {
        strError = strWhat + "." + strField + " 必须是字符串";
        return false;
    }
    const std::string strValue = iter->get<std::string>();
    if (strValue.size() < nMinBytes || strValue.size() > nMaxBytes) {
        strError = strWhat + "." + strField + " 长度越界";
        return false;
    }
    if (!isValidUtf8(strValue)) {
        strError = strWhat + "." + strField + " 不是合法 UTF-8";
        return false;
    }
    strOut = strValue;
    return true;
}

// 只读取形状合法且非空的短字符串；供整批扫描跳过无法定位的记录项。
bool readShortString(const Json &jsObject, const std::string &strField, size_t nMaxBytes,
                     std::string &strOut) {
    const auto iter = jsObject.find(strField);
    if (iter == jsObject.end() || !iter->is_string()) {
        return false;
    }
    const std::string strValue = iter->get<std::string>();
    if (strValue.empty() || strValue.size() > nMaxBytes || !isValidUtf8(strValue)) {
        return false;
    }
    strOut = strValue;
    return true;
}

// 可空时间字段：必填键；值为 null 时仅当 bNullable 才接受。
bool readTime(const Json &jsObject, const std::string &strField, bool bNullable,
              const std::string &strWhat, std::string &strOut, std::string &strError) {
    const auto iter = jsObject.find(strField);
    if (iter == jsObject.end()) {
        strError = strWhat + " 缺少字段：" + strField;
        return false;
    }
    if (iter->is_null()) {
        if (!bNullable) {
            strError = strWhat + "." + strField + " 不能为 null";
            return false;
        }
        strOut.clear();
        return true;
    }
    if (!iter->is_string()) {
        strError = strWhat + "." + strField + " 必须是 RFC 3339 时间或 null";
        return false;
    }
    const std::string strValue = iter->get<std::string>();
    if (strValue.size() > kMaxTimeBytes || !parseRfc3339(strValue).has_value()) {
        strError = strWhat + "." + strField + " 必须是 RFC 3339 时间";
        return false;
    }
    strOut = strValue;
    return true;
}

// Schema path：相对路径、非空、无空段/点段、无反斜杠/冒号/控制字符、合法 UTF-8。
bool validatePath(const std::string &strPath, std::string &strError) {
    if (strPath.empty() || strPath.size() > kMaxPathBytes) {
        strError = "路径长度非法";
        return false;
    }
    if (!isValidUtf8(strPath)) {
        strError = "路径不是合法 UTF-8";
        return false;
    }
    if (strPath.front() == '/') {
        strError = "路径必须是相对路径";
        return false;
    }
    size_t nStart = 0;
    while (nStart <= strPath.size()) {
        const size_t nSlash = strPath.find('/', nStart);
        const size_t nEnd = nSlash == std::string::npos ? strPath.size() : nSlash;
        const std::string strSegment = strPath.substr(nStart, nEnd - nStart);
        if (strSegment.empty()) {
            strError = "路径含空路径段";
            return false;
        }
        if (strSegment == "." || strSegment == "..") {
            strError = "路径含点段";
            return false;
        }
        for (const char cChar : strSegment) {
            const unsigned char uChar = static_cast<unsigned char>(cChar);
            if (uChar < 0x20 || uChar == 0x7f || cChar == '\\' || cChar == ':') {
                strError = "路径含控制字符、反斜杠或冒号";
                return false;
            }
        }
        if (nSlash == std::string::npos) {
            break;
        }
        nStart = nSlash + 1;
    }
    return true;
}

bool validateLocator(const Json &jsLocator, std::string &strError) {
    if (!hasExactFields(jsLocator, locatorFields(), "source.locator", strError)) {
        return false;
    }
    const auto iterKind = jsLocator.find("kind");
    if (!iterKind->is_string()) {
        strError = "source.locator.kind 必须是字符串";
        return false;
    }
    const std::string strKind = iterKind->get<std::string>();
    const Json &jsValue = *jsLocator.find("value");
    if (strKind == "json_pointer") {
        if (!jsValue.is_string()) {
            strError = "source.locator.value 必须是字符串";
            return false;
        }
        const std::string strPointer = jsValue.get<std::string>();
        if (strPointer.size() > kMaxPointerBytes || !isValidUtf8(strPointer)) {
            strError = "JSON Pointer 长度或编码非法";
            return false;
        }
        if (!strPointer.empty() && strPointer.front() != '/') {
            strError = "JSON Pointer 必须以 / 开头或为空";
            return false;
        }
        for (size_t nIndex = 0; nIndex < strPointer.size(); ++nIndex) {
            if (strPointer[nIndex] != '~') {
                continue;
            }
            if (nIndex + 1 >= strPointer.size() ||
                (strPointer[nIndex + 1] != '0' && strPointer[nIndex + 1] != '1')) {
                strError = "JSON Pointer 的 ~ 转义非法";
                return false;
            }
        }
        return true;
    }
    if (strKind == "jsonl_line") {
        int64_t i64Line = 0;
        if (!readInteger(jsValue, 1, kMaxSafeInteger, i64Line)) {
            strError = "jsonl_line 必须是 >=1 的整数";
            return false;
        }
        return true;
    }
    strError = "未知 locator.kind";
    return false;
}

bool validateProducer(const Json &jsProducer, std::string &strComponent, std::string &strError) {
    if (!hasExactFields(jsProducer, producerFields(), "producer", strError)) {
        return false;
    }
    std::string strVersion;
    if (!requireStringValue(jsProducer, "component", 1, kMaxProducerComponentBytes, "producer",
                            strComponent, strError)) {
        return false;
    }
    return requireStringValue(jsProducer, "version", 1, kMaxProducerVersionBytes, "producer",
                              strVersion, strError);
}

bool validateSource(const Json &jsSource, std::string &strError) {
    if (!hasExactFields(jsSource, sourceFields(), "source", strError)) {
        return false;
    }
    std::string strPath;
    if (!requireStringValue(jsSource, "path", 1, kMaxPathBytes, "source", strPath, strError)) {
        return false;
    }
    if (!validatePath(strPath, strError)) {
        strError = "source.path 非法：" + strError;
        return false;
    }
    std::string strSha;
    if (!requireStringValue(jsSource, "sha256", 64, 64, "source", strSha, strError)) {
        return false;
    }
    if (!isLowerHex(strSha, 64)) {
        strError = "source.sha256 必须是 64 位小写十六进制";
        return false;
    }
    return validateLocator(*jsSource.find("locator"), strError);
}

// 更正只校验自身形状与字段；父记录是否存在、是否同主体由关联阶段判定（§12.4）。
bool validateCorrection(const Json &jsCorrection, const std::string &strRecordId,
                        std::string &strError) {
    if (!hasExactFields(jsCorrection, correctionFields(), "correction", strError)) {
        return false;
    }
    std::string strSupersedes;
    if (!requireStringValue(jsCorrection, "supersedes_record_id", 1, kMaxBusinessIdBytes,
                            "correction", strSupersedes, strError)) {
        return false;
    }
    if (strSupersedes == strRecordId) {
        strError = "correction.supersedes_record_id 不能等于 record_id";
        return false;
    }
    std::string strCorrectedBy;
    if (!requireStringValue(jsCorrection, "corrected_by", 1, kMaxBusinessIdBytes, "correction",
                            strCorrectedBy, strError)) {
        return false;
    }
    std::string strCorrectedAt;
    if (!readTime(jsCorrection, "corrected_at", false, "correction", strCorrectedAt, strError)) {
        return false;
    }
    std::string strReason;
    return requireStringValue(jsCorrection, "reason", 1, kMaxReasonBytes, "correction", strReason,
                              strError);
}

bool isSupportedRecordType(const std::string &strType) {
    const auto &vTypes = supportedRecordTypes();
    return std::find(vTypes.begin(), vTypes.end(), strType) != vTypes.end();
}

enum class BatchFailure {
    kNone,
    kInvalidIndex,
    kInvalidManifest,
    kCapacityExceeded,
};

struct ManifestFacts {
    std::string m_strTransferId;
    std::string m_strCreatedAt;
    std::map<std::string, std::string> m_mapFileSha;
};

struct IndexFacts {
    std::string m_strTransferId;
    std::string m_strCreatedAt;
};

void rejectBatch(ImportPlan &plan, BatchFailure eFailure, const std::string &strError) {
    switch (eFailure) {
        case BatchFailure::kInvalidIndex:
            plan.m_strErrorCode = kCodeInvalidIndex;
            break;
        case BatchFailure::kInvalidManifest:
            plan.m_strErrorCode = kCodeInvalidManifest;
            break;
        case BatchFailure::kCapacityExceeded:
            plan.m_strErrorCode = kCodeCapacityExceeded;
            break;
        case BatchFailure::kNone:
            plan.m_strErrorCode = kCodeInvalidIndex;
            break;
    }
    plan.m_strErrorMessage = strError;
    plan.m_vItems.clear();
    plan.m_bOk = false;
}

bool validateManifest(const Json &jsManifest, ManifestFacts &facts, BatchFailure &eFailure,
                      std::string &strError) {
    eFailure = BatchFailure::kInvalidManifest;
    if (!hasExactFields(jsManifest, manifestFields(), "transfer manifest", strError)) {
        return false;
    }
    const Json &jsSchema = *jsManifest.find("schema_version");
    if (!isAnyInteger(jsSchema)) {
        strError = "manifest.schema_version 必须是整数";
        return false;
    }
    if (!isIntegerEqual(jsSchema, 1)) {
        strError = "不支持的 manifest.schema_version";
        return false;
    }
    if (!requireStringValue(jsManifest, "transfer_id", 1, kMaxBusinessIdBytes, "manifest",
                            facts.m_strTransferId, strError)) {
        return false;
    }
    if (!readTime(jsManifest, "created_at", false, "manifest", facts.m_strCreatedAt, strError)) {
        return false;
    }
    const Json &jsFiles = *jsManifest.find("files");
    if (!jsFiles.is_array()) {
        strError = "manifest.files 必须是数组";
        return false;
    }
    if (jsFiles.empty()) {
        strError = "manifest.files 不能为空";
        return false;
    }
    if (jsFiles.size() > kMaxBatchEntries) {
        eFailure = BatchFailure::kCapacityExceeded;
        strError = "manifest.files 超过 10000 条上限";
        return false;
    }
    const Json &jsRefs = *jsManifest.find("external_refs");
    if (!jsRefs.is_array()) {
        strError = "manifest.external_refs 必须是数组";
        return false;
    }
    if (jsRefs.size() > kMaxBatchEntries) {
        eFailure = BatchFailure::kCapacityExceeded;
        strError = "manifest.external_refs 超过 10000 条上限";
        return false;
    }
    std::vector<std::string> vPaths;
    vPaths.reserve(jsFiles.size());
    for (size_t nIndex = 0; nIndex < jsFiles.size(); ++nIndex) {
        const Json &jsEntry = jsFiles[nIndex];
        const std::string strWhat = "manifest.files[" + std::to_string(nIndex) + "]";
        if (!hasExactFields(jsEntry, fileFields(), strWhat, strError)) {
            return false;
        }
        std::string strPath;
        if (!requireStringValue(jsEntry, "path", 1, kMaxPathBytes, strWhat, strPath, strError)) {
            return false;
        }
        if (!validatePath(strPath, strError)) {
            strError = strWhat + ".path 非法：" + strError;
            return false;
        }
        int64_t i64Size = 0;
        if (!readInteger(*jsEntry.find("size_bytes"), 0, kMaxSafeInteger, i64Size)) {
            strError = strWhat + ".size_bytes 必须是 0..2^53-1 的整数";
            return false;
        }
        std::string strSha;
        if (!requireStringValue(jsEntry, "sha256", 64, 64, strWhat, strSha, strError)) {
            return false;
        }
        if (!isLowerHex(strSha, 64)) {
            strError = strWhat + ".sha256 必须是 64 位小写十六进制";
            return false;
        }
        if (facts.m_mapFileSha.contains(strPath)) {
            strError = strWhat + ".path 与之前的文件重复";
            return false;
        }
        facts.m_mapFileSha.emplace(strPath, strSha);
        vPaths.push_back(strPath);
    }
    // 文件名不能同时充当目录：拒绝文件/目录前缀冲突（§12.1）。
    for (size_t nIndex = 0; nIndex < vPaths.size(); ++nIndex) {
        const std::string &strPath = vPaths[nIndex];
        for (size_t nSlash = strPath.find('/'); nSlash != std::string::npos;
             nSlash = strPath.find('/', nSlash + 1)) {
            const std::string strAncestor = strPath.substr(0, nSlash);
            if (facts.m_mapFileSha.contains(strAncestor)) {
                strError = "manifest.files[" + std::to_string(nIndex) +
                           "] 与另一个文件构成文件/目录前缀冲突";
                return false;
            }
        }
    }
    return true;
}

bool validateIndex(const Json &jsIndex, IndexFacts &facts, BatchFailure &eFailure,
                   std::string &strError) {
    eFailure = BatchFailure::kInvalidIndex;
    if (!hasExactFields(jsIndex, indexFields(), "lineage index", strError)) {
        return false;
    }
    const Json &jsSchema = *jsIndex.find("schema_version");
    if (!isAnyInteger(jsSchema)) {
        strError = "index.schema_version 必须是整数";
        return false;
    }
    if (!isIntegerEqual(jsSchema, 1)) {
        strError = "不支持的 index.schema_version";
        return false;
    }
    if (!requireStringValue(jsIndex, "transfer_id", 1, kMaxBusinessIdBytes, "index",
                            facts.m_strTransferId, strError)) {
        return false;
    }
    if (!readTime(jsIndex, "created_at", false, "index", facts.m_strCreatedAt, strError)) {
        return false;
    }
    const Json &jsRecords = *jsIndex.find("records");
    if (!jsRecords.is_array()) {
        strError = "index.records 必须是数组";
        return false;
    }
    if (jsRecords.empty()) {
        strError = "index.records 不能为空";
        return false;
    }
    if (jsRecords.size() > kMaxBatchEntries) {
        eFailure = BatchFailure::kCapacityExceeded;
        strError = "index.records 超过 10000 条上限";
        return false;
    }
    return true;
}

// 记录 source 与 manifest 条目的交叉核对；形状问题留给逐项裁决。
bool crossCheckSource(const Json &jsRecord, const ManifestFacts &facts,
                      const std::string &strWhat, BatchFailure &eFailure, std::string &strError) {
    const auto iterSource = jsRecord.find("source");
    if (iterSource == jsRecord.end() || !iterSource->is_object()) {
        return true;
    }
    const auto iterPath = iterSource->find("path");
    if (iterPath == iterSource->end() || !iterPath->is_string()) {
        return true;
    }
    const std::string strPath = iterPath->get<std::string>();
    std::string strPathError;
    if (!validatePath(strPath, strPathError)) {
        // 非法路径本身由逐项裁决报 INVALID_PAYLOAD，不据此拒绝整批。
        return true;
    }
    const auto iterFile = facts.m_mapFileSha.find(strPath);
    if (iterFile == facts.m_mapFileSha.end()) {
        eFailure = BatchFailure::kInvalidIndex;
        strError = strWhat + " 的 source.path 未列入 manifest.files";
        return false;
    }
    const auto iterSha = iterSource->find("sha256");
    if (iterSha == iterSource->end() || !iterSha->is_string()) {
        return true;
    }
    const std::string strSha = iterSha->get<std::string>();
    if (!isLowerHex(strSha, 64)) {
        return true;
    }
    if (strSha != iterFile->second) {
        eFailure = BatchFailure::kInvalidIndex;
        strError = strWhat + " 的 source.sha256 与 manifest 条目不一致";
        return false;
    }
    return true;
}

bool validateRecords(const Json &jsRecords, const ManifestFacts &facts, BatchFailure &eFailure,
                     std::string &strError) {
    std::set<std::pair<std::string, std::string>> setSeen;
    for (size_t nIndex = 0; nIndex < jsRecords.size(); ++nIndex) {
        const Json &jsRecord = jsRecords[nIndex];
        if (!jsRecord.is_object()) {
            continue;
        }
        const std::string strWhat = "records[" + std::to_string(nIndex) + "]";
        std::string strType;
        std::string strId;
        const bool bHasType =
            readShortString(jsRecord, "record_type", kMaxRecordTypeBytes, strType);
        const bool bHasId =
            readShortString(jsRecord, "record_id", kMaxBusinessIdBytes, strId);
        if (bHasType && bHasId && !setSeen.insert({strType, strId}).second) {
            eFailure = BatchFailure::kInvalidIndex;
            strError = strWhat + " 与之前的 (record_type, record_id) 重复";
            return false;
        }
        // 已注册类型的 payload 版本由冻结注册表决定；不受支持即整批拒绝。
        if (bHasType && isSupportedRecordType(strType) &&
            jsRecord.contains("payload_schema_version")) {
            const Json &jsVersion = *jsRecord.find("payload_schema_version");
            if (isAnyInteger(jsVersion) &&
                !isIntegerEqual(jsVersion, kPayloadSchemaVersion)) {
                eFailure = BatchFailure::kInvalidIndex;
                strError = strWhat + " 的 payload_schema_version 不被该 record_type 支持";
                return false;
            }
        }
        if (!crossCheckSource(jsRecord, facts, strWhat, eFailure, strError)) {
            return false;
        }
    }
    return true;
}

// 记录自身形状（Schema index_record）：各字段独立校验，合法子对象即回填副本。
bool readRecordShape(const Json &jsRecord, ImportPlanItem &item, std::string &strComponent) {
    std::string strError;
    if (!jsRecord.is_object()) {
        return false;
    }
    if (!hasExactFields(jsRecord, recordFields(), "record", strError)) {
        return false;
    }
    bool bOk = true;
    if (!requireStringValue(jsRecord, "record_type", 1, kMaxRecordTypeBytes, "record",
                            item.m_strRecordType, strError)) {
        bOk = false;
    }
    if (!requireStringValue(jsRecord, "record_id", 1, kMaxBusinessIdBytes, "record",
                            item.m_strRecordId, strError)) {
        bOk = false;
    }
    int64_t i64Version = 0;
    if (!readInteger(*jsRecord.find("payload_schema_version"), 1, kMaxSafeInteger, i64Version)) {
        bOk = false;
    }
    std::string strComponentLocal;
    if (validateProducer(*jsRecord.find("producer"), strComponentLocal, strError)) {
        item.m_jsProducer = *jsRecord.find("producer");
        strComponent = strComponentLocal;
    } else {
        bOk = false;
    }
    std::string strTime;
    if (!readTime(jsRecord, "occurred_at", true, "record", strTime, strError)) {
        bOk = false;
    }
    const Json &jsSeq = *jsRecord.find("event_seq");
    if (!jsSeq.is_null()) {
        int64_t i64Seq = 0;
        if (!readInteger(jsSeq, 0, kMaxSafeInteger, i64Seq)) {
            bOk = false;
        }
    }
    if (validateSource(*jsRecord.find("source"), strError)) {
        item.m_jsSource = *jsRecord.find("source");
    } else {
        bOk = false;
    }
    const Json &jsCorrection = *jsRecord.find("correction");
    if (!jsCorrection.is_null() && !jsCorrection.is_object()) {
        bOk = false;
    }
    return bOk;
}

ImportPlanItem planRecord(const Json &jsRecord, size_t nOrdinal) {
    ImportPlanItem item;
    item.m_nOrdinal = nOrdinal;
    std::string strComponent;
    if (!readRecordShape(jsRecord, item, strComponent)) {
        item.m_strStatus = importItemStatusText(ImportItemStatus::kInvalid);
        item.m_strReasonCode = kReasonInvalidPayload;
        return item;
    }
    // 外部类型冒用平台命名空间一律拒绝；平台类型本身由内部适配器负责（§10.2）。
    if (!startsWith(item.m_strRecordType, kPlatformRecordPrefix) &&
        startsWith(strComponent, kPlatformProducerPrefix)) {
        item.m_strStatus = importItemStatusText(ImportItemStatus::kInvalid);
        item.m_strReasonCode = kReasonForbiddenRecordType;
        return item;
    }
    if (jsRecord["correction"].is_object()) {
        std::string strCorrectionError;
        if (!validateCorrection(jsRecord["correction"], item.m_strRecordId,
                                strCorrectionError)) {
            item.m_strStatus = importItemStatusText(ImportItemStatus::kInvalid);
            item.m_strReasonCode = kReasonInvalidCorrection;
            return item;
        }
    }
    if (!isSupportedRecordType(item.m_strRecordType)) {
        item.m_strStatus = importItemStatusText(ImportItemStatus::kUnsupported);
        item.m_strReasonCode = kReasonUnsupportedParser;
        return item;
    }
    item.m_strStatus = importItemStatusText(ImportItemStatus::kAccepted);
    item.m_strReasonCode.clear();
    return item;
}

}  // namespace

const char *importItemStatusText(ImportItemStatus eStatus) {
    switch (eStatus) {
        case ImportItemStatus::kAccepted:
            return "accepted";
        case ImportItemStatus::kAlreadyReceived:
            return "already_received";
        case ImportItemStatus::kPendingReference:
            return "pending_reference";
        case ImportItemStatus::kInvalid:
            return "invalid";
        case ImportItemStatus::kConflict:
            return "conflict";
        case ImportItemStatus::kUnsupported:
            return "unsupported";
        case ImportItemStatus::kCanceled:
            return "canceled";
    }
    return "invalid";
}

bool planLineageImport(const Json &jsIndex, const Json &jsManifest, ImportPlan &plan) {
    plan = ImportPlan{};
    ManifestFacts manifestFacts;
    IndexFacts indexFacts;
    BatchFailure eFailure = BatchFailure::kNone;
    std::string strError;
    if (!validateManifest(jsManifest, manifestFacts, eFailure, strError)) {
        rejectBatch(plan, eFailure, strError);
        return false;
    }
    if (!validateIndex(jsIndex, indexFacts, eFailure, strError)) {
        rejectBatch(plan, eFailure, strError);
        return false;
    }
    // 两份文档必须描述同一次交接；不一致按 §11.2 的「清单不一致」拒绝整批。
    // created_at 按 RFC3339 文本逐字节比较，避免秒以下精度被截断后误判相同。
    if (manifestFacts.m_strTransferId != indexFacts.m_strTransferId) {
        rejectBatch(plan, BatchFailure::kInvalidManifest,
                    "index 与 manifest 的 transfer_id 不一致");
        return false;
    }
    if (manifestFacts.m_strCreatedAt != indexFacts.m_strCreatedAt) {
        rejectBatch(plan, BatchFailure::kInvalidManifest,
                    "index 与 manifest 的 created_at 不一致");
        return false;
    }
    const Json &jsRecords = *jsIndex.find("records");
    if (!validateRecords(jsRecords, manifestFacts, eFailure, strError)) {
        rejectBatch(plan, eFailure, strError);
        return false;
    }
    plan.m_vItems.reserve(jsRecords.size());
    for (size_t nIndex = 0; nIndex < jsRecords.size(); ++nIndex) {
        plan.m_vItems.push_back(planRecord(jsRecords[nIndex], nIndex));
    }
    plan.m_strTransferId = manifestFacts.m_strTransferId;
    plan.m_bOk = true;
    return true;
}

}  // namespace sp::engine::lineage
