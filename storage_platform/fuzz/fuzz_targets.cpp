// 五个 fuzz 目标：HTTP 请求头/Range/manifest 路径/manifest JSON/标注 JSON。
//
// 每个目标做两件事：
//   1. 调用生产解析器，把“期望的拒绝”与“契约违反”分开统计（Try* / MustReject）；
//   2. 用 fuzz_refs.cpp 的独立参考实现做双向核对，并检查合法结果必须成立的边界。
// 目标函数自身不抛异常（LLVMFuzzerTestOneInput 还会再兜一层），坏输入最多变成
// sp::Error 或 nlohmann 异常。

#include "fuzz_harness.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/annotation.h"
#include "common/pathcheck.h"
#include "common/range.h"
#include "common/textutil.h"
#include "http/request.h"

namespace sp::fuzz {
namespace {

// 目标内部用到的三目运算符上限：所有输入都是线性结构，限长只影响覆盖广度。
constexpr size_t kMaxLines = 64;
constexpr size_t kMaxHeaderOracleChecks = 16;
constexpr size_t kMaxEntries = 64;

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

std::string LowerAscii(std::string_view vText) {
    std::string strOut;
    strOut.reserve(vText.size());
    for (char cChar : vText) {
        strOut.push_back(cChar >= 'A' && cChar <= 'Z' ? static_cast<char>(cChar - 'A' + 'a')
                                                      : cChar);
    }
    return strOut;
}

// 安全取字符串字段：类型不符返回 nullopt（不抛 nlohmann 异常）。
std::optional<std::string> SafeString(const Json &jsObject, const char *szKey) {
    if (!jsObject.is_object() || !jsObject.contains(szKey) || !jsObject[szKey].is_string()) {
        return std::nullopt;
    }
    return jsObject[szKey].get<std::string>();
}

std::vector<std::string> SplitLines(std::string_view vInput, size_t nMaxLines) {
    std::vector<std::string> vLines;
    size_t nStart = 0;
    while (vLines.size() < nMaxLines) {
        const size_t nEnd = vInput.find('\n', nStart);
        vLines.emplace_back(
            vInput.substr(nStart, nEnd == std::string_view::npos ? std::string_view::npos
                                                                : nEnd - nStart));
        if (nEnd == std::string_view::npos) {
            break;
        }
        nStart = nEnd + 1;
    }
    return vLines;
}

// ===========================================================================
// 目标 1：HTTP 请求行 / 请求头 / Content-Length / 查询串 / Cookie
// ===========================================================================

std::string JoinHeaderValues(const HttpRequest &request, std::string_view vLowerName) {
    std::string strOut;
    bool bFound = false;
    for (const auto &[strName, strValue] : request.m_vHeaders) {
        if (strName != vLowerName) {
            continue;
        }
        if (bFound) {
            strOut += ", ";
        }
        strOut += strValue;
        bFound = true;
    }
    return strOut;
}

void RunHttpHead(std::string_view vInput, RunResult &res) {
    HttpRequest request;
    auto optOutcome = TryCallValue(
        res, [&] { return parseRequestHead(vInput, request); }, "parseRequestHead");
    if (!optOutcome) {
        return;
    }
    const ParseOutcome &outcome = *optOutcome;
    Check(res, outcome.m_nConsumed <= vInput.size(), "m_nConsumed 超过输入长度");
    if (!outcome.m_bComplete) {
        res.m_bPrimaryAccepted = false;
        Check(res, outcome.m_bBadRequest || outcome.m_strError == "请求头未结束",
              "未完成解析既未标记 bad request 也没有“未结束”说明");
        Check(res, outcome.m_nStatus >= 400 && outcome.m_nStatus < 600,
              "错误状态码不在 4xx/5xx");
        ++res.m_nRejected;
        return;
    }
    res.m_bPrimaryAccepted = outcome.m_bBadRequest ? false : true;
    Check(res, !outcome.m_bBadRequest, "m_bComplete 与 m_bBadRequest 同时为真");
    ++res.m_nAccepted;

    // 请求行。
    Check(res, !request.m_strMethod.empty() && !request.m_strTarget.empty(),
          "完整请求缺少方法或目标");
    Check(res, request.m_strVersion == "HTTP/1.1" || request.m_strVersion == "HTTP/1.0",
          "完整请求的 HTTP 版本不受支持");
    Check(res, RefIsToken(request.m_strMethod), "方法包含非 token 字符");
    Check(res, request.m_strTarget.size() <= 4096, "request-target 超过 4096 字节仍然通过");

    // 路径：只允许 API 路径字符集，且不得因解码引入结构歧义。
    Check(res, !request.m_strPath.empty() && request.m_strPath.front() == '/',
          "路径不以 / 开头");
    Check(res, request.m_strPath.find("//") == std::string::npos, "路径包含 //");
    for (char cChar : request.m_strPath) {
        const unsigned char byByte = static_cast<unsigned char>(cChar);
        if (byByte < 0x20 || byByte == 0x7F || cChar == '\\' || cChar == '?' || cChar == '#') {
            Check(res, false, "路径包含非法字符");
            break;
        }
    }
    Check(res, sp::isValidUtf8(request.m_strPath), "路径不是合法 UTF-8");
    Check(res, !RefHasDotSegment(request.m_strPath), "路径包含 . 或 .. 段");
    Check(res, request.m_strPath.size() == 1 || request.m_strPath.back() != '/',
          "路径以斜杠结尾");
    // 编码的斜杠/反斜杠必须在解码前拒绝（否则 %2f 会改变路由段结构）。
    Check(res, !RefContainsEncodedSeparator(request.m_strTarget),
          "编码斜杠/反斜杠出现在被接受的 request-target 里");
    // 重新解码同一原始路径必须得到同一结果（路径解码是纯函数）。
    const size_t nQuestion = request.m_strTarget.find('?');
    const std::string_view vRawPath =
        nQuestion == std::string::npos ? std::string_view(request.m_strTarget)
                                       : std::string_view(request.m_strTarget).substr(0, nQuestion);
    std::string strDecoded;
    auto optDecoded = TryCallValue(
        res, [&] { return decodeApiPath(vRawPath, strDecoded); }, "decodeApiPath");
    if (optDecoded) {
        Check(res, *optDecoded, "被接受请求的原始路径再次解码失败");
        if (*optDecoded) {
            Check(res, strDecoded == request.m_strPath, "路径解码不确定");
        }
    }

    // 请求头。
    Check(res, request.m_vHeaders.size() <= 128, "请求头数量超过 128 仍然通过");
    size_t nOracleChecks = 0;
    for (const auto &[strName, strValue] : request.m_vHeaders) {
        Check(res, !strName.empty() && RefIsToken(strName), "请求头名称不是 token");
        Check(res, strName == LowerAscii(strName), "请求头名称未小写化");
        Check(res, strValue.size() <= 8192, "请求头值超过 8192 字节仍然通过");
        for (char cChar : strValue) {
            const unsigned char byByte = static_cast<unsigned char>(cChar);
            if (byByte != '\t' && (byByte < 0x20 || byByte == 0x7F)) {
                Check(res, false, "请求头值包含控制字符");
                break;
            }
        }
        if (nOracleChecks < kMaxHeaderOracleChecks &&
            strName != "cookie" && strName != "content-length") {
            ++nOracleChecks;
            Check(res, request.joinedHeader(strName).value_or(std::string()) ==
                            JoinHeaderValues(request, strName),
                  "joinedHeader 与字段合并语义不一致: " + strName);
        }
    }
    Check(res, !request.joinedHeader("x-sp-fuzz-absent").has_value(),
          "不存在的头 joinedHeader 不是 nullopt");
    Check(res, !request.hasHeader("x-sp-fuzz-absent"), "不存在的头 hasHeader 为真");
    Check(res, request.headerOr("x-sp-fuzz-absent", "fallback") == "fallback",
          "headerOr 默认值失效");

    // Transfer-Encoding 一律拒绝（不支持分块传输）。
    Check(res, !request.hasHeader("transfer-encoding"), "带 Transfer-Encoding 的请求被接受");

    // Content-Length：重复冲突必须拒绝；否则长度/正文标记必须与严格十进制解析一致。
    std::vector<std::string_view> vLengths;
    for (const auto &[strName, strValue] : request.m_vHeaders) {
        if (strName == "content-length") {
            vLengths.push_back(TrimSpTab(strValue));
        }
    }
    if (vLengths.empty()) {
        Check(res, request.m_u64ContentLength == 0 && !request.m_bHasBody,
              "无 Content-Length 却带长度或正文标记");
    } else {
        const bool bAllEqual = std::all_of(
            vLengths.begin(), vLengths.end(),
            [&](std::string_view vValue) { return vValue == vLengths.front(); });
        if (!bAllEqual) {
            Fail(res, "重复且值冲突的 Content-Length 被接受");
        } else if (vLengths.front().empty()) {
            Check(res, request.m_u64ContentLength == 0 && !request.m_bHasBody,
                  "空 Content-Length 却带长度或正文标记");
        } else {
            uint64_t u64Ref = 0;
            if (!RefParseUint64(vLengths.front(), u64Ref)) {
                Fail(res, "非法 Content-Length 被接受: " + std::string(vLengths.front()));
            } else {
                Check(res, request.m_u64ContentLength == u64Ref,
                      "Content-Length 与严格十进制解析不一致");
                Check(res, request.m_bHasBody == (u64Ref > 0),
                      "m_bHasBody 与 Content-Length 不一致");
            }
        }
    }

    // 查询串：与参考切分逐项比对（顺序 = key 升序、等价 key 保持出现顺序）。
    if (!request.m_strQuery.empty()) {
        auto optParams = TryCallValue(
            res, [&] { return request.queryParams(); }, "queryParams");
        std::vector<std::pair<std::string, std::string>> vRef;
        const bool bRefOk = RefQueryParams(request.m_strQuery, vRef);
        if (optParams) {
            Check(res, bRefOk, "queryParams 接受了参考实现判定为非法的百分号编码");
            if (bRefOk) {
                const std::vector<std::pair<std::string, std::string>> vActual(optParams->begin(),
                                                                               optParams->end());
                Check(res, vActual == vRef, "queryParams 与参考实现不一致");
                // queryValue 取该键第一次出现的值。
                bool bFirst = true;
                std::string strLastKey;
                for (const auto &[strKey, strValue] : vRef) {
                    if (!bFirst && strKey == strLastKey) {
                        continue;
                    }
                    bFirst = false;
                    strLastKey = strKey;
                    Check(res, request.queryValue(strKey).value_or(std::string("\x01")) ==
                                    strValue,
                          "queryValue 未返回该键第一次出现的值: " + strKey);
                }
            }
        } else {
            Check(res, !bRefOk, "queryParams 拒绝了参考实现判定为合法的查询串");
        }
    } else {
        Check(res, request.queryParams().empty(), "空查询串却解析出参数");
    }

    // Cookie：cookieCount 与参考切分一致；cookieValue 返回第一个带值的同名项。
    if (const std::string *pCookie = request.findHeader("cookie")) {
        const std::vector<RefCookiePair> vPairs = RefCookiePairs(*pCookie);
        std::map<std::string, int> mapCounts;
        for (const RefCookiePair &pair : vPairs) {
            ++mapCounts[pair.m_strName];
        }
        for (const auto &[strName, nCount] : mapCounts) {
            Check(res, request.cookieCount(strName) == nCount,
                  "cookieCount 与参考切分不一致: " + strName);
            std::optional<std::string> optExpected;
            for (const RefCookiePair &pair : vPairs) {
                if (pair.m_bHasValue && pair.m_strName == strName) {
                    optExpected = pair.m_strValue;
                    break;
                }
            }
            const std::optional<std::string> optActual = request.cookieValue(strName);
            if (optExpected.has_value()) {
                Check(res, optActual.value_or(std::string("\x01")) == *optExpected,
                      "cookieValue 与参考切分不一致: " + strName);
            } else {
                Check(res, !optActual.has_value(), "无值 Cookie 被 cookieValue 返回: " + strName);
            }
        }
        Check(res, request.cookieCount("x-sp-fuzz-absent") == 0, "不存在的 Cookie 计数非零");
        Check(res, !request.cookieValue("x-sp-fuzz-absent").has_value(),
              "不存在的 Cookie 取到了值");
    }
}

// ===========================================================================
// 目标 2：Range / 条件请求
// ===========================================================================

struct RangeArgs {
    uint64_t m_u64Size = 0;
    std::string m_strRange;
    std::string m_strIfNoneMatch;
    std::string m_strIfRange;
    std::string m_strEtag;
    bool m_bIgnoreRange = false;
};

RangeArgs ParseRangeArgs(std::string_view vInput) {
    const std::vector<std::string_view> vFields = SplitFields(vInput, 6);
    RangeArgs args;
    args.m_u64Size = SizeFieldOrDerived(vFields[0], vInput);
    if (vFields.size() > 1) {
        args.m_strRange = std::string(vFields[1]);
    }
    if (vFields.size() > 2) {
        args.m_strIfNoneMatch = std::string(vFields[2]);
    }
    if (vFields.size() > 3) {
        args.m_strIfRange = std::string(vFields[3]);
    }
    if (vFields.size() > 4) {
        args.m_strEtag = std::string(vFields[4]);
    }
    args.m_bIgnoreRange = vFields.size() > 5 && !vFields[5].empty();
    return args;
}

void RunHttpRange(std::string_view vInput, RunResult &res) {
    const RangeArgs args = ParseRangeArgs(vInput);

    ByteRange range;
    bool bRangeAccepted = true;
    std::optional<Error> optRangeError;
    try {
        range = parseRange(args.m_strRange, args.m_u64Size);
    } catch (const Error &errorSp) {
        ++res.m_nRejected;
        bRangeAccepted = false;
        optRangeError = errorSp;
    } catch (const std::exception &errorStd) {
        ++res.m_nOtherExceptions;
        Fail(res, std::string("parseRange 抛出非 sp::Error 异常: ") + errorStd.what());
        return;
    } catch (...) {
        ++res.m_nOtherExceptions;
        Fail(res, "parseRange 抛出未知类型异常");
        return;
    }
    res.m_bPrimaryAccepted = bRangeAccepted;

    // Range 解析的边界契约。
    if (bRangeAccepted) {
        ++res.m_nAccepted;
        Check(res, args.m_strRange.empty() == !range.m_bPartial,
              "非空 Range 头必须产生部分范围，空头必须产生完整范围");
        if (range.m_bPartial) {
            Check(res, args.m_u64Size > 0, "零字节文件返回了部分范围");
            Check(res, range.m_u64Start < args.m_u64Size, "部分范围起点越界");
            Check(res, range.m_u64Length > 0, "部分范围长度为零");
            Check(res, range.m_u64Length <= args.m_u64Size - range.m_u64Start,
                  "部分范围越界");
        } else {
            Check(res, range.m_u64Start == 0 && range.m_u64Length == args.m_u64Size,
                  "完整范围必须覆盖 [0, size)");
        }
        Check(res, args.m_strRange.find(',') == std::string::npos, "多区间 Range 被接受");
        Check(res, args.m_u64Size > 0 || args.m_strRange.empty(),
              "零字节文件接受了非空 Range");
    } else if (optRangeError.has_value()) {
        Check(res, optRangeError->m_nStatus == 416 &&
                        optRangeError->m_strCode == "range_not_satisfiable",
              "parseRange 拒绝码不是 416 range_not_satisfiable");
        Check(res, optRangeError->m_optHeader.has_value(), "416 缺少 Content-Range 头");
        if (optRangeError->m_optHeader.has_value()) {
            Check(res, optRangeError->m_optHeader->first == "Content-Range",
                  "416 附加头名不是 Content-Range");
            Check(res, optRangeError->m_optHeader->second ==
                            "bytes */" + std::to_string(args.m_u64Size),
                  "416 的 Content-Range 值格式错误");
        }
    }

    // ETag / If-Range 的参考核对。
    Check(res, sp::etagMatches(args.m_strIfNoneMatch, args.m_strEtag) ==
                    RefEtagMatches(args.m_strIfNoneMatch, args.m_strEtag),
          "etagMatches 与参考实现不一致");
    const bool bInmMatches =
        !args.m_strIfNoneMatch.empty() && RefEtagMatches(args.m_strIfNoneMatch, args.m_strEtag);
    // Range 是否会被真正执行：If-None-Match 未命中、非 HEAD、Range 非空、If-Range 放行。
    const bool bReachRange = !bInmMatches && !args.m_bIgnoreRange && !args.m_strRange.empty() &&
                             (args.m_strIfRange.empty() ||
                              RefIfRangeMatches(args.m_strIfRange, args.m_strEtag));

    BlobResponsePlan plan;
    bool bPlanOk = true;
    std::optional<Error> optPlanError;
    try {
        plan = planBlobResponse(args.m_strIfNoneMatch, args.m_strRange, args.m_strIfRange,
                                args.m_u64Size, args.m_strEtag, args.m_bIgnoreRange);
    } catch (const Error &errorSp) {
        ++res.m_nRejected;
        bPlanOk = false;
        optPlanError = errorSp;
    } catch (const std::exception &errorStd) {
        ++res.m_nOtherExceptions;
        Fail(res, std::string("planBlobResponse 抛出非 sp::Error 异常: ") + errorStd.what());
        return;
    } catch (...) {
        ++res.m_nOtherExceptions;
        Fail(res, "planBlobResponse 抛出未知类型异常");
        return;
    }

    if (bInmMatches) {
        Check(res, bPlanOk && plan.m_eResult == ConditionalResult::kNotModified,
              "If-None-Match 命中却未给出 304 计划");
    }
    if (args.m_bIgnoreRange && bPlanOk && !bInmMatches) {
        Check(res, plan.m_eResult == ConditionalResult::kFull, "HEAD(ignoreRange) 计划不是完整响应");
        Check(res, plan.m_u64Offset == 0 && plan.m_u64Length == args.m_u64Size,
              "HEAD(ignoreRange) 计划覆盖范围错误");
    }
    if (bPlanOk) {
        switch (plan.m_eResult) {
            case ConditionalResult::kNotModified:
                Check(res, plan.m_u64Offset == 0 && plan.m_u64Length == 0,
                      "304 计划不应带正文范围");
                Check(res, bInmMatches, "304 计划但 If-None-Match 并未命中");
                break;
            case ConditionalResult::kFull:
                Check(res, plan.m_u64Offset == 0 && plan.m_u64Length == args.m_u64Size,
                      "完整响应计划覆盖范围错误");
                break;
            case ConditionalResult::kPartial:
                Check(res, bRangeAccepted && range.m_bPartial,
                      "部分响应计划但 Range 未被接受");
                if (bRangeAccepted && range.m_bPartial) {
                    Check(res, plan.m_u64Offset == range.m_u64Start,
                          "部分响应起点与 parseRange 不一致");
                    Check(res, plan.m_u64Length == range.m_u64Length,
                          "部分响应长度与 parseRange 不一致");
                }
                break;
            default:
                Check(res, false, "未知的响应计划枚举值");
                break;
        }
    }
    if (bReachRange) {
        Check(res, bPlanOk == bRangeAccepted,
              "planBlobResponse 与 parseRange 对同一 Range 的接受性不一致");
        if (!bPlanOk && optPlanError.has_value()) {
            Check(res, optPlanError->m_nStatus == 416, "planBlobResponse 拒绝码不是 416");
        }
    }
}

// ===========================================================================
// 目标 3：manifest 路径 / ID / 十进制解析 / UTF-8
// ===========================================================================

// 检查“接受”时必须成立的路径必要不变量（与参考实现相互独立）。
void CheckAcceptedPath(RunResult &res, const std::string &strPath) {
    Check(res, !strPath.empty(), "接受空路径");
    Check(res, strPath.front() != '/' && strPath.back() != '/', "接受以斜杠开头/结尾的路径");
    Check(res, strPath.size() <= 1024, "接受超过 1024 字节的路径");
    Check(res, strPath.find('\\') == std::string::npos, "接受含反斜杠的路径");
    Check(res, strPath.find(':') == std::string::npos, "接受含冒号的路径");
    Check(res, !RefHasDotSegment(strPath), "接受含 . 或 .. 路径段的路径");
    Check(res, sp::isValidUtf8(strPath), "接受非法 UTF-8 路径");
    for (char cChar : strPath) {
        const unsigned char byByte = static_cast<unsigned char>(cChar);
        if (byByte < 0x20 || byByte == 0x7F) {
            Check(res, false, "接受含控制字符的路径");
            break;
        }
    }
    for (size_t nStart = 0; nStart <= strPath.size();) {
        const size_t nSlash = strPath.find('/', nStart);
        const std::string_view vSegment =
            std::string_view(strPath).substr(nStart, nSlash == std::string::npos
                                                       ? std::string_view::npos
                                                       : nSlash - nStart);
        if (vSegment.empty()) {
            Check(res, false, "接受含空路径段的路径");
            break;
        }
        if (nSlash == std::string::npos) {
            break;
        }
        nStart = nSlash + 1;
    }
}

void RunManifestPath(std::string_view vInput, RunResult &res) {
    std::vector<std::string> vLines = SplitLines(vInput, kMaxLines);
    if (vLines.empty()) {
        vLines.emplace_back();
    }

    for (size_t nLine = 0; nLine < vLines.size(); ++nLine) {
        const std::string &strLine = vLines[nLine];
        const bool bRefPath = RefManifestPath(strLine);

        // validateManifestPath：与参考实现双向核对。
        const bool bPathAccepted = TryRun(
            res, [&] { validateManifestPath(strLine); }, "validateManifestPath")
            ? true
            : false;
        if (nLine == 0) {
            res.m_bPrimaryAccepted = bPathAccepted;
        }
        Check(res, bPathAccepted == bRefPath,
              "validateManifestPath 与参考实现判定不一致: " + Preview(strLine));
        if (bPathAccepted) {
            ++res.m_nAccepted;
            CheckAcceptedPath(res, strLine);
        }

        // validateId / validateHash：严格小写十六进制定长。
        const bool bIdAccepted = TryRun(res, [&] { validateId(strLine); }, "validateId");
        Check(res, bIdAccepted == RefIsHexLower(strLine, 32),
              "validateId 与参考实现不一致: " + Preview(strLine));
        const bool bHashAccepted = TryRun(res, [&] { validateHash(strLine); }, "validateHash");
        Check(res, bHashAccepted == RefIsHexLower(strLine, 64),
              "validateHash 与参考实现不一致: " + Preview(strLine));

        // Idempotency-Key / X-Request-Id。
        const bool bKeyAccepted = TryRun(res, [&] { validateIdempotencyKey(strLine); },
                                         "validateIdempotencyKey");
        Check(res, bKeyAccepted ==
                        (!strLine.empty() && strLine.size() <= 128 &&
                         RefIsPrintableAscii(strLine)),
              "validateIdempotencyKey 与参考实现不一致");
        Check(res, isValidRequestId(strLine) ==
                        (!strLine.empty() && strLine.size() <= 64 &&
                         RefIsPrintableAscii(strLine)),
              "isValidRequestId 与参考实现不一致");

        // 非负/正整数解析：长度、字符集与溢出边界。
        uint64_t u64RefValue = 0;
        const bool bUintRef = !strLine.empty() && strLine.size() <= 20 &&
                              RefParseUint64(strLine, u64RefValue);
        const bool bUintAccepted = TryRun(res, [&] { (void)parseUint64(strLine, "fuzz"); },
                                          "parseUint64");
        Check(res, bUintAccepted == bUintRef, "parseUint64 与参考实现不一致: " + Preview(strLine));
        const bool bPositiveRef = bUintRef && u64RefValue > 0;
        const bool bPositiveAccepted =
            TryRun(res, [&] { (void)parsePositiveUint64(strLine, "fuzz"); },
                   "parsePositiveUint64");
        Check(res, bPositiveAccepted == bPositiveRef,
              "parsePositiveUint64 与参考实现不一致: " + Preview(strLine));

        // HTTP 溢写文件名：严格 body-[0-9a-f]{32}.tmp。
        const bool bSpillRef = strLine.size() == 41 && strLine.starts_with("body-") &&
                               strLine.ends_with(".tmp") &&
                               RefIsHexLower(std::string_view(strLine).substr(5, 32), 32);
        Check(res, isHttpSpillFileName(strLine) == bSpillRef,
              "isHttpSpillFileName 与参考实现不一致: " + Preview(strLine));

        // 文本字段：长度上限 + UTF-8（两个不同上限验证边界）。
        Check(res, TryRun(res, [&] { validateText(strLine, 64, "fuzz"); }, "validateText(64)") ==
                        (strLine.size() <= 64 && RefIsValidUtf8(strLine)),
              "validateText(64) 与参考实现不一致");
        Check(res, TryRun(res, [&] { validateText(strLine, 1024, "fuzz"); },
                          "validateText(1024)") ==
                        (strLine.size() <= 1024 && RefIsValidUtf8(strLine)),
              "validateText(1024) 与参考实现不一致");

        // 两套 UTF-8 实现必须同结论（pathcheck 与 textutil 是独立代码）。
        const bool bUtf8PathCheck = sp::isValidUtf8(strLine);
        std::string strUtf8Error;
        const bool bUtf8TextCheck = sp::validUtf8(strLine, strUtf8Error);
        Check(res, bUtf8PathCheck == bUtf8TextCheck, "两套 UTF-8 校验实现结论不一致");
        Check(res, bUtf8PathCheck == RefIsValidUtf8(strLine), "UTF-8 校验与参考实现不一致");
        if (bUtf8PathCheck) {
            size_t nNonContinuation = 0;
            for (char cChar : strLine) {
                if ((static_cast<unsigned char>(cChar) & 0xC0) != 0x80) {
                    ++nNonContinuation;
                }
            }
            Check(res, sp::utf8ScalarCount(strLine) == nNonContinuation,
                  "utf8ScalarCount 与合法 UTF-8 的字节结构不一致");
        }
    }

    // 集合校验：只做重复与前缀冲突（不重复做单条语法校验），与参考实现双向核对。
    const bool bSetAccepted =
        TryRun(res, [&] { validateManifestPathSet(vLines); }, "validateManifestPathSet");
    Check(res, bSetAccepted == RefManifestPathSet(vLines),
          "validateManifestPathSet 与参考实现判定不一致");
    if (!bSetAccepted) {
        // 拒绝原因只能是 invalid_manifest（422）——单独取一次错误做码校验。
        const std::optional<Error> optSetError = TryCallError(
            res, [&] { validateManifestPathSet(vLines); }, "validateManifestPathSet#code");
        if (optSetError.has_value()) {
            Check(res, optSetError->m_nStatus == 422 && optSetError->m_strCode == "invalid_manifest",
                  "validateManifestPathSet 拒绝码不是 422 invalid_manifest");
        }
    }
}

// ===========================================================================
// 目标 4：manifest JSON（严格解析 / 字段白名单 / 规范化 / 摘要 / 数据集根）
// ===========================================================================

void RunManifestJson(std::string_view vInput, RunResult &res) {
    auto optJson = TryCallValue(
        res, [&] { return parseJsonStrict(vInput, "fuzz manifest"); }, "parseJsonStrict");
    res.m_bPrimaryAccepted = optJson.has_value();
    if (!optJson) {
        return;
    }
    res.m_nAccepted += 1;
    const Json &jsDocument = *optJson;

    // 序列化幂等：dump → 严格解析 → dump 必须逐字节相同。
    auto optDump = TryCallValue(res, [&] { return dumpJson(jsDocument); }, "dumpJson");
    if (optDump.has_value()) {
        auto optReparsed = TryCallValue(
            res, [&] { return parseJsonStrict(*optDump, "dump roundtrip"); },
            "parseJsonStrict(dump)");
        if (optReparsed.has_value()) {
            Check(res, dumpJson(*optReparsed) == *optDump, "JSON dump/parse 不幂等");
            Check(res, *optReparsed == jsDocument, "JSON dump/parse 改变了值");
        }
    }

    // 规范形式幂等 + 摘要形状。
    auto optCanonical =
        TryCallValue(res, [&] { return canonicalJson(jsDocument); }, "canonicalJson");
    if (optCanonical.has_value()) {
        auto optCanonicalJson = TryCallValue(
            res, [&] { return parseJsonStrict(*optCanonical, "canonical roundtrip"); },
            "parseJsonStrict(canonical)");
        if (optCanonicalJson.has_value()) {
            auto optCanonicalAgain = TryCallValue(
                res, [&] { return canonicalJson(*optCanonicalJson); }, "canonicalJson#2");
            if (optCanonicalAgain.has_value()) {
                Check(res, *optCanonicalAgain == *optCanonical, "canonicalJson 不幂等");
            }
        }
        auto optDigest = TryCallValue(
            res, [&] { return jsonDigest(jsDocument); }, "jsonDigest");
        if (optDigest.has_value()) {
            Check(res, RefIsHexLower(*optDigest, 64), "jsonDigest 不是 64 位小写十六进制");
        }
    }

    // 字段白名单：未知字段与缺失必填都必须拒绝（与参考实现双向核对）。
    static const std::vector<std::string> kAllowed = {"entries", "name", "version", "digest"};
    static const std::vector<std::string> kRequired = {"entries"};
    if (jsDocument.is_object()) {
        bool bRefOk = true;
        for (auto iter = jsDocument.begin(); iter != jsDocument.end(); ++iter) {
            if (std::find(kAllowed.begin(), kAllowed.end(), iter.key()) == kAllowed.end()) {
                bRefOk = false;
            }
        }
        for (const std::string &strKey : kRequired) {
            if (!jsDocument.contains(strKey)) {
                bRefOk = false;
            }
        }
        const std::optional<Error> optFieldError = TryCallError(
            res, [&] { checkFields(jsDocument, kAllowed, kRequired, "manifest"); }, "checkFields");
        Check(res, !optFieldError.has_value() == bRefOk, "checkFields 与参考判定不一致");
        if (optFieldError.has_value()) {
            Check(res, optFieldError->m_nStatus == 400, "checkFields 拒绝码不是 400");
        }
        // requireString / requireUint64 的拒绝路径（缺失/类型不符）。
        const std::optional<Error> optStringError = TryCallError(
            res,
            [&] {
                (void)requireString(jsDocument, "name", 64, "manifest");
            },
            "requireString");
        const bool bStringRefOk = SafeString(jsDocument, "name").has_value() &&
                                  SafeString(jsDocument, "name")->size() <= 64;
        Check(res, !optStringError.has_value() == bStringRefOk, "requireString 与参考判定不一致");
        const std::optional<Error> optUintError = TryCallError(
            res,
            [&] {
                (void)requireUint64(jsDocument, "version", "manifest");
            },
            "requireUint64");
        bool bUintRefOk = false;
        if (jsDocument.contains("version")) {
            bUintRefOk = jsDocument["version"].is_number_unsigned() ||
                         (jsDocument["version"].is_number_integer() &&
                          jsDocument["version"].get<int64_t>() >= 0);
        }
        Check(res, !optUintError.has_value() == bUintRefOk, "requireUint64 与参考判定不一致");
    }

    // entries 语义（manifest 的 P0 校验面）。
    if (!jsDocument.is_object() || !jsDocument.contains("entries") ||
        !jsDocument["entries"].is_array()) {
        return;
    }
    const Json &jsEntries = jsDocument["entries"];
    static const std::vector<std::string> kEntryAllowed = {"path", "blob_id", "role", "size",
                                                           "digest"};
    static const std::vector<std::string> kEntryRequired = {"path"};
    const size_t nEntries = std::min<size_t>(jsEntries.size(), kMaxEntries);
    for (size_t nIndex = 0; nIndex < nEntries; ++nIndex) {
        const Json &jsEntry = jsEntries[nIndex];
        bool bEntryRefOk = jsEntry.is_object();
        if (jsEntry.is_object()) {
            for (auto iter = jsEntry.begin(); iter != jsEntry.end(); ++iter) {
                if (std::find(kEntryAllowed.begin(), kEntryAllowed.end(), iter.key()) ==
                    kEntryAllowed.end()) {
                    bEntryRefOk = false;
                }
            }
            if (!jsEntry.contains("path")) {
                bEntryRefOk = false;
            }
        }
        const std::optional<Error> optEntryError = TryCallError(
            res,
            [&] { checkFields(jsEntry, kEntryAllowed, kEntryRequired, "entry"); },
            "checkFields(entry)");
        Check(res, !optEntryError.has_value() == bEntryRefOk,
              "entry 字段白名单判定与参考不一致");
        const std::optional<std::string> optPath = SafeString(jsEntry, "path");
        if (optPath.has_value()) {
            const bool bPathAccepted =
                TryRun(res, [&] { validateManifestPath(*optPath); }, "entry.path");
            Check(res, bPathAccepted == RefManifestPath(*optPath),
                  "entry.path 判定与参考实现不一致: " + Preview(*optPath));
        }
        const std::optional<std::string> optBlob = SafeString(jsEntry, "blob_id");
        if (optBlob.has_value()) {
            const bool bBlobAccepted =
                TryRun(res, [&] { validateHash(*optBlob); }, "entry.blob_id");
            Check(res, bBlobAccepted == RefIsHexLower(*optBlob, 64),
                  "entry.blob_id 判定与参考实现不一致");
        }
    }

    // LeRobot v3 数据集根：成功时返回的根必须真的来自某条 raw 条目。
    auto optDetect = TryCallValue(
        res,
        [&] {
            std::string strRoot;
            std::string strReason;
            const bool bOk = detectLeRobotV3DatasetRoot(jsEntries, strRoot, strReason);
            return std::make_pair(bOk, bOk ? strRoot : strReason);
        },
        "detectLeRobotV3DatasetRoot", false);
    if (optDetect.has_value() && optDetect->first) {
        bool bSelfConsistent = false;
        for (const Json &jsEntry : jsEntries) {
            const std::optional<std::string> optPath = SafeString(jsEntry, "path");
            const std::optional<std::string> optRole = SafeString(jsEntry, "role");
            if (!optPath.has_value() || !optRole.has_value() || *optRole != "raw") {
                continue;
            }
            if (*optPath == optDetect->second + "meta/info.json") {
                bSelfConsistent = true;
                break;
            }
        }
        Check(res, bSelfConsistent, "detectLeRobotV3DatasetRoot 返回的根与 entries 不自洽");
    }

    // raw 映射摘要必须确定且形状正确。
    auto optRawDigest = TryCallValue(
        res, [&] { return rawMappingDigest(jsEntries); }, "rawMappingDigest", false);
    if (optRawDigest.has_value()) {
        Check(res, RefIsHexLower(*optRawDigest, 64), "rawMappingDigest 不是 64 位小写十六进制");
        auto optRawDigest2 = TryCallValue(
            res, [&] { return rawMappingDigest(jsEntries); }, "rawMappingDigest#2", false);
        if (optRawDigest2.has_value()) {
            Check(res, *optRawDigest2 == *optRawDigest, "rawMappingDigest 不确定");
        }
    }

    // 条目净数量：结果必须落在 [1, entries+1]，且与参考公式一致（全部 path 为字符串时）。
    std::string strPathV2;
    if (nEntries > 0) {
        strPathV2 = SafeString(jsEntries[0], "path").value_or("v2/episode-000001.jsonl");
    }
    const std::string strLegacyV1 =
        nEntries > 1 ? SafeString(jsEntries[1], "path").value_or(std::string()) : std::string();
    auto optCount = TryCallValue(
        res,
        [&] { return annotationRequiredEntryCount(jsEntries, strPathV2, strLegacyV1); },
        "annotationRequiredEntryCount", false);
    if (optCount.has_value()) {
        Check(res, *optCount >= 1 && *optCount <= jsEntries.size() + 1,
              "annotationRequiredEntryCount 越界");
        bool bComparable = jsEntries.size() <= kMaxEntries;
        std::size_t nRemoved = 0;
        for (const Json &jsEntry : jsEntries) {
            const std::optional<std::string> optPath = SafeString(jsEntry, "path");
            if (!optPath.has_value()) {
                bComparable = false;
                break;
            }
            if (*optPath == strPathV2 || (!strLegacyV1.empty() && *optPath == strLegacyV1)) {
                ++nRemoved;
            }
        }
        if (bComparable) {
            nRemoved = std::min(nRemoved, jsEntries.size());
            Check(res, *optCount == jsEntries.size() + 1 - nRemoved,
                  "annotationRequiredEntryCount 与参考公式不一致");
        }
    }
}

// ===========================================================================
// 目标 5：annotation JSONL / 事件 / episode / review / labels
// ===========================================================================

void RunAnnotationJson(std::string_view vInput, RunResult &res) {
    const std::vector<std::string_view> vFields = SplitFields(vInput, 3);
    const uint64_t u64Duration = SizeFieldOrDerived(vFields[0], vInput);

    // ---- (a) 已发布 JSONL 的解析 + 往返 ----
    auto optDoc = TryCallValue(
        res, [&] { return parseAnnotationJsonl(std::string(vInput)); }, "parseAnnotationJsonl", false);
    res.m_bPrimaryAccepted = optDoc.has_value();
    if (optDoc.has_value()) {
        ++res.m_nAccepted;
        const AnnotationJsonlDoc &doc = *optDoc;
        // 解析出的文档再走一遍语义校验：坏数据只能被判 false，不能抛异常。
        auto optDocValid = TryCallValue(
            res,
            [&] {
                std::string strError;
                return validateAnnotationEvents(doc.m_jsEvents, u64Duration, 256, 1024,
                                                strError);
            },
            "validateAnnotationEvents(parsed)");
        auto optEpisodeValid = TryCallValue(
            res,
            [&] {
                std::string strError;
                return validateAnnotationEpisode(doc.m_jsEpisode, u64Duration, strError);
            },
            "validateAnnotationEpisode(parsed)");

        if (optDocValid.has_value() && *optDocValid && optEpisodeValid.value_or(false)) {
            std::map<std::string, std::string> mapLabelNames;
            for (const Json &jsEvent : doc.m_jsEvents) {
                const std::optional<std::string> optLabelId = SafeString(jsEvent, "label_id");
                if (!optLabelId.has_value()) {
                    continue;
                }
                const std::string strName =
                    SafeString(jsEvent, "label_name").value_or(std::string());
                mapLabelNames[*optLabelId] = strName.empty() ? "label" : strName;
            }
            auto optSerialized = TryCallValue(
                res,
                [&] {
                    std::string strOut;
                    std::string strError;
                    const bool bOk = serializeAnnotationJsonl(7, doc.m_jsEpisode, doc.m_jsEvents,
                                                              mapLabelNames, strOut, strError);
                    return std::make_pair(bOk, bOk ? strOut : strError);
                },
                "serializeAnnotationJsonl");
            if (optSerialized.has_value() && optSerialized->first) {
                const std::string &strFirst = optSerialized->second;
                auto optDoc2 = TryCallValue(
                    res, [&] { return parseAnnotationJsonl(strFirst); }, "reparse(jsonl)", false);
                if (optDoc2.has_value()) {
                    Check(res, optDoc2->m_bHasEpisodeRecord, "序列化后缺少 v2 episode 首行");
                    Check(res, optDoc2->m_jsEvents.size() == doc.m_jsEvents.size(),
                          "JSONL 往返后事件数量变化");
                    std::map<std::string, std::string> mapNames2;
                    for (const Json &jsEvent : optDoc2->m_jsEvents) {
                        const std::optional<std::string> optLabelId =
                            SafeString(jsEvent, "label_id");
                        if (optLabelId.has_value()) {
                            mapNames2[*optLabelId] =
                                SafeString(jsEvent, "label_name").value_or("label");
                        }
                    }
                    auto optSerialized2 = TryCallValue(
                        res,
                        [&] {
                            std::string strOut;
                            std::string strError;
                            const bool bOk = serializeAnnotationJsonl(
                                7, optDoc2->m_jsEpisode, optDoc2->m_jsEvents, mapNames2, strOut,
                                strError);
                            return std::make_pair(bOk, bOk ? strOut : strError);
                        },
                        "serializeAnnotationJsonl#2");
                    if (optSerialized2.has_value() && optSerialized2->first) {
                        Check(res, optSerialized2->second == strFirst, "JSONL 序列化不幂等");
                    }
                }
            }
        }
    }

    // ---- (b) 分帧后的语义校验：第 2 字段是 JSON 载荷 ----
    if (vFields.size() < 2 || vFields[1].empty()) {
        return;
    }
    auto optPayload = TryCallValue(
        res, [&] { return parseJsonStrict(vFields[1], "annotation payload"); },
        "parseJsonStrict(payload)");
    if (!optPayload.has_value()) {
        return;
    }
    const Json &jsPayload = *optPayload;

    // 上限从第 3 字段派生：小上限值更容易命中边界分支。
    int nMaxEvents = 256;
    size_t nMaxNoteBytes = 1024;
    if (vFields.size() > 2 && !vFields[2].empty()) {
        nMaxEvents = static_cast<int>(SizeFieldOrDerived(vFields[2], vFields[2]) % 9U);
        nMaxNoteBytes =
            static_cast<size_t>(SizeFieldOrDerived(vFields[2], vFields[2]) % 65U);
    }

    Json jsEvents = Json::array();
    Json jsEpisode = Json();
    Json jsReview = Json();
    Json jsLabels = Json();
    if (jsPayload.is_array()) {
        jsEvents = jsPayload;
    } else if (jsPayload.is_object()) {
        if (jsPayload.contains("events")) {
            jsEvents = jsPayload["events"];
        }
        if (jsPayload.contains("episode")) {
            jsEpisode = jsPayload["episode"];
        }
        if (jsPayload.contains("review")) {
            jsReview = jsPayload["review"];
        }
        if (jsPayload.contains("labels")) {
            jsLabels = jsPayload["labels"];
        }
        if (!jsPayload.contains("events") && !jsPayload.contains("episode") &&
            !jsPayload.contains("review") && !jsPayload.contains("labels")) {
            jsEpisode = jsPayload;  // 整包就是一条 episode 记录
        }
    }

    // 事件校验：布尔结果 + 上限契约。
    auto optEventsValid = TryCallValue(
        res,
        [&] {
            std::string strError;
            return validateAnnotationEvents(jsEvents, u64Duration, nMaxEvents, nMaxNoteBytes,
                                            strError);
        },
        "validateAnnotationEvents");
    if (optEventsValid.has_value()) {
        Check(res, !(jsEvents.is_array() &&
                     jsEvents.size() > static_cast<size_t>(nMaxEvents) && *optEventsValid),
              "事件数量超过上限却通过校验");
        // 重复检查必须稳定：同一输入两次结论一致。
        auto optEventsValid2 = TryCallValue(
            res,
            [&] {
                std::string strError;
                return validateAnnotationEvents(jsEvents, u64Duration, nMaxEvents, nMaxNoteBytes,
                                                strError);
            },
            "validateAnnotationEvents#2");
        if (optEventsValid2.has_value()) {
            Check(res, *optEventsValid2 == *optEventsValid, "validateAnnotationEvents 结论不稳定");
        }
    }

    // episode 校验：null 必须被接受（旧客户端兼容）。
    auto optEpisodeValid = TryCallValue(
        res,
        [&] {
            std::string strError;
            return validateAnnotationEpisode(jsEpisode, u64Duration, strError);
        },
        "validateAnnotationEpisode");
    if (optEpisodeValid.has_value() && jsEpisode.is_null()) {
        Check(res, *optEpisodeValid, "null episode 必须被接受");
    }

    // review 校验：服务端字段与 ADJUST 缺 adjust_basis 都是硬拒绝规则。
    static const std::array<const char *, 9> kServerFilled = {
        "review_id", "review_seq", "reviewer_id", "annotator_id", "old_annotation_digest",
        "new_annotation_digest", "submission_id", "created_at", "recorded_at"};
    if (jsReview.is_object()) {
        bool bHasServerField = false;
        for (const char *szKey : kServerFilled) {
            if (jsReview.contains(szKey)) {
                bHasServerField = true;
            }
        }
        for (bool bEventDecision : {true, false}) {
            auto optReviewValid = TryCallValue(
                res,
                [&] {
                    std::string strError;
                    return validateAnnotationReview(jsReview, bEventDecision, strError);
                },
                "validateAnnotationReview");
            if (optReviewValid.has_value() && bHasServerField) {
                Check(res, !*optReviewValid, "review 接受了服务端填写字段");
            }
            if (optReviewValid.has_value()) {
                const std::optional<std::string> optDecision = SafeString(jsReview, "decision");
                const std::optional<std::string> optBasis =
                    SafeString(jsReview, "adjust_basis");
                if (bEventDecision && optDecision.has_value() && *optDecision == "ADJUST" &&
                    (!optBasis.has_value() || optBasis->empty())) {
                    Check(res, !*optReviewValid, "ADJUST 缺少 adjust_basis 却通过");
                }
            }
        }
    }

    // 标签校验：非数组必须拒绝；结论必须稳定。
    auto optLabelsValid = TryCallValue(
        res,
        [&] {
            std::string strError;
            return validateAnnotationLabels(jsLabels, nMaxEvents, strError);
        },
        "validateAnnotationLabels");
    if (optLabelsValid.has_value() && !jsLabels.is_array()) {
        Check(res, !*optLabelsValid, "非数组 labels 被接受");
    }

    // 事件合法且 episode 合法 → 序列化必须成功（否则就是“能校验不能写”）。
    if (optEventsValid.value_or(false) && optEpisodeValid.value_or(false)) {
        std::map<std::string, std::string> mapLabelNames;
        for (const Json &jsEvent : jsEvents) {
            const std::optional<std::string> optLabelId = SafeString(jsEvent, "label_id");
            if (optLabelId.has_value()) {
                mapLabelNames[*optLabelId] = "label";
            }
        }
        auto optSerialized = TryCallValue(
            res,
            [&] {
                std::string strOut;
                std::string strError;
                const bool bOk = serializeAnnotationJsonl(3, jsEpisode, jsEvents, mapLabelNames,
                                                          strOut, strError);
                return std::make_pair(bOk, bOk ? strOut : strError);
            },
            "serializeAnnotationJsonl(events)");
        if (optSerialized.has_value()) {
            Check(res, optSerialized->first, "已通过校验的事件序列化失败");
            if (optSerialized->first) {
                auto optReparsed = TryCallValue(
                    res, [&] { return parseAnnotationJsonl(optSerialized->second); },
                    "reparse(serialized)");
                if (optReparsed.has_value()) {
                    Check(res, optReparsed->m_bHasEpisodeRecord, "序列化输出缺少 episode 首行");
                    Check(res, optReparsed->m_jsEvents.size() == jsEvents.size(),
                          "序列化输出的事件数量与输入不一致");
                }
            }
        }
    }

    // ---- (c) 纯字符串工具：路径构造 / v1→v2 前缀 / 失败原因词表 ----
    const std::string strPrefix(vFields.size() > 2 && !vFields[2].empty()
                                    ? vFields[2]
                                    : (vFields.size() > 1 ? std::string(vFields[1]) : std::string()));
    char arrSuffix[64];
    std::snprintf(arrSuffix, sizeof(arrSuffix), "episode-%06llu.jsonl",
                  static_cast<unsigned long long>(u64Duration));
    Check(res, annotationJsonlPath(strPrefix, u64Duration) == strPrefix + arrSuffix,
          "annotationJsonlPath 与参考格式不一致");
    const std::string strV2 = annotationPathPrefixV2(strPrefix);
    if (strPrefix.ends_with("v1/")) {
        Check(res, strV2 == strPrefix.substr(0, strPrefix.size() - 3) + "v2/",
              "annotationPathPrefixV2 未把 v1/ 换成 v2/");
    } else {
        Check(res, strV2 == strPrefix, "annotationPathPrefixV2 改动了非 v1/ 前缀");
    }
    if (!strPrefix.empty()) {
        Check(res, isAnnotationFailureReason(strPrefix) ==
                        RefIsAnnotationFailureReason(strPrefix),
              "isAnnotationFailureReason 与固定词表不一致");
    }
}

// ===========================================================================
// 注册表与 libFuzzer 入口
// ===========================================================================

const std::vector<Target> &TargetTable() {
    static const std::vector<Target> vTargets = {
        {"http_head", "HTTP 请求行/请求头/Content-Length/查询串/Cookie", &RunHttpHead},
        {"http_range", "Range 头解析 + If-None-Match/If-Range 条件请求", &RunHttpRange},
        {"manifest_path", "manifest 路径/ID/哈希/十进制解析/UTF-8 校验", &RunManifestPath},
        {"manifest_json", "严格 JSON 解析 + manifest 字段/条目/摘要校验", &RunManifestJson},
        {"annotation_json", "标注 JSONL 解析/序列化 + 事件/episode/review/labels 校验",
         &RunAnnotationJson},
    };
    return vTargets;
}

const Target *g_pSelected = nullptr;
bool g_bAbortOnViolation = true;
thread_local RunResult t_lastResult;

const Target &CurrentTarget() {
    if (g_pSelected != nullptr) {
        return *g_pSelected;
    }
    if (const char *szEnv = std::getenv("SP_FUZZ_TARGET")) {
        if (const Target *pFound = FindTarget(szEnv)) {
            g_pSelected = pFound;
            return *pFound;
        }
    }
    g_pSelected = &TargetTable().front();
    return *g_pSelected;
}

}  // namespace

const std::vector<Target> &Targets() { return TargetTable(); }

const Target *FindTarget(std::string_view vName) {
    for (const Target &target : TargetTable()) {
        if (vName == target.m_strName) {
            return &target;
        }
    }
    return nullptr;
}

void SelectTarget(const Target &target) { g_pSelected = &target; }

void SetAbortOnViolation(bool bAbort) { g_bAbortOnViolation = bAbort; }

const RunResult &LastResult() { return t_lastResult; }

}  // namespace sp::fuzz

namespace sp::fuzz {

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *pData, size_t nSize) {
    // 超长输入直接忽略：被测解析器是线性的，长输入只浪费时间预算。
    if (pData == nullptr || nSize > kMaxInputBytes) {
        return 0;
    }
    const Target &target = CurrentTarget();
    const std::string_view vInput(reinterpret_cast<const char *>(pData), nSize);
    RunResult res;
    try {
        target.m_fnRun(vInput, res);
    } catch (const std::exception &errorStd) {
        ++res.m_nOtherExceptions;
        Fail(res, std::string("目标抛出未捕获异常: ") + errorStd.what());
    } catch (...) {
        ++res.m_nOtherExceptions;
        Fail(res, "目标抛出未知类型异常");
    }
    t_lastResult = res;
    if (!res.ok()) {
        std::fprintf(stderr, "[fuzz] %s 违反契约: %s\n[fuzz] 输入: %s\n", target.m_strName,
                     res.m_strViolation.c_str(), Preview(vInput).c_str());
        if (g_bAbortOnViolation) {
            std::abort();
        }
        return 1;
    }
    return 0;
}

}  // namespace sp::fuzz
