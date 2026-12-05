// 确定性 corpus + 变异驱动（g++ + ASan/UBSan 可运行；不依赖 clang/libFuzzer）。
//
// 用法：
//   sp-fuzz-harness --list-targets
//   sp-fuzz-harness --all --seconds 20 --iterations 20000
//   sp-fuzz-harness --target http_head --corpus fuzz/corpus --iterations 50000
//
// 退出码：0 通过；1 契约违反/非预期异常；2 用法错误；3 corpus 缺失或为空。
// 每条输入先用固定 corpus 跑一遍（文件名 ok__/bad__ 前缀校验主判定），再做确定性
// 变异；同 --seed 在同一平台上得到完全相同的变异序列，便于复现。

#include "fuzz_harness.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {

using sp::fuzz::kMaxInputBytes;
using sp::fuzz::Preview;
using sp::fuzz::RunResult;
using sp::fuzz::Target;

constexpr uint64_t kDefaultSeed = 20261026ULL;
constexpr size_t kDefaultIterations = 2000;

struct Options {
    bool m_bListTargets = false;
    bool m_bAll = false;
    bool m_bVerbose = false;
    bool m_bSeedsOnly = false;
    std::string m_strTarget;
    std::string m_strCorpusDir;
    size_t m_nIterations = kDefaultIterations;
    double m_dSeconds = 0.0;
    uint64_t m_u64Seed = kDefaultSeed;
};

struct Stats {
    size_t m_nSeeds = 0;
    size_t m_nSeedOk = 0;
    size_t m_nSeedBad = 0;
    size_t m_nMutations = 0;
    size_t m_nAccepted = 0;
    size_t m_nRejected = 0;
    size_t m_nJsonRejected = 0;
    size_t m_nOtherExceptions = 0;
    std::string m_strFirstJsonReject;
};

struct CorpusEntry {
    std::string m_strName;
    std::string m_strData;
    int m_nExpectation = 0;  // 1 = ok__（主判定应接受），-1 = bad__（应拒绝），0 = 无期望
};

// 与目标无关的“有趣字节/串”：畸形协议输入的高收益变异素材。
constexpr std::string_view kInterestingTokens[] = {
    "\r\n",         "\r\n\r\n",     "\n",           "\r",
    " ",            "\t",           ":",            ";",
    ",",            "=",            "&",            "?",
    "%",            "%%",           "%2F",          "%2f",
    "%5C",          "%00",          "%ZZ",          "%",
    "\\",           "/",            "//",           "..",
    ".",            "./",           "../",          "~",
    "\"",           "'",            "{",            "}",
    "[",            "]",            "0",            "-1",
    "18446744073709551616",         "bytes=",       "bytes=0-",
    "bytes=-",      "bytes=0-18446744073709551615", "Content-Length: 999999999999999999999",
    "Transfer-Encoding: chunked",   "Range: bytes=0-1", "If-None-Match: *",
    "If-Range: \"etag\"",           "W/",           "\x7f",  "\x00",
    "\xff",         "\xc0\xaf",     "\xed\xa0\x80", "\xf4\x90\x80\x80",
    "\xe0\x80\x80", "HTTP/1.1",     "HTTP/9.9",     "GET",
    "POST",         "\x1f",         "\"event_id\":1", "\"kind\":null",
    "{\"record\":\"episode\"}",     "\"attrs\":{\"arm\":\"x\"}",
    "\"schema_version\":99",        "\"start_us\":-1",
    "\"path\":\"../etc/passwd\"",   "\"path\":\"/abs\"",
    "\"blob_id\":\"zz\"",           "null",         "true",
    "1e999",        "-",            "+1",           " 1",
    "01",           "\xd9\xa1\xd9\xa2\xd9\xa3",
};

class Rng {
public:
    explicit Rng(uint64_t u64Seed) : m_engine(u64Seed) {}
    uint64_t Next() { return m_engine(); }
    size_t Below(size_t nBound) { return nBound == 0 ? 0 : static_cast<size_t>(Next() % nBound); }
    bool Coin() { return (Next() & 1ULL) != 0; }

private:
    std::mt19937_64 m_engine;
};

std::string_view InterestingToken(Rng &rng) {
    return kInterestingTokens[rng.Below(std::size(kInterestingTokens))];
}

void InsertAt(std::string &strData, size_t nPosition, std::string_view vInsert) {
    strData.insert(nPosition, vInsert);
}

