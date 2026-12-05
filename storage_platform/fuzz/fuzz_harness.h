#pragma once

// 后端解析器的 fuzz / 畸形输入测试接缝。
//
// 设计约束（见 fuzz/README.md）：
//   1. 生产源码一行不改：每个目标只调用 src/common、src/http 已有的公开函数。
//   2. 同一份目标代码服务两种运行方式：
//        - 本仓库默认的 g++ + ASan/UBSan 确定性 corpus/变异驱动（fuzz/fuzz_driver.cpp）；
//        - 未来的 clang/libFuzzer：LLVMFuzzerTestOneInput 就是 libFuzzer 的入口，
//          链接 fuzz/fuzz_targets.cpp + fuzz/fuzz_refs.cpp 即可，不含 main。
//   3. 断言只写“必须成立”的契约，双向核对用独立的参考实现（fuzz/fuzz_refs.cpp）：
//        - 合法输入：边界、上限、字段交叉一致性（例如 Content-Length 与 m_bHasBody、
//          planBlobResponse 与 parseRange、joinedHeader 与字段合并语义）；
//        - 坏输入：只允许以 sp::Error 拒绝（或 nlohmann 的解析/类型异常，容忍并单独
//          计数报告）；其它异常、越界、UB、死循环都算失败。

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/error.h"
#include "common/jsonutil.h"

namespace sp::fuzz {

// 一条 fuzz 输入可用 0x1F（Unit Separator）分帧成多个字段：Range/条件头这类目标有
// 多个字符串参数，分帧让变异器可以只改其中一个字段，也让 seed 可读。
inline constexpr char kFieldSeparator = '\x1f';
// 单条输入上限。被测解析器全是线性复杂度，超长输入只浪费机器时间：
// libFuzzer 入口直接忽略，确定性驱动在变异阶段裁剪。
inline constexpr size_t kMaxInputBytes = 64 * 1024;
// 单条输入的处理时间预算（毫秒）。超过即视为死循环/复杂度爆炸。
inline constexpr double kSingleInputBudgetMs = 2000.0;

// 一次目标执行的结果与计数（目标不抛异常，便于同一进程跑几十万次）。
struct RunResult {
    std::string m_strViolation;        // 非空表示违反契约
    std::string m_strFirstJsonReject;  // 首例 nlohmann 异常（只报告，不算失败）
    size_t m_nAccepted = 0;            // 合法输入走完正常路径
    size_t m_nRejected = 0;            // 以 sp::Error 拒绝
    size_t m_nJsonRejected = 0;        // 以 nlohmann 解析/类型异常结束
    size_t m_nOtherExceptions = 0;     // 非预期异常类型
    bool m_bPrimaryAccepted = false;   // 目标主判定：corpus 文件名 ok__/bad__ 用它核对

