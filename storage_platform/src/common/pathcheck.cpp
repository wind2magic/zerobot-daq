/**
 * @file pathcheck.cpp
 * @brief 请求参数与清单路径的合法性校验。
 *
 * 约束：
 *   - 校验失败抛 err::*，由 HTTP 层映射为 400 或 413；这里不返回错误码。
 *   - 长度上限按字节计，UTF-8 文本按原始字节数判断，不按字符数。
 *   - 路径校验是 fail-closed：任一规则不满足即拒绝，不修正、不截断、不转义。
 */

#include "common/pathcheck.h"

#include <algorithm>
#include <charconv>
#include <unordered_set>

#include "common/error.h"

namespace sp {
namespace {

// 检查文本是否为指定长度的小写十六进制串。
//
// - 长度必须精确等于 nLength；大写字符与任一位越界都判为非法。
bool isHexLower(std::string_view vText, size_t nLength) {
    if (vText.size() != nLength) {
        return false;
    }
    return std::all_of(vText.begin(), vText.end(), [](char cChar) {
        return (cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f');
    });
}

// 检查文本是否全为可打印 ASCII（0x21-0x7E）；空串视为通过。
bool isPrintableAscii(std::string_view vText) {
    return std::all_of(vText.begin(), vText.end(), [](unsigned char byByte) {
        return byByte >= 0x21 && byByte <= 0x7E;
    });
}

}  // namespace

bool isValidUtf8(std::string_view vText) {
    // 逐字节校验：拒绝过长编码、代理对与超过 U+10FFFF 的码点。
    size_t nIndex = 0;
    while (nIndex < vText.size()) {
        const unsigned char byByte = static_cast<unsigned char>(vText[nIndex]);
        size_t nExtra = 0;
        if (byByte < 0x80) {
            nIndex += 1;
            continue;
        }
        if ((byByte & 0xE0) == 0xC0) {
            if (byByte < 0xC2) {
                return false;  // 过长编码
            }
            nExtra = 1;
        } else if ((byByte & 0xF0) == 0xE0) {
            nExtra = 2;
        } else if ((byByte & 0xF8) == 0xF0) {
            if (byByte > 0xF4) {
                return false;  // 超出 U+10FFFF
            }
            nExtra = 3;
        } else {
            return false;
        }
        if (nIndex + nExtra >= vText.size()) {
            return false;
        }
        for (size_t nK = 1; nK <= nExtra; ++nK) {
            const unsigned char byCont = static_cast<unsigned char>(vText[nIndex + nK]);
            if ((byCont & 0xC0) != 0x80) {
                return false;
            }
        }
        // 拒绝代理对与过长的三/四字节编码。
        if (nExtra == 2) {
            const unsigned char byNext = static_cast<unsigned char>(vText[nIndex + 1]);
            if (byByte == 0xE0 && byNext < 0xA0) return false;
            if (byByte == 0xED && byNext > 0x9F) return false;
        } else if (nExtra == 3) {
            const unsigned char byNext = static_cast<unsigned char>(vText[nIndex + 1]);
            if (byByte == 0xF0 && byNext < 0x90) return false;
            if (byByte == 0xF4 && byNext > 0x8F) return false;
        }
        nIndex += nExtra + 1;
    }
    return true;
}

void validateId(const std::string &strValue) {
    if (!isHexLower(strValue, 32)) {
        throw err::invalidRequest("ID 必须是 32 位小写十六进制");
    }
}

void validateHash(const std::string &strValue) {
    if (!isHexLower(strValue, 64)) {
        throw err::invalidRequest("SHA-256 必须是 64 位小写十六进制");
    }
}

void validateManifestPath(const std::string &strPath) {
    if (strPath.empty()) {
        throw err::invalidPath("路径不能为空");
    }
    if (strPath.size() > 1024) {
        throw err::invalidPath("路径超过 1024 字节");
    }
    if (strPath.front() == '/') {
        throw err::invalidPath("路径必须是相对路径");
    }
    if (strPath.back() == '/') {
        throw err::invalidPath("路径不能以斜杠结尾");
    }
    if (strPath.find('\\') != std::string::npos) {
        throw err::invalidPath("路径不能包含反斜杠");
    }
    if (strPath.find(':') != std::string::npos) {
        throw err::invalidPath("路径不能包含冒号");
    }
    for (unsigned char byByte : strPath) {
        if (byByte < 0x20 || byByte == 0x7F) {
            throw err::invalidPath("路径不能包含控制字符");
        }
    }
    if (!isValidUtf8(strPath)) {
        throw err::invalidPath("路径必须是合法 UTF-8");
    }
    size_t nStart = 0;
    while (true) {
        const size_t nEnd = strPath.find('/', nStart);
        const std::string strSegment =
            strPath.substr(nStart, nEnd == std::string::npos ? std::string::npos : nEnd - nStart);
        if (strSegment.empty()) {
            throw err::invalidPath("路径不能包含空路径段");
        }
        if (strSegment == "." || strSegment == "..") {
            throw err::invalidPath("路径不能包含 . 或 ..");
        }
        if (nEnd == std::string::npos) {
            break;
        }
        nStart = nEnd + 1;
    }
}

void validateManifestPathSet(const std::vector<std::string> &vPaths) {
    // 先查完全重复，再把每条路径的祖先目录与文件集合求交。
    //
    // - 只比较排序后的相邻项会漏判：{"a","a-b","a/c"} 里 "a" 与 "a/c" 不相邻。
    // - 因此用集合查找而不是排序扫描，成本是 O(段数)。
    std::unordered_set<std::string> setFiles;
    setFiles.reserve(vPaths.size() * 2);
    for (const std::string &strPath : vPaths) {
        if (!setFiles.insert(strPath).second) {
            throw err::invalidManifest("路径重复: " + strPath);
        }
    }
    for (const std::string &strPath : vPaths) {
        // 祖先前缀不含路径自身：命中即说明同一集合里既有文件，又有它的后代。
        for (size_t nSlash = strPath.find('/'); nSlash != std::string::npos;
             nSlash = strPath.find('/', nSlash + 1)) {
            const std::string strAncestor = strPath.substr(0, nSlash);
            if (setFiles.contains(strAncestor)) {
                throw err::invalidManifest("文件与目录前缀冲突: " + strAncestor + " 与 " +
                                           strPath);
            }
        }
    }
}

void validateIdempotencyKey(const std::string &strKey) {
    if (strKey.empty() || strKey.size() > 128 || !isPrintableAscii(strKey)) {
        throw err::invalidRequest("Idempotency-Key 必须是 1–128 个可打印 ASCII 字符");
    }
}

bool isValidRequestId(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 64) {
        return false;
    }
    return isPrintableAscii(strValue);
}

bool isHttpSpillFileName(std::string_view vName) {
    constexpr std::string_view kPrefix = "body-";
    constexpr std::string_view kSuffix = ".tmp";
    if (vName.size() != kPrefix.size() + 32 + kSuffix.size()) {
        return false;
    }
    if (vName.substr(0, kPrefix.size()) != kPrefix) {
        return false;
    }
    if (vName.substr(vName.size() - kSuffix.size()) != kSuffix) {
        return false;
    }
    return isHexLower(vName.substr(kPrefix.size(), 32), 32);
}

void validateText(const std::string &strValue, size_t nMaxBytes, const std::string &strWhat) {
    if (strValue.size() > nMaxBytes) {
        throw err::invalidRequest(strWhat + " 超过长度上限");
    }
    if (!isValidUtf8(strValue)) {
        throw err::invalidRequest(strWhat + " 必须是合法 UTF-8");
    }
}

uint64_t parseUint64(const std::string &strText, const std::string &strWhat) {
    if (strText.empty() || strText.size() > 20) {
        throw err::invalidRequest(strWhat + " 不是合法非负整数");
    }
    uint64_t u64Value = 0;
    const auto resParse = std::from_chars(strText.data(), strText.data() + strText.size(), u64Value);
    if (resParse.ec != std::errc() || resParse.ptr != strText.data() + strText.size()) {
        throw err::invalidRequest(strWhat + " 不是合法非负整数");
    }
    return u64Value;
}

uint64_t parsePositiveUint64(const std::string &strText, const std::string &strWhat) {
    const uint64_t u64Value = parseUint64(strText, strWhat);
    if (u64Value == 0) {
        throw err::invalidRequest(strWhat + " 必须大于 0");
    }
    return u64Value;
}

}  // namespace sp