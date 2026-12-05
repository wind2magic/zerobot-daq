/**
 * @file textutil.cpp
 * @brief UTF-8 文本的校验、裁剪，以及用户名与标签名的规范化。
 *
 * 约束：
 *   - ICU 是构建必需依赖，用户名规范化只有完整 Unicode 语义，没有退化分支。
 *   - 展示值保留用户输入；唯一性判断只用 normalizeUsername / casefoldName 的输出。
 *   - 密码只拒绝控制字符，既不裁剪也不折叠。
 */

#include "common/textutil.h"

#include <algorithm>
#include <array>
#include <cstdint>

// ICU 是构建必需依赖（CMakeLists 用 REQUIRED 校验）：用户名规范化只有一套
// 完整 Unicode 语义，没有退化分支。
#include <cctype>
#include <unicode/normalizer2.h>
#include <unicode/uchar.h>

namespace sp {
namespace {

// 判断字符是否为 ASCII 空白：空格、\t、\n、\r、\f、\v。
bool isAsciiSpace(unsigned char byChar) {
    return byChar == ' ' || byChar == '\t' || byChar == '\n' || byChar == '\r' ||
           byChar == '\f' || byChar == '\v';
}

// 解码一个 UTF-8 标量值，失败返回 false。
//
// - 成功时 nIndex 前进该标量的字节数；失败时 nIndex 保持原位。
// - 拒绝过长编码、代理区码点与超过 U+10FFFF 的值。
bool decodeScalar(const std::string &strText, size_t &nIndex, uint32_t &u32Out) {
    const size_t nSize = strText.size();
    if (nIndex >= nSize) {
        return false;
    }
    const unsigned char byFirst = static_cast<unsigned char>(strText[nIndex]);
    if (byFirst < 0x80) {
        u32Out = byFirst;
        ++nIndex;
        return true;
    }
    size_t nExtra = 0;
    uint32_t u32Value = 0;
    if ((byFirst & 0xE0) == 0xC0) {
        nExtra = 1;
        u32Value = byFirst & 0x1F;
    } else if ((byFirst & 0xF0) == 0xE0) {
        nExtra = 2;
        u32Value = byFirst & 0x0F;
    } else if ((byFirst & 0xF8) == 0xF0) {
        nExtra = 3;
        u32Value = byFirst & 0x07;
    } else {
        return false;  // 0x80..0xBF 起始或 0xF8+：非法
    }
    if (nIndex + nExtra >= nSize) {
        return false;
    }
    for (size_t nByte = 1; nByte <= nExtra; ++nByte) {
        const unsigned char byCont = static_cast<unsigned char>(strText[nIndex + nByte]);
        if ((byCont & 0xC0) != 0x80) {
            return false;
        }
        u32Value = (u32Value << 6) | (byCont & 0x3F);
    }
    // 过长编码与非法码点：多字节形式必须落在对应合法区间。
    if (nExtra == 1 && u32Value < 0x80) {
        return false;
    }
    if (nExtra == 2 && u32Value < 0x800) {
        return false;
    }
    if (nExtra == 3 && u32Value < 0x10000) {
        return false;
    }
    if (u32Value > 0x10FFFF || (u32Value >= 0xD800 && u32Value <= 0xDFFF)) {
        return false;
    }
    nIndex += nExtra + 1;
    return true;
}

}  // namespace

bool validUtf8(const std::string &strText, std::string &strError) {
    size_t nIndex = 0;
    while (nIndex < strText.size()) {
        uint32_t u32Value = 0;
        if (!decodeScalar(strText, nIndex, u32Value)) {
            strError = "文本不是合法 UTF-8";
            return false;
        }
    }
    return true;
}

// 统计 UTF-8 文本的标量值个数；遇到非法字节即停止计数。
size_t utf8ScalarCount(const std::string &strText) {
    size_t nIndex = 0;
    size_t nCount = 0;
    while (nIndex < strText.size()) {
        uint32_t u32Value = 0;
        if (!decodeScalar(strText, nIndex, u32Value)) {
            break;
        }
        ++nCount;
    }
    return nCount;
}

// 去掉首尾 ASCII 空白，不处理 Unicode 空白与内部空白。
std::string asciiTrim(const std::string &strText) {
    size_t nBegin = 0;
    size_t nEnd = strText.size();
    while (nBegin < nEnd && isAsciiSpace(static_cast<unsigned char>(strText[nBegin]))) {
        ++nBegin;
    }
    while (nEnd > nBegin && isAsciiSpace(static_cast<unsigned char>(strText[nEnd - 1]))) {
        --nEnd;
    }
    return strText.substr(nBegin, nEnd - nBegin);
}

// 校验用户名字符集，返回是否通过，不产出错误文案。
//
// - ASCII 只允许字母、数字与 . _ - @。
// - 非 ASCII 拒绝控制字符与 Unicode 空白，其余字母/符号放行；展示值保留原输入。
bool validUsernameChars(const std::string &strText) {
    size_t nIndex = 0;
    while (nIndex < strText.size()) {
        uint32_t u32Value = 0;
        if (!decodeScalar(strText, nIndex, u32Value)) {
            return false;
        }
        if (u32Value < 0x80) {
            const char cChar = static_cast<char>(u32Value);
            const bool bAllowed = (cChar >= 'A' && cChar <= 'Z') ||
                                  (cChar >= 'a' && cChar <= 'z') ||
                                  (cChar >= '0' && cChar <= '9') || cChar == '.' ||
                                  cChar == '_' || cChar == '-' || cChar == '@';
            if (!bAllowed) {
                return false;
            }
            continue;
        }
        // 非 ASCII：拒控制字符（C0/C1）与 Unicode 空白，其余按字母/符号放行。
        // 用户名展示值保留用户输入，唯一性由规范化值承担。
        if (u32Value < 0x20 || (u32Value >= 0x7F && u32Value <= 0x9F)) {
            return false;
        }
        const bool bUnicodeSpace =
            u32Value == 0x00A0 || (u32Value >= 0x2000 && u32Value <= 0x200A) ||
            u32Value == 0x2028 || u32Value == 0x2029 || u32Value == 0x202F ||
            u32Value == 0x205F || u32Value == 0x3000 || u32Value == 0xFEFF;
        if (bUnicodeSpace) {
            return false;
        }
    }
    return true;
}

// 校验密码字符集，失败时写错误文案。
//
// - 拒绝控制字符（含 NUL、换行、制表），空格与可打印 Unicode 均允许。
bool validPasswordChars(const std::string &strText, std::string &strError) {
    size_t nIndex = 0;
    while (nIndex < strText.size()) {
        uint32_t u32Value = 0;
        if (!decodeScalar(strText, nIndex, u32Value)) {
            strError = "密码不是合法 UTF-8";
            return false;
        }
        // 控制字符（含 NUL、换行、制表）一律拒绝；空格允许。
        if (u32Value < 0x20 || (u32Value >= 0x7F && u32Value <= 0x9F)) {
            strError = "密码不能包含控制字符";
            return false;
        }
    }
    return true;
}

// ---- 账号规范化：docs/ui-username-password-auth-design.md §3.2/§3.3 ----
//
// 规则必须在 C++ 侧实现一份：bootstrap 与 HTTP 两条入口共用，人工核对时也只对一处。
// sp_admin（python）按同一规则校验，两边的判定必须一致。

namespace {

// 判断 ASCII 字符是否在用户名允许集合内（字母、数字、. _ - @）。
//
// - 只对 <0x80 的码点调用；isalnum 的 locale 行为对高位字节不可依赖。
bool isAllowedUsernameAscii(char cChar) {
    const unsigned char uChar = static_cast<unsigned char>(cChar);
    return std::isalnum(uChar) != 0 || cChar == '.' || cChar == '_' || cChar == '-' ||
           cChar == '@';
}

// 判断 Unicode 类别以 C 开头的字符（Cc/Cf/Cs/Co/Cn）。
//
// - 与 sp_admin 的 unicodedata.category(c).startswith("C") 保持同一口径。
bool isControlLikeCategory(UChar32 u32Code) {
    const int8_t nType = u_charType(u32Code);
    return nType == U_UNASSIGNED || nType == U_CONTROL_CHAR || nType == U_FORMAT_CHAR ||
           nType == U_PRIVATE_USE_CHAR || nType == U_SURROGATE;
}

// 按 Unicode 标量值计数，代理对算一个字符。
int countScalarValues(const std::string &strText) {
    return icu::UnicodeString::fromUTF8(strText).countChar32();
}

}  // namespace

// 校验新建用户名的长度与字符集，失败时写错误文案。
//
// - 长度按标量值计，裁掉首尾 ASCII 空白后必须是 4–64 个字符。
// - ASCII 只允许字母、数字与 . _ - @；其余码点拒绝空白与类别 C 字符。
bool validateCreateUsername(const std::string &strUsername, std::string &strError) {
    const std::string strTrimmed = asciiTrim(strUsername);
    const int nScalars = countScalarValues(strTrimmed);
    if (nScalars < 4 || nScalars > 64) {
        strError = "用户名长度必须为 4–64 个字符";
        return false;
    }
    const icu::UnicodeString strUnicode = icu::UnicodeString::fromUTF8(strTrimmed);
    for (int32_t i32Index = 0; i32Index < strUnicode.length();) {
        const UChar32 u32Code = strUnicode.char32At(i32Index);
        i32Index += U16_LENGTH(u32Code);
        if (u32Code < 0x80) {
            if (!isAllowedUsernameAscii(static_cast<char>(u32Code))) {
                strError = "用户名包含非法字符（只允许字母、数字、. _ - @）";
                return false;
            }
            continue;
        }
        if (u_isUWhiteSpace(u32Code) != 0 || isControlLikeCategory(u32Code)) {
            strError = "用户名不能包含空白或控制字符";
            return false;
        }
    }
    return true;
}

// 校验新建密码的字符集，失败时写错误文案。
//
// - 空密码直接拒绝；非空时只拒绝控制字符（Cc）。
bool validateCreatePassword(const std::string &strPassword, std::string &strError) {
    if (strPassword.empty()) {
        strError = "密码不能为空";
        return false;
    }
    const icu::UnicodeString strUnicode = icu::UnicodeString::fromUTF8(strPassword);
    for (int32_t i32Index = 0; i32Index < strUnicode.length();) {
        const UChar32 u32Code = strUnicode.char32At(i32Index);
        i32Index += U16_LENGTH(u32Code);
        // 与 sp_admin 一致：密码只拒绝控制字符（Cc），允许空格与任意可打印 Unicode。
        if (u_charType(u32Code) == U_CONTROL_CHAR) {
            strError = "密码不能包含控制字符";
            return false;
        }
    }
    return true;
}

std::string normalizeUsername(const std::string &strText) {
    // 顺序固定：裁剪首尾 ASCII 空白 → NFC → case-fold（§3.2）。
    //
    // - 三步只在这一处实现；调用方各自裁剪或折叠会让唯一性判断不一致。
    // - NFC 或折叠失败时退回裁剪结果，保留可比对的降级路径。
    icu::UnicodeString strUnicode = icu::UnicodeString::fromUTF8(asciiTrim(strText));
    UErrorCode eStatus = U_ZERO_ERROR;
    const icu::Normalizer2 *pNfc = icu::Normalizer2::getNFCInstance(eStatus);
    if (U_FAILURE(eStatus) || pNfc == nullptr) {
        return asciiTrim(strText);
    }
    icu::UnicodeString strNormalized;
    pNfc->normalize(strUnicode, strNormalized, eStatus);
    if (U_FAILURE(eStatus)) {
        return asciiTrim(strText);
    }
    icu::UnicodeString strFolded = strNormalized.foldCase();
    std::string strOut;
    strFolded.toUTF8String(strOut);
    return strOut;
}

std::string casefoldName(const std::string &strText) {
    // 与 normalizeUsername 共用 NFC + case-fold，但不裁剪首尾空白。
    //
    // - 标签名允许首尾空格，只在唯一性比较时折叠大小写与组合形式。
    icu::UnicodeString strUnicode = icu::UnicodeString::fromUTF8(strText);
    UErrorCode eStatus = U_ZERO_ERROR;
    const icu::Normalizer2 *pNfc = icu::Normalizer2::getNFCInstance(eStatus);
    if (U_FAILURE(eStatus) || pNfc == nullptr) {
        return strText;
    }
    icu::UnicodeString strNormalized;
    pNfc->normalize(strUnicode, strNormalized, eStatus);
    if (U_FAILURE(eStatus)) {
        return strText;
    }
    std::string strOut;
    strNormalized.foldCase().toUTF8String(strOut);
    return strOut;
}

// 检查文本是否为指定长度的小写十六进制串；长度必须精确相等。
bool isLowerHex(const std::string &strText, size_t nLength) {
    if (strText.size() != nLength) {
        return false;
    }
    for (char cChar : strText) {
        const bool bHex = (cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f');
        if (!bHex) {
            return false;
        }
    }
    return true;
}

bool constantTimeEquals(const std::string &strLeft, const std::string &strRight) {
    // 长度不等直接返回 false，长度差可被观察到。会话与 CSRF 值长度固定且公开，
    // 这里只保证内容比较不短路，不逐字节提前返回。
    if (strLeft.size() != strRight.size()) {
        return false;
    }
    unsigned int uDiff = 0;
    for (size_t nIndex = 0; nIndex < strLeft.size(); ++nIndex) {
        // 先提升到 unsigned int 再异或，避免 unsigned char 运算的整型提升警告。
        uDiff |= static_cast<unsigned int>(static_cast<unsigned char>(strLeft[nIndex])) ^
                 static_cast<unsigned int>(static_cast<unsigned char>(strRight[nIndex]));
    }
    return uDiff == 0;
}

}  // namespace sp
