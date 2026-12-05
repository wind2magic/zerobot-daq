/**
 * @file response.cpp
 * @brief Response 的响应头存取与 JSON 响应构造。
 *
 * 约束：
 *   - 头名比较区分大小写，按插入顺序线性查找；同名头就地覆盖，不出现重复条目。
 *   - JSON 正文以紧凑格式序列化，非法 UTF-8 替换为替换字符后照常输出，不抛异常。
 */

#include "http/response.h"

#include "common/error.h"
#include "common/range.h"

namespace sp {

void Response::setHeader(const std::string &strName, const std::string &strValue) {
    // 同名头就地覆盖：保留首次插入的位置，避免响应里出现两个同名头。
    for (auto &[strKey, strExisting] : m_vHeaders) {
        if (strKey == strName) {
            strExisting = strValue;
            return;
        }
    }
    m_vHeaders.emplace_back(strName, strValue);
}

std::string Response::headerOr(const std::string &strName, const std::string &strFallback) const {
    // 线性扫描与 setHeader 同序：先命中的就是最后一次覆盖写入的值。
    for (const auto &[strKey, strValue] : m_vHeaders) {
        if (strKey == strName) {
            return strValue;
        }
    }
    return strFallback;
}

// 构造 JSON 响应并固定 Content-Type。
//
// - 正文按紧凑格式输出，不缩进；ensure_ascii 关闭，中文原样落盘为 UTF-8。
// - 序列化用 replace 错误处理：字段里混入非法 UTF-8 时替换字符，不让整条响应失败。
Response Response::json(int nStatus, const nlohmann::json &jsBody) {
    Response resResponse;
    resResponse.m_nStatus = nStatus;
    resResponse.m_strBody = jsBody.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    resResponse.setHeader("Content-Type", "application/json; charset=utf-8");
    return resResponse;
}

}  // namespace sp