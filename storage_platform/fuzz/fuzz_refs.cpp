#include "fuzz_harness.h"

// 独立参考实现 + 与目标无关的公共工具。
//
// “独立”指不调用被测函数、也不复制其控制流：只按头文件/设计文档写死的契约重新实现
// 一遍。目标函数把生产实现与这里的结论做双向比较（接受 ⇔ 接受），这样生产实现里
// 少一条校验、多一条放行都会被立刻抓到。

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace sp::fuzz {
namespace {

bool IsHexDigit(char cChar) {
    return (cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f') ||
           (cChar >= 'A' && cChar <= 'F');
}

std::string_view TrimSpTab(std::string_view vText) {
    size_t nBegin = 0;
    size_t nEnd = vText.size();
    while (nBegin < nEnd && (vText[nBegin] == ' ' || vText[nBegin] == '\t')) {
        ++nBegin;
    }
    while (nEnd > nBegin && (vText[nEnd - 1] == ' ' || vText[nEnd - 1] == '\t')) {
        --nEnd;
    }
    return vText.substr(nBegin, nEnd - nBegin);
}

// 去掉弱校验前缀 W/ 与首尾引号（与 range.cpp 的对外语义一致，实现方式不同）。
std::string_view StripWeakEtags(std::string_view vValue) {
    if (vValue.size() >= 2 && (vValue.substr(0, 2) == "W/" || vValue.substr(0, 2) == "w/")) {
        vValue.remove_prefix(2);
    }
    if (vValue.size() >= 2 && vValue.front() == '"' && vValue.back() == '"') {
        vValue = vValue.substr(1, vValue.size() - 2);
    }
    return vValue;
}

bool IsAsciiAlnum(unsigned char byByte) {
    return (byByte >= '0' && byByte <= '9') || (byByte >= 'a' && byByte <= 'z') ||
           (byByte >= 'A' && byByte <= 'Z');
}

}  // namespace

// ---- 契约记录 ----

bool Check(RunResult &res, bool bCondition, const std::string &strWhat) {
    if (bCondition) {
        return true;
    }
    Fail(res, strWhat);
    return false;
}

void Fail(RunResult &res, const std::string &strWhat) {
    if (!res.m_strViolation.empty()) {
        return;  // 只保留第一条：后面的断言常是同一个根因的连带结果
    }
    res.m_strViolation = strWhat;
}

void NoteJsonReject(RunResult &res, const std::string &strWhat) {
    ++res.m_nJsonRejected;
    if (res.m_strFirstJsonReject.empty()) {
        res.m_strFirstJsonReject = strWhat;
    }
}

// ---- 分帧 / 输入派生 ----

std::vector<std::string_view> SplitFields(std::string_view vInput, size_t nMaxFields) {
    std::vector<std::string_view> vFields;
    if (nMaxFields == 0) {
        return vFields;
    }
    size_t nStart = 0;
    while (vFields.size() + 1 < nMaxFields) {
        const size_t nSeparator = vInput.find(kFieldSeparator, nStart);
        if (nSeparator == std::string_view::npos) {
            break;
        }
        vFields.push_back(vInput.substr(nStart, nSeparator - nStart));
        nStart = nSeparator + 1;
    }
    vFields.push_back(vInput.substr(nStart));
    return vFields;
}

uint64_t SizeFieldOrDerived(std::string_view vField, std::string_view vWholeInput) {
    uint64_t u64Value = 0;
    if (!vField.empty() && vField.size() <= 20 && RefParseUint64(vField, u64Value)) {
        return u64Value;
    }
    // FNV-1a：同一输入在任何平台上得到同一尺寸，便于复现。
    uint64_t u64Hash = 0xcbf29ce484222325ULL;
    for (char cChar : vWholeInput) {
        u64Hash ^= static_cast<unsigned char>(cChar);
        u64Hash *= 0x100000001b3ULL;
    }
    static constexpr std::array<uint64_t, 8> kInterestingSizes = {
        0ULL, 1ULL, 2ULL, 10ULL, 1000ULL, 2147483648ULL, 9223372036854775808ULL,
        18446744073709551615ULL};
    return kInterestingSizes[u64Hash % kInterestingSizes.size()];
}

std::string Preview(std::string_view vInput) {
    std::string strOut;
    strOut.reserve(128);
    const size_t nLimit = std::min<size_t>(vInput.size(), 96);
    for (size_t nIndex = 0; nIndex < nLimit; ++nIndex) {
        const unsigned char byByte = static_cast<unsigned char>(vInput[nIndex]);
        if (byByte >= 0x20 && byByte < 0x7F && byByte != '\\') {
            strOut.push_back(static_cast<char>(byByte));
            continue;
        }
        char arrEscaped[8];
        std::snprintf(arrEscaped, sizeof(arrEscaped), "\\x%02x", static_cast<unsigned>(byByte));
        strOut += arrEscaped;
    }
    if (vInput.size() > nLimit) {
        strOut += "...";
    }
    strOut += " (len=" + std::to_string(vInput.size()) + ")";
    return strOut;
}

// ---- UTF-8 ----
//
// 与 common/pathcheck.cpp::isValidUtf8 的契约一致：拒绝过长编码、代理区、
// 超出 U+10FFFF、截断序列与非法起始字节。这里按“码点区间表”重写，实现不同。

bool RefIsValidUtf8(std::string_view vText) {
    size_t nIndex = 0;
    while (nIndex < vText.size()) {
        const unsigned char byFirst = static_cast<unsigned char>(vText[nIndex]);
        size_t nExtra = 0;
        unsigned char byLow = 0x80;   // 第二个字节的合法下界
        unsigned char byHigh = 0xBF;  // 第二个字节的合法上界
        if (byFirst <= 0x7F) {
            ++nIndex;
            continue;
        }
        if (byFirst >= 0xC2 && byFirst <= 0xDF) {
            nExtra = 1;
        } else if (byFirst >= 0xE0 && byFirst <= 0xEF) {
            nExtra = 2;
            if (byFirst == 0xE0) {
                byLow = 0xA0;  // 过长编码
            } else if (byFirst == 0xED) {
                byHigh = 0x9F;  // 代理区
            }
        } else if (byFirst >= 0xF0 && byFirst <= 0xF4) {
            nExtra = 3;
            if (byFirst == 0xF0) {
                byLow = 0x90;  // 过长编码
            } else if (byFirst == 0xF4) {
                byHigh = 0x8F;  // > U+10FFFF
            }
        } else {
            return false;
        }
        if (nIndex + nExtra >= vText.size()) {
            return false;
        }
        const unsigned char bySecond = static_cast<unsigned char>(vText[nIndex + 1]);
        if (bySecond < byLow || bySecond > byHigh) {
            return false;
        }
        for (size_t nOffset = 2; nOffset <= nExtra; ++nOffset) {
            const unsigned char byCont = static_cast<unsigned char>(vText[nIndex + nOffset]);
            if (byCont < 0x80 || byCont > 0xBF) {
                return false;
            }
        }
        nIndex += nExtra + 1;
    }
    return true;
}

bool RefParseUint64(std::string_view vText, uint64_t &u64Out) {
    if (vText.empty()) {
        return false;
    }
    uint64_t u64Value = 0;
    for (char cChar : vText) {
        if (cChar < '0' || cChar > '9') {
            return false;
        }
        const uint64_t u64Digit = static_cast<uint64_t>(cChar - '0');
        if (u64Value > (UINT64_MAX - u64Digit) / 10ULL) {
            return false;  // 溢出：from_chars 会返回 result_out_of_range
        }
        u64Value = u64Value * 10ULL + u64Digit;
    }
    u64Out = u64Value;
    return true;
}

bool RefIsHexLower(std::string_view vText, size_t nLength) {
    if (vText.size() != nLength) {
        return false;
    }
    for (char cChar : vText) {
        if (!IsHexDigit(cChar) || (cChar >= 'A' && cChar <= 'F')) {
            return false;
        }
    }
    return true;
}

bool RefIsPrintableAscii(std::string_view vText) {
    for (char cChar : vText) {
        const unsigned char byByte = static_cast<unsigned char>(cChar);
        if (byByte < 0x21 || byByte > 0x7E) {
            return false;
        }
    }
    return true;
}

bool RefIsToken(std::string_view vText) {
    if (vText.empty()) {
        return false;
    }
    static constexpr std::string_view kExtra = "!#$%&'*+-.^_`|~";
    for (char cChar : vText) {
        const unsigned char byByte = static_cast<unsigned char>(cChar);
        if (IsAsciiAlnum(byByte)) {
            continue;
        }
        if (kExtra.find(cChar) != std::string_view::npos) {
            continue;
        }
        return false;
    }
    return true;
}

bool RefHasDotSegment(std::string_view vPath) {
    size_t nStart = 0;
    while (true) {
        const size_t nSlash = vPath.find('/', nStart);
        const std::string_view vSegment =
            vPath.substr(nStart, nSlash == std::string_view::npos ? std::string_view::npos
                                                                  : nSlash - nStart);
        if (vSegment == "." || vSegment == "..") {
            return true;
        }
        if (nSlash == std::string_view::npos) {
            break;
        }
        nStart = nSlash + 1;
    }
    return false;
}

bool RefContainsEncodedSeparator(std::string_view vRawTarget) {
    for (size_t nIndex = 0; nIndex + 2 < vRawTarget.size(); ++nIndex) {
        if (vRawTarget[nIndex] != '%') {
            continue;
        }
        char cHigh = vRawTarget[nIndex + 1];
        char cLow = vRawTarget[nIndex + 2];
        if (cHigh >= 'A' && cHigh <= 'Z') {
            cHigh = static_cast<char>(cHigh - 'A' + 'a');
        }
        if (cLow >= 'A' && cLow <= 'Z') {
            cLow = static_cast<char>(cLow - 'A' + 'a');
        }
        if ((cHigh == '2' && cLow == 'f') || (cHigh == '5' && cLow == 'c')) {
            return true;
        }
    }
    return false;
}

bool RefPercentDecode(std::string_view vText, bool bPlusAsSpace, std::string &strOut) {
    strOut.clear();
    strOut.reserve(vText.size());
    for (size_t nIndex = 0; nIndex < vText.size(); ++nIndex) {
        const char cChar = vText[nIndex];
        if (cChar == '%') {
            if (nIndex + 2 >= vText.size()) {
                return false;
            }
            const char cHigh = vText[nIndex + 1];
            const char cLow = vText[nIndex + 2];
            if (!IsHexDigit(cHigh) || !IsHexDigit(cLow)) {
                return false;
            }
            auto fnValue = [](char cDigit) -> unsigned int {
                if (cDigit >= '0' && cDigit <= '9') {
                    return static_cast<unsigned int>(cDigit - '0');
                }
                if (cDigit >= 'a' && cDigit <= 'f') {
                    return static_cast<unsigned int>(cDigit - 'a' + 10);
                }
                return static_cast<unsigned int>(cDigit - 'A' + 10);
            };
            strOut.push_back(static_cast<char>((fnValue(cHigh) << 4) | fnValue(cLow)));
            nIndex += 2;
            continue;
        }
        strOut.push_back(cChar == '+' && bPlusAsSpace ? ' ' : cChar);
    }
    return true;
}

// ---- manifest 路径 ----

bool RefManifestPath(std::string_view vPath) {
    if (vPath.empty() || vPath.size() > 1024) {
        return false;
    }
    if (vPath.front() == '/' || vPath.back() == '/') {
        return false;
    }
    if (vPath.find('\\') != std::string_view::npos ||
        vPath.find(':') != std::string_view::npos) {
        return false;
    }
    for (char cChar : vPath) {
        const unsigned char byByte = static_cast<unsigned char>(cChar);
        if (byByte < 0x20 || byByte == 0x7F) {
            return false;
        }
    }
    if (!RefIsValidUtf8(vPath)) {
        return false;
    }
    // 空路径段（"a//b"）与 "." / ".." 段都非法。
    size_t nStart = 0;
    while (true) {
        const size_t nSlash = vPath.find('/', nStart);
        const std::string_view vSegment =
            vPath.substr(nStart, nSlash == std::string_view::npos ? std::string_view::npos
                                                                  : nSlash - nStart);
        if (vSegment.empty() || vSegment == "." || vSegment == "..") {
            return false;
        }
        if (nSlash == std::string_view::npos) {
            break;
        }
        nStart = nSlash + 1;
    }
    return true;
}

bool RefManifestPathSet(const std::vector<std::string> &vPaths) {
    // 路径集合语义（不做单条语法校验）：不得完全重复，不得同时出现 a 与 a/...。
    for (size_t nLeft = 0; nLeft < vPaths.size(); ++nLeft) {
        for (size_t nRight = nLeft + 1; nRight < vPaths.size(); ++nRight) {
            if (vPaths[nLeft] == vPaths[nRight]) {
                return false;
            }
        }
        const std::string &strPath = vPaths[nLeft];
        for (size_t nSlash = strPath.find('/'); nSlash != std::string::npos;
             nSlash = strPath.find('/', nSlash + 1)) {
            const std::string strAncestor = strPath.substr(0, nSlash);
            for (size_t nOther = 0; nOther < vPaths.size(); ++nOther) {
                if (nOther != nLeft && vPaths[nOther] == strAncestor) {
                    return false;
                }
            }
        }
    }
    return true;
}

// ---- ETag / 条件请求 ----

bool RefEtagMatches(std::string_view vIfNoneMatch, std::string_view vEtag) {
    const std::string_view vCandidate = TrimSpTab(vIfNoneMatch);
    if (vCandidate.empty()) {
        return false;
    }
    if (vCandidate == "*") {
        return true;
    }
    const std::string_view vWanted = StripWeakEtags(vEtag);
    size_t nStart = 0;
    while (true) {
        const size_t nComma = vCandidate.find(',', nStart);
        const std::string_view vPart =
            TrimSpTab(vCandidate.substr(nStart, nComma == std::string_view::npos
                                                   ? std::string_view::npos
                                                   : nComma - nStart));
        if (!vPart.empty() && StripWeakEtags(vPart) == vWanted) {
            return true;
        }
        if (nComma == std::string_view::npos) {
            break;
        }
        nStart = nComma + 1;
    }
    return false;
}

bool RefIfRangeMatches(std::string_view vIfRange, std::string_view vEtag) {
    const std::string_view vCandidate = TrimSpTab(vIfRange);
    if (vCandidate.size() >= 2 && (vCandidate.substr(0, 2) == "W/" || vCandidate.substr(0, 2) == "w/")) {
        return false;  // 弱 ETag 不能用于 If-Range
    }
    return StripWeakEtags(vCandidate) == StripWeakEtags(vEtag);
}

// ---- Cookie / 查询串 ----

std::vector<RefCookiePair> RefCookiePairs(std::string_view vCookieHeader) {
    std::vector<RefCookiePair> vPairs;
    size_t nStart = 0;
    while (true) {
        const size_t nSemicolon = vCookieHeader.find(';', nStart);
        std::string_view vPair = vCookieHeader.substr(
            nStart, nSemicolon == std::string_view::npos ? std::string_view::npos
                                                         : nSemicolon - nStart);
        vPair = TrimSpTab(vPair);
        const size_t nEquals = vPair.find('=');
        if (nEquals == std::string_view::npos) {
            if (!vPair.empty()) {
                RefCookiePair pair;
                pair.m_strName = std::string(vPair);
                vPairs.push_back(pair);
            }
        } else {
            RefCookiePair pair;
            pair.m_strName = std::string(TrimSpTab(vPair.substr(0, nEquals)));
            std::string_view vValue = TrimSpTab(vPair.substr(nEquals + 1));
            if (vValue.size() >= 2 && vValue.front() == '"' && vValue.back() == '"') {
                vValue = vValue.substr(1, vValue.size() - 2);
            }
            pair.m_bHasValue = true;
            pair.m_strValue = std::string(vValue);
            vPairs.push_back(pair);
        }
        if (nSemicolon == std::string_view::npos) {
            break;
        }
        nStart = nSemicolon + 1;
    }
    return vPairs;
}

bool RefQueryParams(std::string_view vQuery,
                    std::vector<std::pair<std::string, std::string>> &vParams) {
    vParams.clear();
    if (vQuery.empty()) {
        return true;
    }
    size_t nStart = 0;
    while (true) {
        const size_t nAmp = vQuery.find('&', nStart);
        const std::string_view vPair = vQuery.substr(
            nStart, nAmp == std::string_view::npos ? std::string_view::npos : nAmp - nStart);
        if (!vPair.empty()) {
            const size_t nEquals = vPair.find('=');
            const std::string_view vRawKey =
                nEquals == std::string_view::npos ? vPair : vPair.substr(0, nEquals);
            const std::string_view vRawValue = nEquals == std::string_view::npos
                                                   ? std::string_view()
                                                   : vPair.substr(nEquals + 1);
            std::string strKey;
            std::string strValue;
            if (!RefPercentDecode(vRawKey, true, strKey) ||
                !RefPercentDecode(vRawValue, true, strValue)) {
                return false;
            }
            vParams.emplace_back(std::move(strKey), std::move(strValue));
        }
        if (nAmp == std::string_view::npos) {
            break;
        }
        nStart = nAmp + 1;
    }
    // std::multimap 按 key 排序、等价 key 保持插入顺序：稳定排序即可复现遍历顺序。
    std::stable_sort(vParams.begin(), vParams.end(),
                     [](const std::pair<std::string, std::string> &left,
                        const std::pair<std::string, std::string> &right) {
                         return left.first < right.first;
                     });
    return true;
}

bool RefIsAnnotationFailureReason(std::string_view vReason) {
    static constexpr std::array<std::string_view, 11> kReasons = {
        "missed_grasp", "slip",           "wrong_object", "wrong_place", "collision",
        "occlusion",    "out_of_reach",   "planning_error", "operator_error",
        "hardware_error", "unknown"};
    return std::find(kReasons.begin(), kReasons.end(), vReason) != kReasons.end();
}

}  // namespace sp::fuzz
