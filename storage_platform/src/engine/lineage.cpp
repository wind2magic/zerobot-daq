/**
 * @file lineage.cpp
 * @brief 血缘实体/关系身份与 native@1 规范投影的实现。
 *
 * 约束：
 *   - 摘要算法只处理 JCS 子集；非 ASCII 键、浮点与超安全整数一律拒绝，避免不同进程
 *     对同一对象算出不同字节。
 *   - 关系约束来自编译期注册表（relation-registry.json），不接受调用方覆盖。
 *   - 规范化是幂等的；实时登记、回填与重试必须调用同一函数。
 */

#include "engine/lineage.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "common/crypto.h"
#include "common/pathcheck.h"

namespace sp::engine::lineage {
namespace {

constexpr int64_t kMaxSafeInteger = 9007199254740991LL;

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


bool requireExactFields(const Json &jsObject, const std::set<std::string> &setAllowed,
                        const std::set<std::string> &setRequired, const std::string &strWhat,
                        std::string &strError) {
    if (!jsObject.is_object()) {
        strError = strWhat + " 必须是对象";
        return false;
    }
    for (auto iter = jsObject.begin(); iter != jsObject.end(); ++iter) {
        if (!setAllowed.contains(iter.key())) {
            strError = strWhat + " 含未知字段：" + iter.key();
            return false;
        }
    }
    for (const std::string &strField : setRequired) {
        if (!jsObject.contains(strField)) {
            strError = strWhat + " 缺少字段：" + strField;
            return false;
        }
    }
    return true;
}

bool requireString(const Json &jsObject, const std::string &strField, size_t nMinLength,
                   size_t nMaxLength, std::string &strError) {
    const auto iter = jsObject.find(strField);
    if (iter == jsObject.end() || !iter->is_string()) {
        strError = strField + " 必须是字符串";
        return false;
    }
    const std::string strValue = iter->get<std::string>();
    if (strValue.size() < nMinLength || strValue.size() > nMaxLength) {
        strError = strField + " 长度越界";
        return false;
    }
    if (!isValidUtf8(strValue)) {
        strError = strField + " 不是合法 UTF-8";
        return false;
    }
    return true;
}

bool requireInteger(const Json &jsObject, const std::string &strField, int64_t i64Min,
                    int64_t i64Max, int64_t &i64Out, std::string &strError) {
    const auto iter = jsObject.find(strField);
    if (iter == jsObject.end()) {
        strError = strField + " 缺失";
        return false;
    }
    if (iter->is_number_unsigned()) {
        const uint64_t u64Value = iter->get<uint64_t>();
        if (u64Value > static_cast<uint64_t>(i64Max)) {
            strError = strField + " 超出范围";
            return false;
        }
        i64Out = static_cast<int64_t>(u64Value);
    } else if (iter->is_number_integer()) {
        i64Out = iter->get<int64_t>();
    } else {
        strError = strField + " 必须是整数";
        return false;
    }
    if (i64Out < i64Min || i64Out > i64Max) {
        strError = strField + " 超出范围";
        return false;
    }
    return true;
}

bool requireSha256(const Json &jsObject, const std::string &strField, std::string &strError) {
    const auto iter = jsObject.find(strField);
    if (iter == jsObject.end() || !iter->is_string() ||
        !isLowerHex(iter->get<std::string>(), 64)) {
        strError = strField + " 必须是 64 位小写十六进制摘要";
        return false;
    }
    return true;
}

bool requireId32(const Json &jsObject, const std::string &strField, std::string &strError) {
    const auto iter = jsObject.find(strField);
    if (iter == jsObject.end() || !iter->is_string() ||
        !isLowerHex(iter->get<std::string>(), 32)) {
        strError = strField + " 必须是 32 位小写十六进制 ID";
        return false;
    }
    return true;
}

[[maybe_unused]] bool requireTime(const Json &jsObject, const std::string &strField, std::string &strError) {
    static const std::regex s_regexTime(
        R"(^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(\.[0-9]{1,9})?(Z|[+-][0-9]{2}:[0-9]{2})$)",
        std::regex::ECMAScript);
    const auto iter = jsObject.find(strField);
    if (iter == jsObject.end() || !iter->is_string() ||
        !std::regex_match(iter->get<std::string>(), s_regexTime)) {
        strError = strField + " 必须是 RFC 3339 时间";
        return false;
    }
    return true;
}

bool validatePath(const std::string &strPath, std::string &strError) {
    if (strPath.empty() || strPath.size() > 1024 || strPath.front() == '/' ||
        !isValidUtf8(strPath)) {
        strError = "source.path 非法";
        return false;
    }
    size_t nStart = 0;
    while (nStart <= strPath.size()) {
        const size_t nSlash = strPath.find('/', nStart);
        const std::string strSegment =
            strPath.substr(nStart, nSlash == std::string::npos ? std::string::npos : nSlash - nStart);
        if (strSegment.empty() || strSegment == "." || strSegment == "..") {
            strError = "source.path 含空段或点段";
            return false;
        }
        for (const char cChar : strSegment) {
            const unsigned char uChar = static_cast<unsigned char>(cChar);
            if (uChar < 0x20 || uChar == 0x7f || cChar == '\\' || cChar == ':') {
                strError = "source.path 含非法字符";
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
    if (!requireExactFields(jsLocator, {"kind", "value"}, {"kind", "value"}, "source.locator",
                            strError)) {
        return false;
    }
    const auto iterKind = jsLocator.find("kind");
    if (!iterKind->is_string()) {
        strError = "locator.kind 必须是字符串";
        return false;
    }
    const std::string strKind = iterKind->get<std::string>();
    if (strKind == "json_pointer") {
        if (!requireString(jsLocator, "value", 0, 2048, strError)) {
            return false;
        }
        const std::string strPointer = jsLocator["value"].get<std::string>();
        if (!strPointer.empty() && strPointer.front() != '/') {
            strError = "JSON Pointer 必须以 / 开头或为空";
            return false;
        }
        for (size_t n = 0; n < strPointer.size(); ++n) {
            if (strPointer[n] == '~' && (n + 1 >= strPointer.size() ||
                                         (strPointer[n + 1] != '0' && strPointer[n + 1] != '1'))) {
                strError = "JSON Pointer 的 ~ 转义非法";
                return false;
            }
        }
        return true;
    }
    if (strKind == "jsonl_line") {
        int64_t i64Line = 0;
        return requireInteger(jsLocator, "value", 1, kMaxSafeInteger, i64Line, strError);
    }
    strError = "未知 locator.kind";
    return false;
}

bool validateSourceLocator(const Json &jsSource, std::string &strError) {
    if (!requireExactFields(jsSource, {"path", "sha256", "locator"}, {"path", "sha256", "locator"},
                            "source", strError)) {
        return false;
    }
    if (!requireString(jsSource, "path", 1, 1024, strError)) {
        return false;
    }
    if (!validatePath(jsSource["path"].get<std::string>(), strError)) {
        return false;
    }
    if (!requireSha256(jsSource, "sha256", strError)) {
        return false;
    }
    return validateLocator(jsSource["locator"], strError);
}

bool validateSourceRef(const Json &jsSourceRef, std::string &strError) {
    if (!requireExactFields(jsSourceRef, {"package_id", "version", "manifest_digest"},
                            {"package_id", "version", "manifest_digest"}, "source_ref", strError)) {
        return false;
    }
    if (!requireId32(jsSourceRef, "package_id", strError)) {
        return false;
    }
    int64_t i64Version = 0;
    if (!requireInteger(jsSourceRef, "version", 1, kMaxSafeInteger, i64Version, strError)) {
        return false;
    }
    return requireSha256(jsSourceRef, "manifest_digest", strError);
}

bool validateNativeRef(const Json &jsNativeRef, std::string &strError) {
    if (!jsNativeRef.is_object()) {
        strError = "native_ref 必须是对象";
        return false;
    }
    const auto iterKind = jsNativeRef.find("kind");
    if (iterKind == jsNativeRef.end() || !iterKind->is_string()) {
        strError = "native_ref.kind 缺失";
        return false;
    }
    const std::string strKind = iterKind->get<std::string>();
    if (strKind == "SNAPSHOT_EXPORT") {
        return requireExactFields(jsNativeRef, {"kind", "snapshot_id", "sha256"},
                                  {"kind", "snapshot_id", "sha256"}, "native_ref", strError) &&
               requireString(jsNativeRef, "snapshot_id", 1, kMaxBusinessIdBytes, strError) &&
               requireSha256(jsNativeRef, "sha256", strError);
    }
    if (strKind == "WORKFLOW_HISTORY") {
        int64_t i64Episode = 0;
        int64_t i64ReviewSeq = 0;
        return requireExactFields(jsNativeRef,
                                  {"kind", "package_id", "episode_index", "review_id", "review_seq",
                                   "sha256"},
                                  {"kind", "package_id", "episode_index", "review_id", "review_seq",
                                   "sha256"},
                                  "native_ref", strError) &&
               requireId32(jsNativeRef, "package_id", strError) &&
               requireInteger(jsNativeRef, "episode_index", 0, kMaxSafeInteger, i64Episode,
                              strError) &&
               requireString(jsNativeRef, "review_id", 1, kMaxBusinessIdBytes, strError) &&
               requireInteger(jsNativeRef, "review_seq", 1, kMaxSafeInteger, i64ReviewSeq,
                              strError) &&
               requireSha256(jsNativeRef, "sha256", strError);
    }
    if (strKind == "PACKAGE_MANIFEST") {
        int64_t i64Version = 0;
        return requireExactFields(jsNativeRef,
                                  {"kind", "package_id", "version", "manifest_digest", "sha256"},
                                  {"kind", "package_id", "version", "manifest_digest", "sha256"},
                                  "native_ref", strError) &&
               requireId32(jsNativeRef, "package_id", strError) &&
               requireInteger(jsNativeRef, "version", 1, kMaxSafeInteger, i64Version, strError) &&
               requireSha256(jsNativeRef, "manifest_digest", strError) &&
               requireSha256(jsNativeRef, "sha256", strError);
    }
    strError = "未知 native_ref.kind";
    return false;
}

[[maybe_unused]] bool validateProducer(const Json &jsProducer, std::string &strError) {
    return requireExactFields(jsProducer, {"component", "version"}, {"component", "version"},
                              "producer", strError) &&
           requireString(jsProducer, "component", 1, 256, strError) &&
           requireString(jsProducer, "version", 1, 128, strError);
}

const std::set<std::string> &namedKinds() {
    static const std::set<std::string> s_setKinds = {
        "episode", "run", "snapshot", "review", "evaluation",
        "candidate", "release", "runtime", "deployment", "service"};
    return s_setKinds;
}

const std::set<std::string> &inputRoles() {
    static const std::set<std::string> s_setRoles = {
        "ADMISSION", "OBSERVATION", "ACTION_TARGET", "INSTRUCTION",
        "ANNOTATION_TARGET", "UNKNOWN"};
    return s_setRoles;
}

const std::set<std::string> &nativeRecordTypes() {
    static const std::set<std::string> s_setTypes = {
        "platform_package", "platform_conversion", "platform_annotation",
        "platform_qc", "platform_review", "platform_snapshot"};
    return s_setTypes;
}

const std::set<std::string> &scopes() {
    static const std::set<std::string> s_setScopes = {"RECORD", "RUN", "CHECKPOINT"};
    return s_setScopes;
}

bool containsString(const std::vector<std::string> &vValues, const std::string &strValue) {
    return std::find(vValues.begin(), vValues.end(), strValue) != vValues.end();
}

std::string canonicalOf(const Json &jsValue) { return canonicalJson(jsValue); }

}  // namespace

bool validateLineageSubset(const Json &jsValue, std::string &strError) {
    if (jsValue.is_object()) {
        for (auto iter = jsValue.begin(); iter != jsValue.end(); ++iter) {
            for (const char cChar : iter.key()) {
                const unsigned char uChar = static_cast<unsigned char>(cChar);
                if (uChar < 0x21 || uChar > 0x7e) {
                    strError = "摘要对象的键必须是可打印 ASCII：" + iter.key();
                    return false;
                }
            }
            if (!validateLineageSubset(iter.value(), strError)) {
                return false;
            }
        }
        return true;
    }
    if (jsValue.is_array()) {
        for (const Json &jsElement : jsValue) {
            if (!validateLineageSubset(jsElement, strError)) {
                return false;
            }
        }
        return true;
    }
    if (jsValue.is_number_float()) {
        strError = "摘要对象不接受浮点数";
        return false;
    }
    if (jsValue.is_number_unsigned()) {
        if (jsValue.get<uint64_t>() > static_cast<uint64_t>(kMaxSafeInteger)) {
            strError = "整数超出 JSON 安全范围";
            return false;
        }
        return true;
    }
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value > kMaxSafeInteger || i64Value < -kMaxSafeInteger) {
            strError = "整数超出 JSON 安全范围";
            return false;
        }
        return true;
    }
    if (jsValue.is_string()) {
        if (!isValidUtf8(jsValue.get<std::string>())) {
            strError = "字符串不是合法 UTF-8";
            return false;
        }
    }
    return true;
}

bool validateEntityRef(const Json &jsEntityRef, std::string &strError) {
    if (!jsEntityRef.is_object()) {
        strError = "entity_ref 必须是对象";
        return false;
    }
    const auto iterKind = jsEntityRef.find("kind");
    if (iterKind == jsEntityRef.end() || !iterKind->is_string()) {
        strError = "entity_ref.kind 缺失";
        return false;
    }
    const std::string strKind = iterKind->get<std::string>();
    if (namedKinds().contains(strKind)) {
        if (!requireExactFields(jsEntityRef, {"kind", "id", "digest"}, {"kind", "id"}, "entity_ref",
                                strError)) {
            return false;
        }
        if (!requireString(jsEntityRef, "id", 1, kMaxBusinessIdBytes, strError)) {
            return false;
        }
        if (jsEntityRef.contains("digest")) {
            return requireSha256(jsEntityRef, "digest", strError);
        }
        return true;
    }
    if (strKind == "package") {
        int64_t i64Version = 0;
        return requireExactFields(jsEntityRef, {"kind", "id", "version", "digest"},
                                  {"kind", "id", "version"}, "entity_ref", strError) &&
               requireId32(jsEntityRef, "id", strError) &&
               requireInteger(jsEntityRef, "version", 1, kMaxSafeInteger, i64Version, strError) &&
               (!jsEntityRef.contains("digest") || requireSha256(jsEntityRef, "digest", strError));
    }
    if (strKind == "derived_episode") {
        int64_t i64Version = 0;
        int64_t i64Episode = 0;
        return requireExactFields(jsEntityRef, {"kind", "id", "version", "episode_index", "digest"},
                                  {"kind", "id", "version", "episode_index"}, "entity_ref",
                                  strError) &&
               requireId32(jsEntityRef, "id", strError) &&
               requireInteger(jsEntityRef, "version", 1, kMaxSafeInteger, i64Version, strError) &&
               requireInteger(jsEntityRef, "episode_index", 0, kMaxSafeInteger, i64Episode,
                              strError) &&
               (!jsEntityRef.contains("digest") || requireSha256(jsEntityRef, "digest", strError));
    }
    if (strKind == "annotation" || strKind == "qc") {
        int64_t i64Version = 0;
        int64_t i64Episode = 0;
        return requireExactFields(jsEntityRef, {"kind", "id", "version", "episode_index", "digest"},
                                  {"kind", "id", "version", "episode_index", "digest"},
                                  "entity_ref", strError) &&
               requireId32(jsEntityRef, "id", strError) &&
               requireInteger(jsEntityRef, "version", 1, kMaxSafeInteger, i64Version, strError) &&
               requireInteger(jsEntityRef, "episode_index", 0, kMaxSafeInteger, i64Episode,
                              strError) &&
               requireSha256(jsEntityRef, "digest", strError);
    }
    if (strKind == "checkpoint") {
        int64_t i64Step = 0;
        return requireExactFields(jsEntityRef,
                                  {"kind", "run_id", "attempt_id", "step", "digest"},
                                  {"kind", "run_id", "attempt_id", "step", "digest"}, "entity_ref",
                                  strError) &&
               requireString(jsEntityRef, "run_id", 1, kMaxBusinessIdBytes, strError) &&
               requireString(jsEntityRef, "attempt_id", 1, kMaxBusinessIdBytes, strError) &&
               requireInteger(jsEntityRef, "step", 0, kMaxSafeInteger, i64Step, strError) &&
               requireSha256(jsEntityRef, "digest", strError);
    }
    strError = "未知 entity_ref.kind：" + strKind;
    return false;
}

Json entityIdentity(const Json &jsEntityRef) {
    const std::string strKind = jsEntityRef.value("kind", "");
    Json jsIdentity = {{"kind", strKind}};
    if (strKind == "package") {
        jsIdentity["id"] = jsEntityRef.value("id", "");
        jsIdentity["version"] = jsEntityRef.value("version", uint64_t{0});
        return jsIdentity;
    }
    if (strKind == "derived_episode") {
        jsIdentity["id"] = jsEntityRef.value("id", "");
        jsIdentity["version"] = jsEntityRef.value("version", uint64_t{0});
        jsIdentity["episode_index"] = jsEntityRef.value("episode_index", uint64_t{0});
        return jsIdentity;
    }
    if (strKind == "annotation" || strKind == "qc") {
        jsIdentity["id"] = jsEntityRef.value("id", "");
        jsIdentity["version"] = jsEntityRef.value("version", uint64_t{0});
        jsIdentity["episode_index"] = jsEntityRef.value("episode_index", uint64_t{0});
        jsIdentity["digest"] = jsEntityRef.value("digest", "");
        return jsIdentity;
    }
    if (strKind == "checkpoint") {
        jsIdentity["run_id"] = jsEntityRef.value("run_id", "");
        jsIdentity["attempt_id"] = jsEntityRef.value("attempt_id", "");
        jsIdentity["step"] = jsEntityRef.value("step", uint64_t{0});
        jsIdentity["digest"] = jsEntityRef.value("digest", "");
        return jsIdentity;
    }
    jsIdentity["id"] = jsEntityRef.value("id", "");
    return jsIdentity;
}

std::string nodeId(const std::string &strProjectId, const Json &jsEntityRef) {
    const Json jsIdentity = {{"project_id", strProjectId}, {"identity", entityIdentity(jsEntityRef)}};
    return sha256Hex(canonicalJson(jsIdentity)).substr(0, 32);
}

const std::vector<RelationDef> &relationRegistry() {
    static const std::vector<RelationDef> s_vRelations = {
        {"adapted_to_release", {"checkpoint", "candidate"}, {"release"}, "IN", "OUT", "SOURCE", true,
         {"RECORD"}, {}, 0},
        {"annotated_as", {"derived_episode"}, {"annotation"}, "IN", "OUT", "SOURCE", true,
         {"RECORD"}, {}, 0},
        {"approved_as_candidate", {"checkpoint"}, {"candidate"}, "IN", "OUT", "SOURCE", true,
         {"RECORD"}, {}, 0},
        {"checked_by", {"annotation"}, {"qc"}, "IN", "OUT", "SOURCE", true, {"RECORD"}, {}, 0},
        {"consumed_by_run", {"derived_episode", "annotation"}, {"run"}, "IN", "OUT",
         "RUN_USAGE_ONLY", true, {"RUN"},
         {"OBSERVATION", "ACTION_TARGET", "INSTRUCTION", "ANNOTATION_TARGET", "UNKNOWN"}, 1},
        {"consumed_for_train", {"derived_episode", "annotation"}, {"checkpoint"}, "IN", "OUT",
         "CONFIRMED_TRAIN_USE", true, {"CHECKPOINT"},
         {"OBSERVATION", "ACTION_TARGET", "INSTRUCTION", "ANNOTATION_TARGET", "UNKNOWN"}, 1},
        {"converted_to", {"package"}, {"package"}, "IN", "OUT", "SOURCE", true, {"RECORD"}, {}, 0},
        {"declared_input_of_run", {"snapshot"}, {"run"}, "IN", "OUT", "DECLARED_SOURCE", true,
         {"RECORD"}, {}, 0},
        {"declared_release_source", {"checkpoint", "candidate"}, {"release"}, "IN", "OUT",
         "DECLARED_SOURCE", true, {"RECORD"}, {}, 0},
        {"derived_from", {"derived_episode"}, {"episode"}, "OUT", "IN", "SOURCE", true, {"RECORD"},
         {}, 0},
        {"evaluated_checkpoint", {"checkpoint"}, {"evaluation"}, "IN", "OUT", "EVALUATION_ONLY",
         true, {"RECORD"}, {}, 0},
        {"excluded_from_run", {"derived_episode"}, {"run"}, "IN", "OUT", "EXCLUDED", false,
         {"RUN", "CHECKPOINT"},
         {"OBSERVATION", "ACTION_TARGET", "INSTRUCTION", "ANNOTATION_TARGET", "UNKNOWN"}, 0},
        {"initialized_from", {"run"}, {"checkpoint"}, "OUT", "IN", "SOURCE", true, {"RECORD"}, {},
         0},
        {"loaded_by_service", {"release"}, {"service"}, "IN", "OUT", "CONFIRMED_LOAD", true,
         {"RECORD"}, {}, 0},
        {"materialized_in", {"derived_episode"}, {"package"}, "OUT", "IN", "SOURCE", true,
         {"RECORD"}, {}, 0},
        {"operated_service", {"deployment"}, {"service"}, "IN", "OUT", "SOURCE", true, {"RECORD"},
         {}, 0},
        {"produced_checkpoint", {"run"}, {"checkpoint"}, "IN", "OUT", "SOURCE", true, {"RECORD"},
         {}, 0},
        {"proposed_as_candidate", {"checkpoint"}, {"candidate"}, "IN", "OUT", "SOURCE", true,
         {"RECORD"}, {}, 0},
        {"requires_runtime", {"release"}, {"runtime"}, "OUT", "IN", "ENVIRONMENT", true,
         {"RECORD"}, {}, 0},
        {"resumed_from", {"run"}, {"checkpoint"}, "OUT", "IN", "SOURCE", true, {"RECORD"}, {}, 0},
        {"reviewed_by", {"qc"}, {"review"}, "IN", "OUT", "SOURCE", true, {"RECORD"}, {}, 0},
        {"snapshot_contains", {"snapshot"}, {"derived_episode"}, "OUT", "IN", "SNAPSHOT_ONLY",
         true, {"RECORD"}, {}, 0},
        {"snapshot_uses_evidence", {"snapshot"}, {"annotation", "qc", "review"}, "OUT", "IN",
         "SNAPSHOT_ONLY", true, {"RECORD"}, {"ADMISSION"}, 1},
        {"stored_as", {"episode"}, {"package"}, "IN", "OUT", "SOURCE", true, {"RECORD"}, {}, 0},
        {"targeted_by_deployment", {"release"}, {"deployment"}, "IN", "OUT", "PLANNED_TARGET",
         false, {"RECORD"}, {}, 0},
        {"used_by_episode", {"service"}, {"episode"}, "IN", "OUT", "CONFIRMED_EPISODE_USE", true,
         {"RECORD"}, {}, 0},
        {"used_for_test", {"derived_episode", "annotation"}, {"evaluation"}, "IN", "OUT",
         "EVALUATION_ONLY", true, {"RUN", "CHECKPOINT"},
         {"OBSERVATION", "ACTION_TARGET", "INSTRUCTION", "ANNOTATION_TARGET", "UNKNOWN"}, 1},
        {"used_for_val", {"derived_episode", "annotation"}, {"evaluation"}, "IN", "OUT",
         "EVALUATION_ONLY", true, {"RUN", "CHECKPOINT"},
         {"OBSERVATION", "ACTION_TARGET", "INSTRUCTION", "ANNOTATION_TARGET", "UNKNOWN"}, 1},
    };
    return s_vRelations;
}

const RelationDef *findRelation(const std::string &strType) {
    const auto &vRelations = relationRegistry();
    const auto iter = std::lower_bound(
        vRelations.begin(), vRelations.end(), strType,
        [](const RelationDef &def, const std::string &strValue) { return def.m_strType < strValue; });
    if (iter == vRelations.end() || iter->m_strType != strType) {
        return nullptr;
    }
    return &*iter;
}

const std::vector<std::string> &supportedRecordTypes() {
    static const std::vector<std::string> s_vTypes = {
        "candidate", "checkpoint", "data_usage", "deployment_event", "episode_summary",
        "evaluation", "model_adaptation", "model_release", "platform_annotation",
        "platform_conversion", "platform_package", "platform_qc", "platform_review",
        "platform_snapshot", "runtime_event", "runtime_loaded", "runtime_manifest",
        "training_run"};
    return s_vTypes;
}

bool validateCorrectionChain(const Json &jsCorrection, const std::string &strRecordType,
                             const std::string &strComponent, const Json &jsSubject,
                             const std::optional<Json> &optParentSubject,
                             const std::vector<std::string> &vAncestors, std::string &strError) {
    if (jsCorrection.is_null()) {
        return true;
    }
    if (!jsCorrection.is_object()) {
        strError = "correction 必须是对象或 null";
        return false;
    }
    const std::string strSupersedes = jsCorrection.value("supersedes_record_id", "");
    const std::string strCorrectedBy = jsCorrection.value("corrected_by", "");
    if (strSupersedes.empty() || strCorrectedBy.empty()) {
        strError = "correction 缺少 supersedes_record_id/corrected_by";
        return false;
    }
    // 父链在祖先集合中出现两次即成环（自指由调用方用 record_id 判定）。
    std::set<std::string> setSeen;
    for (const std::string &strAncestor : vAncestors) {
        if (!setSeen.insert(strAncestor).second) {
            strError = "更正链成环";
            return false;
        }
    }
    if (optParentSubject.has_value()) {
        // 同 provider、同 record_type、同业务主体；任一不符视为跨主体伪造。
        if (jsSubject.is_null() ||
            canonicalJson(jsSubject) != canonicalJson(*optParentSubject)) {
            strError = "更正改变了业务主体";
            return false;
        }
    }
    (void)strRecordType;
    (void)strComponent;
    return true;
}

bool validateRelationAssertion(const Json &jsLink, std::string &strError) {
    if (!requireExactFields(jsLink, {"type", "from", "to", "scope", "input_roles"},
                            {"type", "from", "to", "scope", "input_roles"}, "relation", strError)) {
        return false;
    }
    const auto iterType = jsLink.find("type");
    if (!iterType->is_string()) {
        strError = "relation.type 必须是字符串";
        return false;
    }
    const std::string strType = iterType->get<std::string>();
    const RelationDef *pDef = findRelation(strType);
    if (pDef == nullptr) {
        strError = "未注册的关系类型：" + strType;
        return false;
    }
    std::string strFromError;
    if (!validateEntityRef(jsLink["from"], strFromError)) {
        strError = "relation.from 非法：" + strFromError;
        return false;
    }
    std::string strToError;
    if (!validateEntityRef(jsLink["to"], strToError)) {
        strError = "relation.to 非法：" + strToError;
        return false;
    }
    if (!containsString(pDef->m_vFromKinds, jsLink["from"].value("kind", ""))) {
        strError = "relation.from 的 kind 不在注册表允许范围内";
        return false;
    }
    if (!containsString(pDef->m_vToKinds, jsLink["to"].value("kind", ""))) {
        strError = "relation.to 的 kind 不在注册表允许范围内";
        return false;
    }
    const auto iterScope = jsLink.find("scope");
    if (!iterScope->is_string() || !scopes().contains(iterScope->get<std::string>())) {
        strError = "relation.scope 非法";
        return false;
    }
    if (!containsString(pDef->m_vAllowedScopes, iterScope->get<std::string>())) {
        strError = "relation.scope 不被该关系允许";
        return false;
    }
    const auto iterRoles = jsLink.find("input_roles");
    if (!iterRoles->is_array()) {
        strError = "relation.input_roles 必须是数组";
        return false;
    }
    if (iterRoles->size() > 6) {
        strError = "relation.input_roles 超过上限";
        return false;
    }
    std::set<std::string> setSeen;
    for (const Json &jsRole : *iterRoles) {
        if (!jsRole.is_string()) {
            strError = "relation.input_roles 的元素必须是字符串";
            return false;
        }
        const std::string strRole = jsRole.get<std::string>();
        if (!inputRoles().contains(strRole)) {
            strError = "未知 input_role：" + strRole;
            return false;
        }
        if (!setSeen.insert(strRole).second) {
            strError = "relation.input_roles 重复";
            return false;
        }
        if (!containsString(pDef->m_vAllowedRoles, strRole)) {
            strError = "input_role 不被该关系允许：" + strRole;
            return false;
        }
    }
    if (setSeen.size() < pDef->m_nMinRoles) {
        strError = "relation.input_roles 少于该关系的最小角色数";
        return false;
    }
    return true;
}

std::string recordSha256(const Json &jsNativeFact) {
    std::string strError;
    if (!validateLineageSubset(jsNativeFact, strError)) {
        return {};
    }
    const std::string strType = jsNativeFact.value("record_type", "");
    const Json jsRecord = {
        {"record_type", strType},
        {"record_id", jsNativeFact.value("native_id", "")},
        {"producer", {{"component", "platform/" + strType}, {"version", kNativeProducerVersion}}},
        {"occurred_at", nullptr},
        {"event_seq", nullptr},
        {"correction", nullptr},
        {"payload", jsNativeFact},
    };
    return sha256Hex(canonicalJson(jsRecord));
}

std::string evidenceId(const std::string &strProjectId, const std::string &strProducerComponent,
                       const std::string &strRecordId, const std::string &strRecordSha256) {
    const Json jsEvidence = {
        {"project_id", strProjectId},
        {"producer", strProducerComponent},
        {"record_id", strRecordId},
        {"record_sha256", strRecordSha256},
    };
    return sha256Hex(canonicalJson(jsEvidence)).substr(0, 32);
}

std::string relationId(const std::string &strProjectId, const Json &jsFrom, const Json &jsTo,
                       const std::string &strType, const std::string &strScope,
                       const std::string &strRecordSha256) {
    (void)strProjectId;
    const Json jsRelation = {
        {"from", entityIdentity(jsFrom)},
        {"to", entityIdentity(jsTo)},
        {"type", strType},
        {"scope", strScope},
        {"record_sha256", strRecordSha256},
    };
    return sha256Hex(canonicalJson(jsRelation)).substr(0, 32);
}

bool normalizeNativeFact(Json &jsFact, std::string &strError) {
    if (!jsFact.is_object()) {
        strError = "native_fact 必须是对象";
        return false;
    }
    const auto iterLinks = jsFact.find("links");
    const auto iterGaps = jsFact.find("gaps");
    if (iterLinks == jsFact.end() || !iterLinks->is_array() || iterGaps == jsFact.end() ||
        !iterGaps->is_array()) {
        strError = "native_fact 缺少 links/gaps 数组";
        return false;
    }
    if (iterLinks->size() > 10000 || iterGaps->size() > kMaxGapsPerFact) {
        strError = "native_fact 的 links/gaps 超过上限";
        return false;
    }
    Json jsLinks = Json::array();
    for (const Json &jsRawLink : *iterLinks) {
        Json jsLink = jsRawLink;
        const auto iterRoles = jsLink.find("input_roles");
        if (iterRoles == jsLink.end() || !iterRoles->is_array()) {
            strError = "relation.input_roles 必须是数组";
            return false;
        }
        std::vector<std::string> vRoles;
        for (const Json &jsRole : *iterRoles) {
            if (!jsRole.is_string()) {
                strError = "relation.input_roles 的元素必须是字符串";
                return false;
            }
            vRoles.push_back(jsRole.get<std::string>());
        }
        std::sort(vRoles.begin(), vRoles.end(), [](const std::string &strLeft,
                                                   const std::string &strRight) {
            return strLeft < strRight;
        });
        vRoles.erase(std::unique(vRoles.begin(), vRoles.end()), vRoles.end());
        jsLink["input_roles"] = vRoles;
        if (!validateRelationAssertion(jsLink, strError)) {
            return false;
        }
        jsLinks.push_back(std::move(jsLink));
    }
    std::map<std::string, Json> mapUniqueLinks;
    for (const Json &jsLink : jsLinks) {
        mapUniqueLinks[canonicalOf(jsLink)] = jsLink;
    }
    std::vector<Json> vLinks;
    vLinks.reserve(mapUniqueLinks.size());
    for (const auto &pairLink : mapUniqueLinks) {
        vLinks.push_back(pairLink.second);
    }
    std::sort(vLinks.begin(), vLinks.end(), [](const Json &jsLeft, const Json &jsRight) {
        if (jsLeft.value("type", "") != jsRight.value("type", "")) {
            return jsLeft.value("type", "") < jsRight.value("type", "");
        }
        const std::string strLeftFrom = canonicalJson(jsLeft["from"]);
        const std::string strRightFrom = canonicalJson(jsRight["from"]);
        if (strLeftFrom != strRightFrom) {
            return strLeftFrom < strRightFrom;
        }
        const std::string strLeftTo = canonicalJson(jsLeft["to"]);
        const std::string strRightTo = canonicalJson(jsRight["to"]);
        if (strLeftTo != strRightTo) {
            return strLeftTo < strRightTo;
        }
        if (jsLeft.value("scope", "") != jsRight.value("scope", "")) {
            return jsLeft.value("scope", "") < jsRight.value("scope", "");
        }
        return canonicalJson(jsLeft["input_roles"]) < canonicalJson(jsRight["input_roles"]);
    });
    jsFact["links"] = vLinks;

    std::map<std::string, Json> mapUniqueGaps;
    for (const Json &jsRawGap : *iterGaps) {
        if (!requireExactFields(jsRawGap, {"field", "reason"}, {"field", "reason"}, "gap",
                                strError)) {
            return false;
        }
        if (!requireString(jsRawGap, "field", 1, 256, strError) ||
            !requireString(jsRawGap, "reason", 1, 512, strError)) {
            return false;
        }
        mapUniqueGaps[canonicalOf(jsRawGap)] = jsRawGap;
    }
    std::vector<Json> vGaps;
    vGaps.reserve(mapUniqueGaps.size());
    for (const auto &pairGap : mapUniqueGaps) {
        vGaps.push_back(pairGap.second);
    }
    std::sort(vGaps.begin(), vGaps.end(), [](const Json &jsLeft, const Json &jsRight) {
        if (jsLeft.value("field", "") != jsRight.value("field", "")) {
            return jsLeft.value("field", "") < jsRight.value("field", "");
        }
        return jsLeft.value("reason", "") < jsRight.value("reason", "");
    });
    jsFact["gaps"] = vGaps;
    return true;
}

namespace {

bool validateNativeFactShape(const Json &jsFact, std::string &strError) {
    if (!validateLineageSubset(jsFact, strError)) {
        return false;
    }
    if (!requireExactFields(jsFact,
                            {"schema_version", "record_type", "native_id", "subject", "source_ref",
                             "source", "links", "gaps", "native_ref"},
                            {"schema_version", "record_type", "native_id", "subject", "source_ref",
                             "source", "links", "gaps", "native_ref"},
                            "native_fact", strError)) {
        return false;
    }
    int64_t i64SchemaVersion = 0;
    if (!requireInteger(jsFact, "schema_version", 1, 1, i64SchemaVersion, strError)) {
        return false;
    }
    if (!requireString(jsFact, "record_type", 1, 64, strError)) {
        return false;
    }
    const std::string strType = jsFact["record_type"].get<std::string>();
    if (!nativeRecordTypes().contains(strType)) {
        strError = "native_fact 的 record_type 必须是内部适配器类型：" + strType;
        return false;
    }
    if (!requireString(jsFact, "native_id", 1, kMaxBusinessIdBytes, strError)) {
        return false;
    }
    if (!validateEntityRef(jsFact["subject"], strError)) {
        return false;
    }
    if (!validateSourceLocator(jsFact["source"], strError)) {
        return false;
    }
    const auto iterSourceRef = jsFact.find("source_ref");
    const auto iterNativeRef = jsFact.find("native_ref");
    const bool bHasSourceRef = iterSourceRef != jsFact.end() && !iterSourceRef->is_null();
    const bool bHasNativeRef = iterNativeRef != jsFact.end() && !iterNativeRef->is_null();
    if (bHasSourceRef == bHasNativeRef) {
        strError = "source_ref 与 native_ref 必须恰好一个非 null";
        return false;
    }
    if (bHasSourceRef && !validateSourceRef(*iterSourceRef, strError)) {
        return false;
    }
    if (bHasNativeRef && !validateNativeRef(*iterNativeRef, strError)) {
        return false;
    }
    const auto iterLinks = jsFact.find("links");
    const auto iterGaps = jsFact.find("gaps");
    if (!iterLinks->is_array() || iterLinks->size() > 10000) {
        strError = "links 必须是数组且不超过上限";
        return false;
    }
    if (!iterGaps->is_array() || iterGaps->size() > kMaxGapsPerFact) {
        strError = "gaps 必须是数组且不超过上限";
        return false;
    }
    for (const Json &jsLink : *iterLinks) {
        if (!validateRelationAssertion(jsLink, strError)) {
            return false;
        }
    }
    for (const Json &jsGap : *iterGaps) {
        if (!requireExactFields(jsGap, {"field", "reason"}, {"field", "reason"}, "gap", strError) ||
            !requireString(jsGap, "field", 1, 256, strError) ||
            !requireString(jsGap, "reason", 1, 512, strError)) {
            return false;
        }
    }
    const std::string strSubjectKind = jsFact["subject"].value("kind", "");
    std::set<std::string> setAllowedLinks;
    if (strType == "platform_package") {
        if (strSubjectKind != "package") {
            strError = "platform_package 的 subject 必须是 package";
            return false;
        }
        setAllowedLinks = {"stored_as"};
        if (!bHasNativeRef || (*iterNativeRef).value("kind", "") != "PACKAGE_MANIFEST") {
            strError = "platform_package 必须使用 PACKAGE_MANIFEST native_ref";
            return false;
        }
    } else if (strType == "platform_conversion") {
        if (strSubjectKind != "package") {
            strError = "platform_conversion 的 subject 必须是 package";
            return false;
        }
        setAllowedLinks = {"converted_to", "derived_from", "materialized_in"};
        if (!bHasSourceRef) {
            strError = "platform_conversion 必须使用 source_ref";
            return false;
        }
    } else if (strType == "platform_annotation") {
        if (strSubjectKind != "annotation") {
            strError = "platform_annotation 的 subject 必须是 annotation";
            return false;
        }
        setAllowedLinks = {"annotated_as"};
        if (!bHasSourceRef) {
            strError = "platform_annotation 必须使用 source_ref";
            return false;
        }
    } else if (strType == "platform_qc") {
        if (strSubjectKind != "qc") {
            strError = "platform_qc 的 subject 必须是 qc";
            return false;
        }
        setAllowedLinks = {"checked_by"};
        if (!bHasSourceRef) {
            strError = "platform_qc 必须使用 source_ref";
            return false;
        }
    } else if (strType == "platform_review") {
        if (strSubjectKind != "review") {
            strError = "platform_review 的 subject 必须是 review";
            return false;
        }
        setAllowedLinks = {"reviewed_by"};
        if (!bHasNativeRef || (*iterNativeRef).value("kind", "") != "WORKFLOW_HISTORY") {
            strError = "platform_review 必须使用 WORKFLOW_HISTORY native_ref";
            return false;
        }
    } else if (strType == "platform_snapshot") {
        if (strSubjectKind != "snapshot") {
            strError = "platform_snapshot 的 subject 必须是 snapshot";
            return false;
        }
        setAllowedLinks = {"snapshot_contains", "snapshot_uses_evidence"};
        if (!bHasNativeRef || (*iterNativeRef).value("kind", "") != "SNAPSHOT_EXPORT") {
            strError = "platform_snapshot 必须使用 SNAPSHOT_EXPORT native_ref";
            return false;
        }
    }
    if (!setAllowedLinks.empty()) {
        for (const Json &jsLink : *iterLinks) {
            if (!setAllowedLinks.contains(jsLink.value("type", ""))) {
                strError = "record_type 不允许该关系：" + jsLink.value("type", "");
                return false;
            }
        }
    }
    return true;
}

}  // namespace

bool validateNativeFact(const Json &jsFact, std::string &strError) {
    if (!validateNativeFactShape(jsFact, strError)) {
        return false;
    }
    if (jsFact["links"].size() > kMaxLinksPerPart) {
        strError = "单个 native_fact 的 links 不得超过 100 条，应先分片";
        return false;
    }
    Json jsNormalized = jsFact;
    if (!normalizeNativeFact(jsNormalized, strError)) {
        return false;
    }
    if (canonicalJson(jsNormalized) != canonicalJson(jsFact)) {
        strError = "native_fact 的 links/gaps 未按规范顺序排列";
        return false;
    }
    return true;
}

std::vector<Json> shardNativeFact(const Json &jsCanonicalFact, std::string &strError) {
    if (!validateNativeFactShape(jsCanonicalFact, strError)) {
        return {};
    }
    Json jsNormalized = jsCanonicalFact;
    if (!normalizeNativeFact(jsNormalized, strError)) {
        return {};
    }
    if (canonicalJson(jsNormalized) != canonicalJson(jsCanonicalFact)) {
        strError = "native_fact 的 links/gaps 未按规范顺序排列";
        return {};
    }
    const Json jsLinks = jsCanonicalFact["links"];
    if (jsLinks.size() <= kMaxLinksPerPart) {
        return {jsCanonicalFact};
    }
    const std::string strBaseId = jsCanonicalFact["native_id"].get<std::string>();
    if (strBaseId.find("/part/") != std::string::npos) {
        strError = "native_id 已带分片后缀，不能再次分片";
        return {};
    }
    std::vector<Json> vParts;
    const size_t nParts = (jsLinks.size() + kMaxLinksPerPart - 1) / kMaxLinksPerPart;
    for (size_t nPart = 0; nPart < nParts; ++nPart) {
        Json jsPart = jsCanonicalFact;
        Json jsPartLinks = Json::array();
        const size_t nBegin = nPart * kMaxLinksPerPart;
        const size_t nEnd = std::min(nBegin + kMaxLinksPerPart, jsLinks.size());
        for (size_t nIndex = nBegin; nIndex < nEnd; ++nIndex) {
            jsPartLinks.push_back(jsLinks[nIndex]);
        }
        jsPart["links"] = std::move(jsPartLinks);
        std::string strSuffix = std::to_string(nPart + 1);
        while (strSuffix.size() < 6) {
            strSuffix.insert(strSuffix.begin(), '0');
        }
        jsPart["native_id"] = strBaseId + "/part/" + strSuffix;
        std::string strPartError;
        if (!validateNativeFact(jsPart, strPartError)) {
            strError = "分片 " + strSuffix + " 非法：" + strPartError;
            return {};
        }
        vParts.push_back(std::move(jsPart));
    }
    return vParts;
}

}  // namespace sp::engine::lineage