void MutateOnce(std::string &strData, const std::vector<CorpusEntry> &vCorpus, Rng &rng) {
    if (strData.size() > kMaxInputBytes) {
        strData.resize(kMaxInputBytes);
    }
    const size_t nOp = rng.Below(16);
    switch (nOp) {
        case 0: {  // 翻转随机位
            if (strData.empty()) {
                break;
            }
            const size_t nIndex = rng.Below(strData.size());
            const unsigned char byBit = static_cast<unsigned char>(1U << rng.Below(8));
            strData[nIndex] = static_cast<char>(static_cast<unsigned char>(strData[nIndex]) ^ byBit);
            break;
        }
        case 1: {  // 改写随机字节
            if (strData.empty()) {
                break;
            }
            strData[rng.Below(strData.size())] = static_cast<char>(rng.Below(256));
            break;
        }
        case 2: {  // 插入有趣串
            const size_t nIndex = strData.empty() ? 0 : rng.Below(strData.size() + 1);
            InsertAt(strData, nIndex, InterestingToken(rng));
            break;
        }
        case 3: {  // 删除一段
            if (strData.empty()) {
                break;
            }
            const size_t nBegin = rng.Below(strData.size());
            const size_t nLength = 1 + rng.Below(std::min<size_t>(64, strData.size() - nBegin));
            strData.erase(nBegin, nLength);
            break;
        }
        case 4: {  // 复制一段
            if (strData.empty()) {
                break;
            }
            const size_t nBegin = rng.Below(strData.size());
            const size_t nLength = 1 + rng.Below(std::min<size_t>(64, strData.size() - nBegin));
            const std::string strCopy = strData.substr(nBegin, nLength);
            InsertAt(strData, rng.Below(strData.size() + 1), strCopy);
            break;
        }
        case 5: {  // 截断
            if (!strData.empty()) {
                strData.resize(rng.Below(strData.size()));
            }
            break;
        }
        case 6: {  // 追加有趣串
            strData.append(InterestingToken(rng));
            break;
        }
        case 7: {  // 用有趣串替换一段
            if (strData.empty()) {
                break;
            }
            const size_t nBegin = rng.Below(strData.size());
            const size_t nLength = 1 + rng.Below(std::min<size_t>(32, strData.size() - nBegin));
            strData.replace(nBegin, nLength, InterestingToken(rng));
            break;
        }
        case 8: {  // 从其它 corpus 条目拼接一段
            if (vCorpus.empty()) {
                break;
            }
            const CorpusEntry &entry = vCorpus[rng.Below(vCorpus.size())];
            if (entry.m_strData.empty()) {
                break;
            }
            const size_t nBegin = rng.Below(entry.m_strData.size());
            const size_t nLength =
                1 + rng.Below(std::min<size_t>(128, entry.m_strData.size() - nBegin));
            InsertAt(strData, strData.empty() ? 0 : rng.Below(strData.size() + 1),
                     std::string_view(entry.m_strData).substr(nBegin, nLength));
            break;
        }
        case 9: {  // 插入控制字节
            const unsigned char byByte = static_cast<unsigned char>(rng.Below(0x21));
            InsertAt(strData, strData.empty() ? 0 : rng.Below(strData.size() + 1),
                     std::string(1, static_cast<char>(byByte)));
            break;
        }
        case 10: {  // 插入高位字节（非法 UTF-8 素材）
            const unsigned char byByte = static_cast<unsigned char>(0x80U + rng.Below(0x80));
            InsertAt(strData, strData.empty() ? 0 : rng.Below(strData.size() + 1),
                     std::string(1, static_cast<char>(byByte)));
            break;
        }
        case 11: {  // 重复同一字节（制造超长字段）
            const size_t nCount = 1 + rng.Below(1024);
            const char cByte = strData.empty() ? 'a' : strData[rng.Below(strData.size())];
            InsertAt(strData, strData.empty() ? 0 : rng.Below(strData.size() + 1),
                     std::string(nCount, cByte));
            break;
        }
        case 12: {  // 插入分帧分隔符（多参目标）
            InsertAt(strData, strData.empty() ? 0 : rng.Below(strData.size() + 1),
                     std::string(1, sp::fuzz::kFieldSeparator));
            break;
        }
        case 13: {  // 插入换行（行/路径列表目标）
            InsertAt(strData, strData.empty() ? 0 : rng.Below(strData.size() + 1), "\n");
            break;
        }
        case 14: {  // 大小写翻转（token/十六进制/词表边界）
            if (strData.empty()) {
                break;
            }
            const size_t nIndex = rng.Below(strData.size());
            char &cChar = strData[nIndex];
            if (cChar >= 'a' && cChar <= 'z') {
                cChar = static_cast<char>(cChar - 'a' + 'A');
            } else if (cChar >= 'A' && cChar <= 'Z') {
                cChar = static_cast<char>(cChar - 'A' + 'a');
            }
            break;
        }
        default: {  // 整段清零
            if (strData.empty()) {
                break;
            }
            const size_t nBegin = rng.Below(strData.size());
            const size_t nLength = 1 + rng.Below(std::min<size_t>(32, strData.size() - nBegin));
            strData.replace(nBegin, nLength, nLength, '\0');
            break;
        }
    }
    if (strData.size() > kMaxInputBytes) {
        strData.resize(kMaxInputBytes);
    }
}