    bool ok() const { return m_strViolation.empty(); }
};

// 记录一次契约违反（只保留第一条）。
bool Check(RunResult &res, bool bCondition, const std::string &strWhat);
void Fail(RunResult &res, const std::string &strWhat);
void NoteJsonReject(RunResult &res, const std::string &strWhat);

// 执行子调用，把“正常返回 / sp::Error 拒绝 / nlohmann 异常 / 其它异常”四类结果
// 归一成调用方能判定的返回值。四个原语覆盖全部目标代码的写法：
//   TryRun        → 只关心“是否正常返回”；
//   TryCallError  → 需要检查拒绝原因（状态码/错误码）时用，成功返回 nullopt；
//   TryCallValue  → 需要返回值时用，被拒绝返回 nullopt；
//   MustReject    → 明确要求拒绝的规则（安全相关），被接受即违约。
template <typename Fn>
bool TryRun(RunResult &res, Fn &&fn, const char *szWhat) {
    try {
        fn();
        return true;
    } catch (const Error &) {
        ++res.m_nRejected;
        return false;
    } catch (const nlohmann::json::exception &errorJson) {
        NoteJsonReject(res, std::string(szWhat) + ": " + errorJson.what());
        return false;
    } catch (const std::exception &errorStd) {
        ++res.m_nOtherExceptions;
        Fail(res, std::string(szWhat) + " 抛出非 sp::Error 异常: " + errorStd.what());
        return false;
    } catch (...) {
        ++res.m_nOtherExceptions;
        Fail(res, std::string(szWhat) + " 抛出未知类型异常");
        return false;
    }
}

template <typename Fn>
std::optional<Error> TryCallError(RunResult &res, Fn &&fn, const char *szWhat) {
    try {
        fn();
        return std::nullopt;
    } catch (const Error &errorSp) {
        ++res.m_nRejected;
        return std::optional<Error>(errorSp);
    } catch (const nlohmann::json::exception &errorJson) {
        NoteJsonReject(res, std::string(szWhat) + ": " + errorJson.what());
        return std::nullopt;
    } catch (const std::exception &errorStd) {
        ++res.m_nOtherExceptions;
        Fail(res, std::string(szWhat) + " 抛出非 sp::Error 异常: " + errorStd.what());
        return std::nullopt;
    } catch (...) {
        ++res.m_nOtherExceptions;
        Fail(res, std::string(szWhat) + " 抛出未知类型异常");
        return std::nullopt;
    }
}

template <typename Fn>
auto TryCallValue(RunResult &res, Fn &&fn, const char *szWhat, bool bAllowJsonException = true)
    -> std::optional<std::invoke_result_t<Fn>> {
    using Ret = std::invoke_result_t<Fn>;
    static_assert(!std::is_void_v<Ret>, "void 调用请用 TryRun/TryCallError");
    try {
        return std::optional<Ret>(fn());
    } catch (const Error &) {
        ++res.m_nRejected;
        return std::nullopt;
    } catch (const nlohmann::json::exception &errorJson) {
        NoteJsonReject(res, std::string(szWhat) + ": " + errorJson.what());
        if (!bAllowJsonException) {
            Fail(res, std::string(szWhat) + " 泄漏 JSON 异常: " + errorJson.what());
        }
        return std::nullopt;
    } catch (const std::exception &errorStd) {
        ++res.m_nOtherExceptions;
        Fail(res, std::string(szWhat) + " 抛出非 sp::Error 异常: " + errorStd.what());
        return std::nullopt;
    } catch (...) {
        ++res.m_nOtherExceptions;
        Fail(res, std::string(szWhat) + " 抛出未知类型异常");
        return std::nullopt;
    }
}

template <typename Fn>
void MustReject(RunResult &res, Fn &&fn, const char *szWhat) {
    try {
        fn();
        Fail(res, std::string(szWhat) + "：畸形输入被接受，应当拒绝");
    } catch (const Error &) {
        ++res.m_nRejected;
    } catch (const nlohmann::json::exception &errorJson) {
        // 类型不符导致的 nlohmann 异常同样是“拒绝”，但单独计数以便报告。
        NoteJsonReject(res, std::string(szWhat) + ": " + errorJson.what());
    } catch (const std::exception &errorStd) {
        ++res.m_nOtherExceptions;
        Fail(res, std::string(szWhat) + " 抛出非 sp::Error 异常: " + errorStd.what());
    } catch (...) {
        ++res.m_nOtherExceptions;
        Fail(res, std::string(szWhat) + " 抛出未知类型异常");
    }
}

// ---- 分帧与输入派生（确定性，同一条输入永远得到同一组参数）----

// 按 0x1F 切分，最多返回 nMaxFields 个字段（多余分隔符留在最后一个字段里）。
std::vector<std::string_view> SplitFields(std::string_view vInput, size_t nMaxFields);

// 把十进制字段解析成 uint64；失败时按输入内容派生一个固定的“有趣”尺寸
// （0/1/2/10/1000/2^31/2^63/2^64-1），保证同一输入在任何机器上结果一致。
uint64_t SizeFieldOrDerived(std::string_view vField, std::string_view vWholeInput);

// 日志用摘要：可打印字符原样，其余转 \xNN，最多 96 字节并附总长度。
std::string Preview(std::string_view vInput);

// ---- 独立参考实现（fuzz/fuzz_refs.cpp）----
// 这些函数不复用生产代码，只实现“文档/注释里写死的语义”，用于双向核对：
// 生产实现接受 ⇔ 参考实现接受。

bool RefIsValidUtf8(std::string_view vText);
// 与 std::from_chars(base=10) 对 unsigned 的语义一致：仅数字，溢出/空串/非法字符失败。
bool RefParseUint64(std::string_view vText, uint64_t &u64Out);
bool RefIsHexLower(std::string_view vText, size_t nLength);
bool RefIsPrintableAscii(std::string_view vText);
bool RefIsToken(std::string_view vText);  // RFC 9110 token
bool RefHasDotSegment(std::string_view vPath);
bool RefContainsEncodedSeparator(std::string_view vRawTarget);
bool RefPercentDecode(std::string_view vText, bool bPlusAsSpace, std::string &strOut);
// manifest 路径规则（common/pathcheck.cpp::validateManifestPath 的契约）。
bool RefManifestPath(std::string_view vPath);
// 集合规则：不得重复、不得同时出现文件与它的后代（common/pathcheck.cpp::
// validateManifestPathSet 的契约）。
bool RefManifestPathSet(const std::vector<std::string> &vPaths);
// ETag 比较（common/range.cpp::etagMatches 的契约）：W/ 前缀与引号可选、逗号列表、*。
bool RefEtagMatches(std::string_view vIfNoneMatch, std::string_view vEtag);
// If-Range 是否允许使用 Range（只接受强 ETag 且与当前 ETag 一致）。
bool RefIfRangeMatches(std::string_view vIfRange, std::string_view vEtag);
// Cookie 头切分：';' 分隔、SP/HTAB 裁剪、引号包裹的值去引号。
struct RefCookiePair {
    std::string m_strName;
    bool m_bHasValue = false;
    std::string m_strValue;
};
std::vector<RefCookiePair> RefCookiePairs(std::string_view vCookieHeader);
// 查询串切分 + 解码；失败返回 false（对应 queryParams 抛 invalid_request）。
bool RefQueryParams(std::string_view vQuery,
                    std::vector<std::pair<std::string, std::string>> &vParams);
// 标注失败原因固定词表（11 项）。
bool RefIsAnnotationFailureReason(std::string_view vReason);

// ---- 目标注册表 ----

struct Target {
    const char *m_strName;
    const char *m_strDescription;
    void (*m_fnRun)(std::string_view vInput, RunResult &res);
};

const std::vector<Target> &Targets();
const Target *FindTarget(std::string_view vName);

// 选择 libFuzzer 入口要跑的目标。未显式选择时按环境变量 SP_FUZZ_TARGET 决定，
// 再缺省为第一个目标（http_head）。
void SelectTarget(const Target &target);
// libFuzzer 模式下违约直接 abort（让 fuzzer 记录崩溃）；确定性驱动把它关掉，
// 改为在 LastResult() 里读失败原因。
void SetAbortOnViolation(bool bAbort);
const RunResult &LastResult();

}  // namespace sp::fuzz

// libFuzzer 入口：clang -fsanitize=fuzzer 直接链接本符号。
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *pData, size_t nSize);
