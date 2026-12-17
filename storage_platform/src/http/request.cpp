/**
 * @file request.cpp
 * @brief HTTP/1.x 请求行、请求头与查询串的解析与字段访问。
 *
 * 约束：
 *   - 只解析到头部结束；请求体由 server 侧按 m_u64ContentLength 读取。
 *   - 请求头值在 trim 前逐字节检查，裸 CR/LF/NUL 与其他 CTL/DEL 一律判为 400。
 *   - 路径先拒绝编码分隔符再解码，%2F 与 %5C 不会出现在任何路径段里。
 *   - 查询串保留原始编码，只在 queryParams() 中按参数语义解码一次。
 */

#include "http/request.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <set>

#include "common/error.h"
#include "common/textutil.h"

namespace sp {
namespace {

constexpr size_t kMaxHeaderCount = 128;
constexpr size_t kMaxHeaderValueLength = 8192;

// 转成小写副本，供请求头名与 Connection 取值比较使用。
std::string toLower(std::string_view vText) {
    std::string strOut(vText);
    std::transform(strOut.begin(), strOut.end(), strOut.begin(),
                   [](unsigned char byChar) { return static_cast<char>(std::tolower(byChar)); });
    return strOut;
}

// 去掉首尾空格与制表符，只处理这两种字节。
std::string trim(std::string_view vText) {
    size_t nBegin = 0;
    size_t nEnd = vText.size();
    while (nBegin < nEnd && (vText[nBegin] == ' ' || vText[nBegin] == '\t')) {
        ++nBegin;
    }
    while (nEnd > nBegin && (vText[nEnd - 1] == ' ' || vText[nEnd - 1] == '\t')) {
        --nEnd;
    }
    return std::string(vText.substr(nBegin, nEnd - nBegin));
}

// 判断字符是否为 RFC 9110 的 tchar，用于方法名与请求头名。
bool isTokenChar(char cChar) {
    const unsigned char byChar = static_cast<unsigned char>(cChar);
    if (std::isalnum(byChar) != 0) {
        return true;
    }
    static const std::string extra = "!#$%&'*+-.^_`|~";
    return extra.find(cChar) != std::string::npos;
}

// 判断字节是否允许出现在请求头值里（RFC 9110 §5.5 field-value）。
//
// - 允许 SP、HTAB 与可见字节（含 obs-text 0x80-0xFF）。
// - CTL（0x00-0x08、0x0A-0x1F）与 DEL（0x7F）一律拒绝：裸 CR/LF/NUL 进下游日志或
//   响应会撕裂报文，属纵深防御。
bool isValidHeaderValueByte(unsigned char byByte) {
    if (byByte == '\t' || byByte == ' ') {
        return true;
    }
    if (byByte < 0x20 || byByte == 0x7F) {
        return false;
    }
    return true;
}

}  // namespace

const std::string *HttpRequest::findHeader(std::string_view vName) const {
    const std::string strLowered = toLower(vName);
    for (const auto &[strKey, strValue] : m_vHeaders) {
        if (strKey == strLowered) {
            return &strValue;
        }
    }
    return nullptr;
}

std::string HttpRequest::headerOr(std::string_view vName, const std::string &strFallback) const {
    const std::string *pValue = findHeader(vName);
    return pValue != nullptr ? *pValue : strFallback;
}

bool HttpRequest::hasHeader(std::string_view vName) const {
    return findHeader(vName) != nullptr;
}

int HttpRequest::headerCount(std::string_view vName) const {
    const std::string strLowered = toLower(vName);
    int nCount = 0;
    for (const auto &[strKey, strValue] : m_vHeaders) {
        if (strKey == strLowered) ++nCount;
    }
    return nCount;
}

std::optional<std::string> HttpRequest::joinedHeader(std::string_view vName) const {
    const std::string strLowered = toLower(vName);
    std::string strJoined;
    bool bFound = false;
    for (const auto &[strKey, strValue] : m_vHeaders) {
        if (strKey != strLowered) {
            continue;
        }
        if (bFound) {
            strJoined += ", ";
        }
        strJoined += strValue;
        bFound = true;
    }
    if (!bFound) {
        return std::nullopt;
    }
    return strJoined;
}

// 按百分号转义解码，遇到非法转义即返回 false。
//
// - bPlusAsSpace 为 true 时用于查询串，'+' 解码成空格。
// - 解码结果逐个字节追加，不做字符集转换。
bool percentDecode(std::string_view vText, bool bPlusAsSpace, std::string &strOut) {
    strOut.clear();
    strOut.reserve(vText.size());
    for (size_t nIndex = 0; nIndex < vText.size(); ++nIndex) {
        const char cChar = vText[nIndex];
        if (cChar == '%') {
            if (nIndex + 2 >= vText.size()) {
                return false;
            }
            auto fnHexValue = [](char cDigit) -> int {
                if (cDigit >= '0' && cDigit <= '9') return cDigit - '0';
                if (cDigit >= 'a' && cDigit <= 'f') return cDigit - 'a' + 10;
                if (cDigit >= 'A' && cDigit <= 'F') return cDigit - 'A' + 10;
                return -1;
            };
            const int nHigh = fnHexValue(vText[nIndex + 1]);
            const int nLow = fnHexValue(vText[nIndex + 2]);
            if (nHigh < 0 || nLow < 0) {
                return false;
            }
            strOut.push_back(static_cast<char>((nHigh << 4) | nLow));
            nIndex += 2;
            continue;
        }
        if (cChar == '+' && bPlusAsSpace) {
            strOut.push_back(' ');
            continue;
        }
        strOut.push_back(cChar);
    }
    return true;
}

// 解码 API 路径并拒绝会改变路径结构的输入。
//
// - 动态段由浏览器/SDK 做 URI 编码，解码后相机名可以含空格与 Unicode。
// - %2F 与 %5C 在解码前拒绝，解码后不会出现新的路径层级或点段。
// - 控制字符、反斜杠、'?'、'#'、空段、"." 与 ".." 全部拒绝。
// - 单斜杠的尾斜杠被去掉，因此 `/camera/cam/` 与 `/camera/cam` 是同一路径。
bool decodeApiPath(std::string_view vRawPath, std::string &strOut) {
    if (vRawPath.find('%') != std::string_view::npos) {
        // 编码斜杠若落在段尾，解码后变成尾斜杠并被规范化删除，
        // `/camera/cam%2F` 与 `/camera/cam` 就会共用同一身份。
        // 改变路由段结构的分隔符必须在解码前拒绝，不能只靠 `//` 检查。
        for (size_t nIndex = 0; nIndex + 2 < vRawPath.size(); ++nIndex) {
            if (vRawPath[nIndex] != '%') {
                continue;
            }
            const char cHigh = static_cast<char>(std::tolower(
                static_cast<unsigned char>(vRawPath[nIndex + 1])));
            const char cLow = static_cast<char>(std::tolower(
                static_cast<unsigned char>(vRawPath[nIndex + 2])));
            if ((cHigh == '2' && cLow == 'f') || (cHigh == '5' && cLow == 'c')) {
                return false;
            }
        }
        if (!percentDecode(vRawPath, false, strOut)) {
            return false;
        }
    } else {
        strOut.assign(vRawPath);
    }
    if (strOut.empty() || strOut.front() != '/') {
        return false;
    }
    for (char cChar : strOut) {
        const unsigned char byChar = static_cast<unsigned char>(cChar);
        if (byChar < 0x20 || byChar == 0x7F || cChar == '\\' || cChar == '?' ||
            cChar == '#') {
            return false;
        }
    }
    std::string strUtf8Error;
    if (!validUtf8(strOut, strUtf8Error)) {
        return false;
    }
    if (strOut.find("//") != std::string::npos) {
        return false;
    }
    size_t nStart = 0;
    while (nStart < strOut.size()) {
        if (strOut[nStart] == '/') {
            ++nStart;
            continue;
        }
        const size_t nEnd = strOut.find('/', nStart);
        const std::string strSegment = strOut.substr(
            nStart, nEnd == std::string::npos ? std::string::npos : nEnd - nStart);
        if (strSegment == "." || strSegment == "..") {
            return false;
        }
        if (nEnd == std::string::npos) {
            break;
        }
        nStart = nEnd + 1;
    }
    if (strOut.size() > 1 && strOut.back() == '/') {
        strOut.pop_back();
    }
    return true;
}

// 判断文本中是否含编码路径分隔符（%2F、%5C），大小写不敏感。
bool containsEncodedSeparator(std::string_view vTarget) {
    for (size_t nIndex = 0; nIndex + 2 < vTarget.size(); ++nIndex) {
        if (vTarget[nIndex] != '%') {
            continue;
        }
        const char cHigh = static_cast<char>(std::tolower(
            static_cast<unsigned char>(vTarget[nIndex + 1])));
        const char cLow = static_cast<char>(std::tolower(
            static_cast<unsigned char>(vTarget[nIndex + 2])));
        if ((cHigh == '2' && cLow == 'f') || (cHigh == '5' && cLow == 'c')) {
            return true;
        }
    }
    return false;
}

// 解析请求行与请求头，返回消费字节数与失败类别。
//
// - m_bComplete 为 true 时 m_nConsumed 指向头部之后的第一个字节（含空行）。
// - 版本只接受 HTTP/1.1 与 HTTP/1.0，其余返回 505；超长 target 返回 414。
// - 失败一律置 m_bBadRequest，由调用方映射为 400，不在解析层写响应。
ParseOutcome parseRequestHead(std::string_view vBuffer, HttpRequest &pRequest) {
    ParseOutcome resOutcome;
    const size_t nHeadEnd = vBuffer.find("\r\n\r\n");
    if (nHeadEnd == std::string_view::npos) {
        resOutcome.m_strError = "请求头未结束";
        return resOutcome;
    }
    resOutcome.m_nConsumed = nHeadEnd + 4;
    const std::string_view vHead = vBuffer.substr(0, nHeadEnd);

    size_t nLineEnd = vHead.find("\r\n");
    if (nLineEnd == std::string_view::npos) {
        nLineEnd = vHead.size();
    }
    const std::string_view vRequestLine = vHead.substr(0, nLineEnd);
    const size_t nFirstSpace = vRequestLine.find(' ');
    const size_t nSecondSpace =
        nFirstSpace == std::string_view::npos ? std::string_view::npos
                                              : vRequestLine.find(' ', nFirstSpace + 1);
    if (nFirstSpace == std::string_view::npos || nSecondSpace == std::string_view::npos) {
        resOutcome.m_bBadRequest = true;
        resOutcome.m_strError = "请求行格式错误";
        return resOutcome;
    }
    pRequest.m_strMethod = std::string(vRequestLine.substr(0, nFirstSpace));
    pRequest.m_strTarget =
        std::string(vRequestLine.substr(nFirstSpace + 1, nSecondSpace - nFirstSpace - 1));
    pRequest.m_strVersion = std::string(vRequestLine.substr(nSecondSpace + 1));
    if (pRequest.m_strMethod.empty() || pRequest.m_strTarget.empty()) {
        resOutcome.m_bBadRequest = true;
        resOutcome.m_strError = "请求行缺少方法或目标";
        return resOutcome;
    }
    if (pRequest.m_strVersion != "HTTP/1.1" && pRequest.m_strVersion != "HTTP/1.0") {
        resOutcome.m_bBadRequest = true;
        resOutcome.m_nStatus = 505;
        resOutcome.m_strError = "不支持的 HTTP 版本";
        return resOutcome;
    }
    for (char cChar : pRequest.m_strMethod) {
        if (!isTokenChar(cChar)) {
            resOutcome.m_bBadRequest = true;
            resOutcome.m_strError = "方法包含非法字符";
            return resOutcome;
        }
    }
    if (pRequest.m_strTarget.size() > 4096) {
        resOutcome.m_bBadRequest = true;
        resOutcome.m_nStatus = 414;
        resOutcome.m_strError = "request-target 过长";
        return resOutcome;
    }

    // 拆分 path 与 query：先按原始第一个 '?' 切开，只对 path 做路径安全检查。
    //
    // - query 里的 %2F/%5C 是参数数据，不是路径层级；列表游标本身就形如
    //   `package_id/episode_index`，常规 URL 编码后含 %2F。
    // - 原始编码保留到 queryParams() 再按参数语义解码一次；在 query 上做路径级
    //   拒绝会让 requests/URLSearchParams 发出的翻页请求无法解析。
    const std::string_view vTarget(pRequest.m_strTarget);
    const size_t nQuestion = vTarget.find('?');
    const std::string_view vRawPath = nQuestion == std::string_view::npos
                                          ? vTarget
                                          : vTarget.substr(0, nQuestion);
    pRequest.m_strQuery = nQuestion == std::string_view::npos
                              ? std::string()
                              : std::string(vTarget.substr(nQuestion + 1));
    // 路径同样不得携带会改变路由段结构的编码分隔符：若 %2F 被当作分隔符解码，
    // 不同代理与路由器会对同一请求得出不同的规范化结果。
    if (containsEncodedSeparator(vRawPath)) {
        resOutcome.m_bBadRequest = true;
        resOutcome.m_strError = "路径包含编码路径分隔符";
        return resOutcome;
    }
    if (!decodeApiPath(vRawPath, pRequest.m_strPath)) {
        resOutcome.m_bBadRequest = true;
        resOutcome.m_strError = "路径无法解码或包含非法字符";
        return resOutcome;
    }

    size_t nPosition = nLineEnd == vHead.size() ? vHead.size() : nLineEnd + 2;
    size_t nHeaderCount = 0;
    while (nPosition < vHead.size()) {
        size_t nNext = vHead.find("\r\n", nPosition);
        if (nNext == std::string_view::npos) {
            nNext = vHead.size();
        }
        const std::string_view vLine = vHead.substr(nPosition, nNext - nPosition);
        nPosition = nNext + 2;
        if (vLine.empty()) {
            continue;
        }
        if (vLine.front() == ' ' || vLine.front() == '\t') {
            resOutcome.m_bBadRequest = true;
            resOutcome.m_strError = "不支持折行的请求头";
            return resOutcome;
        }
        const size_t nColon = vLine.find(':');
        if (nColon == std::string_view::npos || nColon == 0) {
            resOutcome.m_bBadRequest = true;
            resOutcome.m_strError = "请求头缺少冒号";
            return resOutcome;
        }
        const std::string strName = toLower(vLine.substr(0, nColon));
        for (char cChar : strName) {
            if (!isTokenChar(cChar)) {
                resOutcome.m_bBadRequest = true;
                resOutcome.m_strError = "请求头名称包含非法字符";
                return resOutcome;
            }
        }
        // 头值在 trim 前逐字节检查：合法 CRLF 已在行拆分时消费，此处残留的裸 CR/LF、
        // NUL 及其他 CTL/DEL 一律 400 invalid_request（保留 SP/HTAB/可见字节）。
        const std::string_view vRawValue = vLine.substr(nColon + 1);
        for (char cChar : vRawValue) {
            if (!isValidHeaderValueByte(static_cast<unsigned char>(cChar))) {
                resOutcome.m_bBadRequest = true;
                resOutcome.m_strError = "请求头值包含控制字符";
                return resOutcome;
            }
        }
        const std::string strValue = trim(vRawValue);
        if (strValue.size() > kMaxHeaderValueLength) {
            resOutcome.m_bBadRequest = true;
            resOutcome.m_strError = "请求头值过长";
            return resOutcome;
        }
        if (++nHeaderCount > kMaxHeaderCount) {
            resOutcome.m_bBadRequest = true;
            resOutcome.m_strError = "请求头数量过多";
            return resOutcome;
        }
        pRequest.m_vHeaders.emplace_back(strName, strValue);
    }

    // 传输编码与长度：只支持带 Content-Length 的请求体。
    if (pRequest.hasHeader("transfer-encoding")) {
        resOutcome.m_bBadRequest = true;
        resOutcome.m_strError = "不支持 Transfer-Encoding";
        return resOutcome;
    }
    if (const std::string *pLength = pRequest.findHeader("content-length")) {
        // 重复 Content-Length 若值不一致会造成请求解析歧义（如经反向代理改写），拒绝。
        for (const auto &header : pRequest.m_vHeaders) {
            if (header.first == "content-length" && header.second != *pLength) {
                resOutcome.m_bBadRequest = true;
                resOutcome.m_strError = "Content-Length 头重复且值冲突";
                return resOutcome;
            }
        }
        if (!pLength->empty()) {
            uint64_t u64Value = 0;
            const auto resParse =
                std::from_chars(pLength->data(), pLength->data() + pLength->size(), u64Value);
            if (resParse.ec != std::errc() || resParse.ptr != pLength->data() + pLength->size()) {
                resOutcome.m_bBadRequest = true;
                resOutcome.m_strError = "Content-Length 不是合法整数";
                return resOutcome;
            }
            pRequest.m_u64ContentLength = u64Value;
            pRequest.m_bHasBody = u64Value > 0;
        }
    }

    const std::string *pConnection = pRequest.findHeader("connection");
    if (pConnection != nullptr) {
        const std::string strLowered = toLower(*pConnection);
        if (strLowered.find("close") != std::string::npos) {
            pRequest.m_bKeepAlive = false;
        } else if (strLowered.find("keep-alive") != std::string::npos) {
            pRequest.m_bKeepAlive = true;
        }
    }
    if (pRequest.m_strVersion == "HTTP/1.0" && pConnection == nullptr) {
        pRequest.m_bKeepAlive = false;
    }
    resOutcome.m_bComplete = true;
    return resOutcome;
}

// 解析查询串为 (名称, 值) 多重映射，编码非法即抛 invalidRequest。
//
// - 键与值各解码一次，'+' 视为空格；空段跳过。
// - 同名参数全部保留，取值语义由调用方决定。
std::multimap<std::string, std::string> HttpRequest::queryParams() const {
    std::multimap<std::string, std::string> mapParams;
    if (m_strQuery.empty()) {
        return mapParams;
    }
    size_t nStart = 0;
    while (nStart <= m_strQuery.size()) {
        const size_t nEnd = m_strQuery.find('&', nStart);
        const std::string_view vPair =
            std::string_view(m_strQuery).substr(nStart, nEnd == std::string::npos
                                                            ? std::string::npos
                                                            : nEnd - nStart);
        if (!vPair.empty()) {
            const size_t nEquals = vPair.find('=');
            const std::string_view vRawKey =
                nEquals == std::string_view::npos ? vPair : vPair.substr(0, nEquals);
            const std::string_view vRawValue =
                nEquals == std::string_view::npos ? std::string_view() : vPair.substr(nEquals + 1);
            std::string strKey;
            std::string strValue;
            if (!percentDecode(vRawKey, true, strKey) || !percentDecode(vRawValue, true, strValue)) {
                throw err::invalidRequest("查询参数解码失败");
            }
            mapParams.emplace(strKey, strValue);
        }
        if (nEnd == std::string::npos) {
            break;
        }
        nStart = nEnd + 1;
    }
    return mapParams;
}

std::optional<std::string> HttpRequest::queryValue(const std::string &strName) const {
    const auto mapParams = queryParams();
    const auto iterParam = mapParams.find(strName);
    if (iterParam == mapParams.end()) {
        return std::nullopt;
    }
    return iterParam->second;
}

namespace {

// 沿 ';' 切分 Cookie 头，把每个 (名称, 是否有值, 值) 交给回调。
//
// - cookieValue 与 cookieCount 必须共用这一套切分；口径不一致时"统计到两次"与
//   "取到第一个"会指向不同的 Cookie，§3.4 的重复拒绝就形同虚设。
// - 带引号的值去掉首尾双引号；回调返回 false 即提前结束遍历。
template <typename FnPair>
void forEachCookiePair(const std::string &strHeader, FnPair fnPair) {
    size_t nStart = 0;
    while (nStart <= strHeader.size()) {
        const size_t nEnd = strHeader.find(';', nStart);
        std::string strPair = strHeader.substr(
            nStart, nEnd == std::string::npos ? std::string::npos : nEnd - nStart);
        strPair = trim(strPair);
        const size_t nEquals = strPair.find('=');
        if (nEquals == std::string::npos) {
            if (!strPair.empty() && !fnPair(strPair, false, std::string())) {
                return;
            }
        } else {
            const std::string strKey = trim(strPair.substr(0, nEquals));
            std::string strValue = trim(strPair.substr(nEquals + 1));
            if (strValue.size() >= 2 && strValue.front() == '"' && strValue.back() == '"') {
                strValue = strValue.substr(1, strValue.size() - 2);
            }
            if (!fnPair(strKey, true, strValue)) {
                return;
            }
        }
        if (nEnd == std::string::npos) {
            break;
        }
        nStart = nEnd + 1;
    }
}

}  // namespace

// 取指定 Cookie 的第一个值；不存在返回 nullopt。
std::optional<std::string> HttpRequest::cookieValue(const std::string &strName) const {
    const std::string *pCookie = findHeader("cookie");
    if (pCookie == nullptr) {
        return std::nullopt;
    }
    std::optional<std::string> optValue;
    forEachCookiePair(*pCookie, [&](const std::string &strKey, bool bHasValue,
                                    const std::string &strValue) {
        if (!bHasValue || strKey != strName) {
            return true;
        }
        optValue = strValue;
        return false;  // 只取第一个匹配；重复由调用方按 cookieCount 拒绝。
    });
    return optValue;
}

// 统计同名 Cookie 出现次数，调用方据此拒绝重复提交。
int HttpRequest::cookieCount(const std::string &strName) const {
    const std::string *pCookie = findHeader("cookie");
    if (pCookie == nullptr) {
        return 0;
    }
    int nCount = 0;
    forEachCookiePair(*pCookie, [&](const std::string &strKey, bool bHasValue,
                                    const std::string &strValue) {
        (void)bHasValue;
        (void)strValue;
        if (strKey == strName) {
            ++nCount;
        }
        return true;
    });
    return nCount;
}

}  // namespace sp