std::vector<CorpusEntry> LoadCorpus(const std::string &strDir, std::string &strError) {
    std::vector<CorpusEntry> vEntries;
    std::error_code errorCode;
    if (!std::filesystem::is_directory(strDir, errorCode)) {
        strError = "corpus 目录不存在: " + strDir;
        return vEntries;
    }
    std::vector<std::filesystem::path> vPaths;
    for (const auto &entry : std::filesystem::directory_iterator(strDir, errorCode)) {
        if (!entry.is_regular_file(errorCode)) {
            continue;
        }
        vPaths.push_back(entry.path());
    }
    std::sort(vPaths.begin(), vPaths.end());
    for (const std::filesystem::path &path : vPaths) {
        std::ifstream fileIn(path, std::ios::binary);
        if (!fileIn) {
            strError = "无法读取 corpus 文件: " + path.string();
            return {};
        }
        CorpusEntry entry;
        entry.m_strName = path.filename().string();
        entry.m_strData.assign(std::istreambuf_iterator<char>(fileIn),
                               std::istreambuf_iterator<char>());
        if (entry.m_strName.starts_with("ok__")) {
            entry.m_nExpectation = 1;
        } else if (entry.m_strName.starts_with("bad__")) {
            entry.m_nExpectation = -1;
        }
        vEntries.push_back(std::move(entry));
    }
    return vEntries;
}

bool RunSeedPass(const Target &target, const std::vector<CorpusEntry> &vCorpus, Stats &stats,
                 bool bVerbose) {
    for (const CorpusEntry &entry : vCorpus) {
        const auto timeBegin = std::chrono::steady_clock::now();
        LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t *>(entry.m_strData.data()),
                               entry.m_strData.size());
        const double dElapsedMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - timeBegin)
                .count();
        const RunResult &result = sp::fuzz::LastResult();
        ++stats.m_nSeeds;
        if (!result.ok()) {
            std::fprintf(stderr, "[FAIL] %s seed %s: %s\n", target.m_strName,
                         entry.m_strName.c_str(), result.m_strViolation.c_str());
            return false;
        }
        if (dElapsedMs > sp::fuzz::kSingleInputBudgetMs) {
            std::fprintf(stderr, "[FAIL] %s seed %s: 单条输入耗时 %.1f ms 超过预算\n",
                         target.m_strName, entry.m_strName.c_str(), dElapsedMs);
            return false;
        }
        if (entry.m_nExpectation > 0 && !result.m_bPrimaryAccepted) {
            std::fprintf(stderr,
                         "[FAIL] %s seed %s: 合法 seed 被主判定拒绝（oracle 空转/回归）\n",
                         target.m_strName, entry.m_strName.c_str());
            return false;
        }
        if (entry.m_nExpectation < 0 && result.m_bPrimaryAccepted) {
            std::fprintf(stderr, "[FAIL] %s seed %s: 畸形 seed 被主判定接受（校验失效）\n",
                         target.m_strName, entry.m_strName.c_str());
            return false;
        }
        stats.m_nJsonRejected += result.m_nJsonRejected;
        if (stats.m_strFirstJsonReject.empty() && !result.m_strFirstJsonReject.empty()) {
            stats.m_strFirstJsonReject = result.m_strFirstJsonReject;
        }
        if (entry.m_nExpectation > 0) {
            ++stats.m_nSeedOk;
        } else if (entry.m_nExpectation < 0) {
            ++stats.m_nSeedBad;
        }
        if (bVerbose) {
            std::fprintf(stderr, "[seed] %-16s %-40s accepted=%d rejected=%zu\n",
                         target.m_strName, entry.m_strName.c_str(),
                         result.m_bPrimaryAccepted ? 1 : 0, result.m_nRejected);
        }
    }
    return true;
}

