/**
 * @file jsonutil.cpp
 * @brief 严格 JSON 解析、紧凑/规范序列化与字段校验工具。
 *
 * 约束：
 *   - 解析一律严格：重复键、非法 UTF-8、尾部多余内容都判 400 invalid_request。
 *   - 摘要与幂等指纹只对规范形式取 SHA-256，字段顺序不影响结果。
 *   - 字段校验不接受未知字段静默通过；类型不符与缺失必填同样报 400。
 */

#include "common/jsonutil.h"

#include <istream>
#include <iterator>
#include <set>
#include <stdexcept>

#include "common/crypto.h"
#include "common/error.h"
#include "common/pathcheck.h"

namespace sp {
namespace {

// nlohmann 解析回调：按层级记录对象键，重复键即刻抛错。
//
// - 对象开始/结束维护一个栈，键只与本层集合比较，不同层的同名键互不影响。
// - 用 set 记录而非 vector：单个大对象的键很多时保持 O(log n)。
auto duplicateKeyGuard(std::vector<std::set<std::string>> &vObjectKeys) {
    return [&vObjectKeys](int /*depth*/, Json::parse_event_t eEvent, Json &jsParsed) {
        switch (eEvent) {
            case Json::parse_event_t::object_start:
                vObjectKeys.emplace_back();
                break;
            case Json::parse_event_t::object_end:
                if (!vObjectKeys.empty()) {
                    vObjectKeys.pop_back();
                }
                break;
            case Json::parse_event_t::key:
                if (!vObjectKeys.empty()) {
                    const std::string strName = jsParsed.get<std::string>();
                    if (!vObjectKeys.back().insert(strName).second) {
                        throw err::invalidRequest("JSON 对象包含重复键: " + strName);
                    }
                }
                break;
            default:
                break;
        }
        return true;
    };
}

// allow_exceptions=false 时解析失败不抛，而是返回 discarded 值，这里统一转成 400。
void requireNotDiscarded(const Json &jsValue, const std::string &strWhat) {
    if (jsValue.is_discarded()) {
        throw err::invalidRequest(strWhat + " 不是合法 JSON");
    }
}

}  // namespace

// 解析内存中的请求体：先验 UTF-8，再按严格规则解析。
//
// - UTF-8 预检在解析前完成，避免把编码错误报成 JSON 语法错误，便于客户端定位。
// - 重复键由回调拒绝：nlohmann 默认保留最后一个，会让两个客户端看到不同语义。
Json parseJsonStrict(std::string_view vBody, const std::string &strWhat) {
    if (!isValidUtf8(vBody)) {
        throw err::invalidRequest(strWhat + " 不是合法 UTF-8");
    }
    std::vector<std::set<std::string>> vObjectKeys;
    Json jsValue = Json::parse(vBody.begin(), vBody.end(), duplicateKeyGuard(vObjectKeys),
                               /*allow_exceptions=*/false);
    requireNotDiscarded(jsValue, strWhat);
    return jsValue;
}

// 从流解析：用于已溢写到临时文件的大请求体，规则与内存版相同。
//
// - 不复制整包正文；流读完后立即解析。
// - 不做事前 UTF-8 校验，编码错误在字段取值时由 validateText 拒绝。
Json parseJsonStrictStream(std::istream &inStream, const std::string &strWhat) {
    std::vector<std::set<std::string>> vObjectKeys;
    Json jsValue = Json::parse(std::istreambuf_iterator<char>(inStream),
                               std::istreambuf_iterator<char>(),
                               duplicateKeyGuard(vObjectKeys),
                               /*allow_exceptions=*/false);
    requireNotDiscarded(jsValue, strWhat);
    return jsValue;
}

// 紧凑输出，用于响应体：不缩进，非法 UTF-8 替换后照常输出。
std::string dumpJson(const Json &jsValue) {
    return jsValue.dump(-1, ' ', false, Json::error_handler_t::replace);
}

// 规范形式：对象键升序、无空白，用于摘要与幂等指纹。
//
// - 依赖默认 Json 类型按 std::map 存对象，键天然升序，序列化即可复现。
// - 用 strict 错误处理：正文含非法 UTF-8 时抛异常，不能把替换字符算进摘要。
std::string canonicalJson(const Json &jsValue) {
    return jsValue.dump(-1, ' ', false, Json::error_handler_t::strict);
}

// 规范形式的 SHA-256，即 manifest_digest：同一逻辑对象跨进程得到同一摘要。
std::string jsonDigest(const Json &jsValue) { return sha256Hex(canonicalJson(jsValue)); }

// 校验对象字段集合：未知字段与缺失必填字段都报 400。
//
// - 用白名单而非黑名单：新增字段必须先登记到 vAllowed，否则被当作未知字段拒绝。
// - 只检查当前层的键，嵌套对象由调用方逐层再调用。
void checkFields(const Json &jsObject, const std::vector<std::string> &vAllowed,
                 const std::vector<std::string> &vRequired, const std::string &strWhat) {
    if (!jsObject.is_object()) {
        throw err::invalidRequest(strWhat + " 必须是 JSON 对象");
    }
    const std::set<std::string> setAllowed(vAllowed.begin(), vAllowed.end());
    for (auto iterField = jsObject.begin(); iterField != jsObject.end(); ++iterField) {
        if (!setAllowed.contains(iterField.key())) {
            throw err::invalidRequest(strWhat + " 包含未知字段: " + iterField.key());
        }
    }
    for (const std::string &strKey : vRequired) {
        if (!jsObject.contains(strKey)) {
            throw err::invalidRequest(strWhat + " 缺少必填字段: " + strKey);
        }
    }
}

// 取必填字符串字段，并按 UTF-8 字节数校验上限。
//
// - 缺失、类型不符、超限、非法 UTF-8 都抛 400，不做类型转换。
// - 上限是字节数而非字符数，中文按其 UTF-8 长度计入。
std::string requireString(const Json &jsObject, const std::string &strKey, size_t nMaxBytes,
                          const std::string &strWhat) {
    const auto iterField = jsObject.find(strKey);
    if (iterField == jsObject.end()) {
        throw err::invalidRequest(strWhat + " 缺少字段: " + strKey);
    }
    if (!iterField->is_string()) {
        throw err::invalidRequest(strWhat + " 的字段必须是字符串: " + strKey);
    }
    const std::string strValue = iterField->get<std::string>();
    validateText(strValue, nMaxBytes, strWhat + "." + strKey);
    return strValue;
}

// 取可选字符串：缺失返回 nullopt；存在但类型不符仍报 400。
std::optional<std::string> optionalString(const Json &jsObject, const std::string &strKey,
                                          size_t nMaxBytes, const std::string &strWhat) {
    const auto iterField = jsObject.find(strKey);
    if (iterField == jsObject.end()) {
        return std::nullopt;
    }
    if (!iterField->is_string()) {
        throw err::invalidRequest(strWhat + " 的字段必须是字符串: " + strKey);
    }
    const std::string strValue = iterField->get<std::string>();
    validateText(strValue, nMaxBytes, strWhat + "." + strKey);
    return strValue;
}

// 取可空字符串：缺失与显式 null 都返回 nullopt，两者语义相同。
std::optional<std::string> nullableString(const Json &jsObject, const std::string &strKey,
                                          size_t nMaxBytes, const std::string &strWhat) {
    const auto iterField = jsObject.find(strKey);
    if (iterField == jsObject.end() || iterField->is_null()) {
        return std::nullopt;
    }
    if (!iterField->is_string()) {
        throw err::invalidRequest(strWhat + " 的字段必须是字符串或 null: " + strKey);
    }
    const std::string strValue = iterField->get<std::string>();
    validateText(strValue, nMaxBytes, strWhat + "." + strKey);
    return strValue;
}

// 取必填子对象，按值返回，调用方无须关心入参的生命周期。
Json requireObject(const Json &jsObject, const std::string &strKey, const std::string &strWhat) {
    const auto iterField = jsObject.find(strKey);
    if (iterField == jsObject.end()) {
        throw err::invalidRequest(strWhat + " 缺少字段: " + strKey);
    }
    if (!iterField->is_object()) {
        throw err::invalidRequest(strWhat + " 的字段必须是对象: " + strKey);
    }
    return *iterField;
}

// 取必填非负整数：接受无符号与非负有符号表示。
//
// - 负数与浮点一律 400；浮点不隐式截断，避免 1.5 被当成 1。
// - uint64 上限由 JSON 数值表示决定，调用方仍应校验业务范围。
uint64_t requireUint64(const Json &jsObject, const std::string &strKey, const std::string &strWhat) {
    const auto iterField = jsObject.find(strKey);
    if (iterField == jsObject.end()) {
        throw err::invalidRequest(strWhat + " 缺少字段: " + strKey);
    }
    if (iterField->is_number_unsigned()) {
        return iterField->get<uint64_t>();
    }
    if (iterField->is_number_integer()) {
        const int64_t i64SignedValue = iterField->get<int64_t>();
        if (i64SignedValue < 0) {
            throw err::invalidRequest(strWhat + " 的字段必须是非负整数: " + strKey);
        }
        return static_cast<uint64_t>(i64SignedValue);
    }
    throw err::invalidRequest(strWhat + " 的字段必须是非负整数: " + strKey);
}

}  // namespace sp