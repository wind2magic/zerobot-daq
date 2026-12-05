/**
 * @file range.cpp
 * @brief 条件请求判定与单区间 Range 解析，产出 200/206/304 的响应计划。
 *
 * 约束：
 *   - 判定放在 common：两个读取后端必须给出完全相同的计划，否则同一客户端
 *     换后端会看到 304/206/200 的差异（docs/store-design.md §7 兼容层）。
 *   - 只支持单区间 `bytes=`；单位不符、带逗号、缺连字符、起点越界一律 416。
 *   - 416 响应必须带 `Content-Range`，总长位置写 `*`（docs/api.md「上传与文件」）。
 *   - 后缀区间取 min(后缀长度, 文件长度)；结束位置超出文件时截到最后一字节。
 *   - If-Range 只接受强 ETag；弱校验或值不等时忽略 Range 返回全量，
 *     避免对象被替换后向旧前缀追加新内容。
 *   - 零字节文件不支持 Range：任何区间请求都按 416 处理。
 */

#include "common/range.h"

#include <algorithm>
#include <charconv>

#include "common/error.h"

namespace sp {
namespace {

// 416 必须携带 Content-Range: bytes */<size>，客户端据此重新取全长。
Error rangeError(uint64_t u64Size, const std::string &strMessage) {
    Error errorRange = err::rangeNotSatisfiable(strMessage);
    errorRange.m_optHeader = {"Content-Range", "bytes */" + std::to_string(u64Size)};
    return errorRange;
}

// 解析纯十进制数字，长度上限 19 位。
//
// - 19 位是 uint64 的十进制上限，超出按 416 拒绝，不做截断或饱和。
// - 空串、符号、空白与尾随字符同样拒绝：from_chars 必须消费完整输入。
uint64_t parseDigits(std::string_view vText, uint64_t u64Size) {
    if (vText.empty() || vText.size() > 19) {
        throw rangeError(u64Size, "Range 数字不合法");
    }
    uint64_t u64Value = 0;
    const auto resParse = std::from_chars(vText.data(), vText.data() + vText.size(), u64Value);
    if (resParse.ec != std::errc() || resParse.ptr != vText.data() + vText.size()) {
        throw rangeError(u64Size, "Range 数字不合法");
    }
    return u64Value;
}

// 去掉首尾的空格与制表符；其余字节原样保留。
std::string trimSpaces(std::string_view vText) {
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

// 去掉弱校验前缀 W/ 与首尾引号，用于 ETag 比较。
std::string stripWeak(std::string strValue) {
    if (strValue.starts_with("W/") || strValue.starts_with("w/")) {
        strValue = strValue.substr(2);
    }
    if (strValue.size() >= 2 && strValue.front() == '"' && strValue.back() == '"') {
        strValue = strValue.substr(1, strValue.size() - 2);
    }
    return strValue;
}

}  // namespace

// 判断 If-None-Match 是否命中当前 ETag。
//
// - 支持 "*" 与逗号分隔的多值列表，逐项去空白后比较。
// - 比较前剥掉 W/ 与引号：该头按弱比较语义匹配，强校验值相同即视为命中。
bool etagMatches(const std::string &strIfNoneMatch, const std::string &strEtag) {
    const std::string strCandidate = trimSpaces(strIfNoneMatch);
    if (strCandidate.empty()) {
        return false;
    }
    if (strCandidate == "*") {
        return true;
    }
    const std::string strWanted = stripWeak(strEtag);
    size_t nStart = 0;
    while (nStart <= strCandidate.size()) {
        const size_t nComma = strCandidate.find(',', nStart);
        const std::string strPart = trimSpaces(strCandidate.substr(
            nStart, nComma == std::string::npos ? std::string::npos : nComma - nStart));
        if (!strPart.empty() && stripWeak(strPart) == strWanted) {
            return true;
        }
        if (nComma == std::string::npos) {
            break;
        }
        nStart = nComma + 1;
    }
    return false;
}

// 按固定顺序计算响应计划：If-None-Match、Range 缺失、If-Range、Range 解析。
//
// - 顺序不可交换：先判 304 才符合条件请求语义，先解析 Range 会把命中的缓存变成 416。
// - bIgnoreRange（HEAD）跳过 Range 但仍走 If-None-Match，与 GET 的缓存语义一致。
// - 只有解析出合法区间才返回 206；否则一律全量，不猜测客户端意图。
BlobResponsePlan planBlobResponse(const std::string &strIfNoneMatch,
                                  const std::string &strRangeHeader,
                                  const std::string &strIfRange, uint64_t u64Size,
                                  const std::string &strEtag, bool bIgnoreRange) {
    BlobResponsePlan resPlan;
    // 条件头优先：If-None-Match 命中直接返回 304。
    if (!strIfNoneMatch.empty() && etagMatches(strIfNoneMatch, strEtag)) {
        resPlan.m_eResult = ConditionalResult::kNotModified;
        return resPlan;
    }
    if (bIgnoreRange || strRangeHeader.empty()) {
        resPlan.m_eResult = ConditionalResult::kFull;
        resPlan.m_u64Offset = 0;
        resPlan.m_u64Length = u64Size;
        return resPlan;
    }
    // If-Range 只接受匹配的强 ETag；否则忽略 Range 返回完整文件。
    // 这保证断点续传在对象被替换时回退为全量重下，绝不向旧前缀追加新内容。
    if (!strIfRange.empty()) {
        const std::string strCandidate = trimSpaces(strIfRange);
        const bool bWeak = strCandidate.starts_with("W/") || strCandidate.starts_with("w/");
        if (bWeak || stripWeak(strCandidate) != stripWeak(strEtag)) {
            resPlan.m_eResult = ConditionalResult::kFull;
            resPlan.m_u64Offset = 0;
            resPlan.m_u64Length = u64Size;
            return resPlan;
        }
    }
    const ByteRange resRange = parseRange(strRangeHeader, u64Size);
    if (!resRange.m_bPartial) {
        resPlan.m_eResult = ConditionalResult::kFull;
        resPlan.m_u64Offset = 0;
        resPlan.m_u64Length = u64Size;
        return resPlan;
    }
    resPlan.m_eResult = ConditionalResult::kPartial;
    resPlan.m_u64Offset = resRange.m_u64Start;
    resPlan.m_u64Length = resRange.m_u64Length;
    return resPlan;
}

// 把 Range 头解析成起始偏移与长度。
//
// - 支持 start-end、start-、-suffix 三种写法；空头返回整段并标记为非部分。
// - end 超出文件长度时截到最后一字节，不报错；start 越界才算不可满足。
// - 语法错误与不可满足都抛 416（err::rangeNotSatisfiable），响应头带全量长度。
ByteRange parseRange(const std::string &strHeader, uint64_t u64Size) {
    if (strHeader.empty()) {
        return ByteRange{0, u64Size, false};
    }
    if (!strHeader.starts_with("bytes=")) {
        throw rangeError(u64Size, "仅支持 bytes 单位");
    }
    const std::string_view vSpec(strHeader);
    const std::string_view vValue = vSpec.substr(6);
    if (vValue.find(',') != std::string_view::npos) {
        throw rangeError(u64Size, "不支持多区间请求");
    }
    const size_t nDash = vValue.find('-');
    if (nDash == std::string_view::npos) {
        throw rangeError(u64Size, "Range 缺少连字符");
    }
    const std::string_view vLeft = vValue.substr(0, nDash);
    const std::string_view vRight = vValue.substr(nDash + 1);
    if (u64Size == 0) {
        throw rangeError(u64Size, "零字节文件不支持 Range");
    }
    if (vLeft.empty()) {
        const uint64_t u64Suffix = parseDigits(vRight, u64Size);
        if (u64Suffix == 0) {
            throw rangeError(u64Size, "后缀长度为 0");
        }
        const uint64_t u64Length = std::min(u64Suffix, u64Size);
        return ByteRange{u64Size - u64Length, u64Length, true};
    }
    const uint64_t u64Start = parseDigits(vLeft, u64Size);
    if (u64Start >= u64Size) {
        throw rangeError(u64Size, "起点越界");
    }
    if (vRight.empty()) {
        return ByteRange{u64Start, u64Size - u64Start, true};
    }
    const uint64_t u64End = parseDigits(vRight, u64Size);
    if (u64End < u64Start) {
        throw rangeError(u64Size, "结束位置小于起始位置");
    }
    const uint64_t u64Last = std::min(u64End, u64Size - 1);
    return ByteRange{u64Start, u64Last - u64Start + 1, true};
}

}  // namespace sp