bool RunMutationPass(const Target &target, const std::vector<CorpusEntry> &vCorpus,
                     const Options &options, Stats &stats) {
    Rng rng(options.m_u64Seed);
    std::string strBuffer;
    const auto timeStart = std::chrono::steady_clock::now();
    for (size_t nIteration = 0; nIteration < options.m_nIterations; ++nIteration) {
        if (options.m_dSeconds > 0.0) {
            const double dElapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - timeStart)
                    .count();
            if (dElapsed >= options.m_dSeconds) {
                break;
            }
        }
        const CorpusEntry &base = vCorpus[rng.Below(vCorpus.size())];
        strBuffer = base.m_strData;
        const size_t nMutations = 1 + rng.Below(4);
        for (size_t nStep = 0; nStep < nMutations; ++nStep) {
            MutateOnce(strBuffer, vCorpus, rng);
        }
        if (strBuffer.size() > kMaxInputBytes) {
            strBuffer.resize(kMaxInputBytes);
        }
        const auto timeBegin = std::chrono::steady_clock::now();
        LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t *>(strBuffer.data()),
                               strBuffer.size());
        const double dElapsedMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - timeBegin)
                .count();
        const RunResult &result = sp::fuzz::LastResult();
        ++stats.m_nMutations;
        if (!result.ok()) {
            std::fprintf(stderr, "[FAIL] %s mutation #%zu (seed=%llu, base=%s): %s\n",
                         target.m_strName, nIteration,
                         static_cast<unsigned long long>(options.m_u64Seed),
                         base.m_strName.c_str(), result.m_strViolation.c_str());
            return false;
        }
        if (dElapsedMs > sp::fuzz::kSingleInputBudgetMs) {
            std::fprintf(stderr, "[FAIL] %s mutation #%zu: 单条输入耗时 %.1f ms 超过预算\n",
                         target.m_strName, nIteration, dElapsedMs);
            return false;
        }
        stats.m_nAccepted += result.m_nAccepted;
        stats.m_nRejected += result.m_nRejected;
        stats.m_nJsonRejected += result.m_nJsonRejected;
        stats.m_nOtherExceptions += result.m_nOtherExceptions;
        if (stats.m_strFirstJsonReject.empty() && !result.m_strFirstJsonReject.empty()) {
            stats.m_strFirstJsonReject = result.m_strFirstJsonReject;
        }
    }
    return true;
}

void PrintUsage() {
    std::fprintf(stderr,
                 "用法: sp-fuzz-harness [--list-targets] [--all | --target <name>]\n"
                 "                        [--corpus <dir>] [--iterations N] [--seconds S]\n"
                 "                        [--seed N] [--seeds-only] [--verbose]\n");
}

bool ParseOptions(int argc, char **argv, Options &options) {
    for (int nIndex = 1; nIndex < argc; ++nIndex) {
        const std::string strArg = argv[nIndex];
        auto fnNeedValue = [&](const char *szName) -> const char * {
            if (nIndex + 1 >= argc) {
                std::fprintf(stderr, "错误: %s 缺少参数\n", szName);
                return nullptr;
            }
            return argv[++nIndex];
        };
        if (strArg == "--list-targets") {
            options.m_bListTargets = true;
        } else if (strArg == "--all") {
            options.m_bAll = true;
        } else if (strArg == "--verbose") {
            options.m_bVerbose = true;
        } else if (strArg == "--seeds-only") {
            options.m_bSeedsOnly = true;
        } else if (strArg == "--target") {
            const char *szValue = fnNeedValue("--target");
            if (szValue == nullptr) {
                return false;
            }
            options.m_strTarget = szValue;
        } else if (strArg == "--corpus") {
            const char *szValue = fnNeedValue("--corpus");
            if (szValue == nullptr) {
                return false;
            }
            options.m_strCorpusDir = szValue;
        } else if (strArg == "--iterations") {
            const char *szValue = fnNeedValue("--iterations");
            if (szValue == nullptr) {
                return false;
            }
            options.m_nIterations = static_cast<size_t>(std::strtoull(szValue, nullptr, 10));
        } else if (strArg == "--seconds") {
            const char *szValue = fnNeedValue("--seconds");
            if (szValue == nullptr) {
                return false;
            }
            options.m_dSeconds = std::strtod(szValue, nullptr);
        } else if (strArg == "--seed") {
            const char *szValue = fnNeedValue("--seed");
            if (szValue == nullptr) {
                return false;
            }
            options.m_u64Seed = std::strtoull(szValue, nullptr, 10);
        } else if (strArg == "-h" || strArg == "--help") {
            PrintUsage();
            return false;
        } else {
            std::fprintf(stderr, "错误: 未知参数 %s\n", strArg.c_str());
            PrintUsage();
            return false;
        }
    }
    return true;
}

bool RunTarget(const Target &target, const Options &options) {
    const std::string strCorpusDir =
        options.m_strCorpusDir + "/" + std::string(target.m_strName);
    std::string strError;
    const std::vector<CorpusEntry> vCorpus = LoadCorpus(strCorpusDir, strError);
    if (vCorpus.empty()) {
        std::fprintf(stderr, "[FAIL] %s: %s\n", target.m_strName, strError.c_str());
        return false;
    }

    sp::fuzz::SelectTarget(target);
    Stats stats;
    const auto timeBegin = std::chrono::steady_clock::now();
    if (!RunSeedPass(target, vCorpus, stats, options.m_bVerbose)) {
        return false;
    }
    if (!options.m_bSeedsOnly && !RunMutationPass(target, vCorpus, options, stats)) {
        return false;
    }
    const double dSeconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - timeBegin).count();
    std::printf(
        "%-16s seeds=%-3zu (ok=%-2zu bad=%-2zu) mutations=%-7zu accepted=%-8zu rejected=%-8zu "
        "jsonRejects=%-5zu otherExceptions=%-3zu time=%.2fs\n",
        target.m_strName, stats.m_nSeeds, stats.m_nSeedOk, stats.m_nSeedBad, stats.m_nMutations,
        stats.m_nAccepted, stats.m_nRejected, stats.m_nJsonRejected, stats.m_nOtherExceptions,
        dSeconds);
    std::fflush(stdout);
    if (stats.m_nJsonRejected > 0) {
        std::printf("  NOTE %s: %zu 次输入以 nlohmann 异常结束（容忍；首例: %s）\n",
                    target.m_strName, stats.m_nJsonRejected,
                    stats.m_strFirstJsonReject.c_str());
    }
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    Options options;
#ifdef SP_FUZZ_CORPUS_DIR
    options.m_strCorpusDir = SP_FUZZ_CORPUS_DIR;
#endif
    if (!ParseOptions(argc, argv, options)) {
        return 2;
    }
    if (options.m_bListTargets) {
        for (const Target &target : sp::fuzz::Targets()) {
            std::printf("%-16s %s\n", target.m_strName, target.m_strDescription);
        }
        return 0;
    }
    if (options.m_strCorpusDir.empty()) {
        std::fprintf(stderr, "错误: 未指定 corpus 目录（--corpus 或编译期 SP_FUZZ_CORPUS_DIR）\n");
        return 2;
    }
    if (!std::filesystem::is_directory(options.m_strCorpusDir)) {
        std::fprintf(stderr, "错误: corpus 根目录不存在: %s\n", options.m_strCorpusDir.c_str());
        return 3;
    }

    // libFuzzer 模式默认 abort；确定性驱动改为读 LastResult()，避免一个违约就带走整轮统计。
    sp::fuzz::SetAbortOnViolation(false);

    std::vector<const Target *> vSelected;
    if (options.m_bAll || options.m_strTarget.empty()) {
        for (const Target &target : sp::fuzz::Targets()) {
            vSelected.push_back(&target);
        }
    } else {
        const Target *pTarget = sp::fuzz::FindTarget(options.m_strTarget);
        if (pTarget == nullptr) {
            std::fprintf(stderr, "错误: 未知目标 %s\n", options.m_strTarget.c_str());
            return 2;
        }
        vSelected.push_back(pTarget);
    }

    std::printf("seed=%llu iterations=%zu seconds=%.1f corpus=%s\n",
                static_cast<unsigned long long>(options.m_u64Seed), options.m_nIterations,
                options.m_dSeconds, options.m_strCorpusDir.c_str());
    for (const Target *pTarget : vSelected) {
        if (!RunTarget(*pTarget, options)) {
            std::fprintf(stderr, "RESULT: FAIL (%s)\n", pTarget->m_strName);
            return 1;
        }
    }
    std::printf("RESULT: PASS\n");
    return 0;
}
