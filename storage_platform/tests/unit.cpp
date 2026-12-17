// 单元测试：纯逻辑校验，不需要数据库与网络。
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <clocale>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "api/gateway.h"
#include "api/service.h"
#include "common/config.h"
#include "common/annotation.h"
#include "common/blobstore.h"
#include "common/crypto.h"
#include "common/error.h"
#include "common/fsutil.h"
#include "common/periodic_tasks.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/netaddr.h"
#include "common/permissions.h"
#include "common/textutil.h"
#include "common/pathcheck.h"
#include "common/range.h"
#include "common/timeutil.h"
#include "common/workers.h"
#include "http/request.h"
#include "http/response.h"
#include "http/router.h"
#include "http/tls.h"

// 引擎单测的进程级入口（P0-6）：现场预置入口与 ticker fail-stop 子进程入口。
// 实现见 tests/support/engine_unit_entrypoints.cpp（storage-unit 与各引擎域测试目标共用）。
#include "support/engine_unit_entrypoints.h"

namespace {

namespace fs = std::filesystem;

int g_nFailures = 0;
int g_nChecks = 0;

void check(bool bCondition, const std::string &strWhat) {
    ++g_nChecks;
    if (!bCondition) {
        ++g_nFailures;
        std::cout << "FAIL: " << strWhat << "\n";
    }
}

template <typename Fn>
void checkThrows(Fn fnAction, int nExpectedStatus, const std::string &strExpectedCode,
                 const std::string &strWhat) {
    ++g_nChecks;
    try {
        fnAction();
        ++g_nFailures;
        std::cout << "FAIL: " << strWhat << " (未抛异常)\n";
    } catch (const sp::Error &errorThrown) {
        if (errorThrown.m_nStatus != nExpectedStatus ||
            (!strExpectedCode.empty() && errorThrown.m_strCode != strExpectedCode)) {
            ++g_nFailures;
            std::cout << "FAIL: " << strWhat << " (状态 " << errorThrown.m_nStatus << " code "
                      << errorThrown.m_strCode << ")\n";
        }
    } catch (const std::exception &errorThrown) {
        ++g_nFailures;
        std::cout << "FAIL: " << strWhat << " (异常类型不符: " << errorThrown.what() << ")\n";
    }
}

void testAccountPolicy() {
    std::string strError;
    // §3.2 用户名：4–64 标量值、字母数字与 . _ - @，拒绝空白/控制字符。
    check(sp::validateCreateUsername("alice", strError), "合法用户名通过");
    check(sp::validateCreateUsername("a.b_c-d@e", strError), "点/下划线/连字符/@ 均允许");
    check(!sp::validateCreateUsername("abc", strError), "3 字符用户名被拒");
    check(!sp::validateCreateUsername("a b c d", strError), "含空格被拒");
    check(!sp::validateCreateUsername("ab\tcd", strError), "含制表符被拒");
    check(!sp::validateCreateUsername("ab/cd", strError), "含路径分隔符被拒");
    check(!sp::validateCreateUsername(std::string(65, 'a'), strError), "65 字符被拒");
    check(sp::validateCreateUsername("\u4e2d\u6587\u7528\u6237", strError), "非 ASCII 字母允许");
    // 密码只要求非空、拒绝控制字符；长度不受限制。
    check(sp::validateCreatePassword("correct horse battery", strError), "含空格的口令通过");
    check(sp::validateCreatePassword("x", strError), "单字符口令通过");
    check(!sp::validateCreatePassword("", strError), "空口令被拒");
    check(!sp::validateCreatePassword("has\nnewline", strError), "含换行被拒");
    // §3.3 哈希升级判据：当前参数不算需要升级，低参数/非 PHC 一律升级。
    // libargon2 是**可选依赖**（AGENTS.md）：未编译时账号登录在运行期整体不可用，
    // passwordNeedsRehash 走 #else 分支恒为 false，这三项断言便不再成立。这里按
    // 可用性跳过而不是失败——否则"可选依赖"的构建会被单测判成红的（实测：sanitizer
    // 构建漏传 SP_ARGON2_LIBRARY 时正是这样）。
    if (sp::argon2Available()) {
        check(!sp::passwordNeedsRehash("$argon2id$v=19$m=65536,t=3,p=1$c2FsdHNhbHQ$" +
                                      std::string(43, 'A')),
              "当前 Argon2 参数不需要重哈希");
        check(sp::passwordNeedsRehash("$argon2id$v=19$m=1024,t=1,p=1$c2FsdHNhbHQ$" +
                                      std::string(43, 'A')),
              "低参数哈希需要重哈希");
        check(sp::passwordNeedsRehash("md5$deadbeef"), "非 PHC 哈希需要重哈希");
    } else {
        std::cout << "SKIP: 未编译 libargon2，跳过哈希升级判据 3 项\n";
    }
}

// 项目权限纯函数（common/permissions.h）：显式授权展开、旧版写授权兼容、校验与判定。
void testProjectPermissions() {
    using sp::Json;
    const Json jsAll = sp::allProjectPermissions();
    check(jsAll.size() == 6 && jsAll[0] == "data.read"
              && jsAll[5] == "training.deliver",
          "权限全集为六项且 data.read 打头");

    // 旧授权兼容：未显式授权时，写授权用户保持全集，只读用户仅 data.read。
    check(sp::projectPermissions(Json(), true) == jsAll,
          "旧版写授权映射为全部权限（保留既有有效访问）");
    check(sp::projectPermissions(Json(), false) == Json::array({"data.read"}),
          "旧版只读映射为仅 data.read");

    // 显式授权：data.read 恒在首位；顺序按权限全集而非用户输入顺序。
    {
        const Json jsOut = sp::projectPermissions(
            Json::array({"quality.review", "data.read", "training.deliver"}), false);
        check(jsOut == Json::array({"data.read", "quality.review", "training.deliver"}),
              "显式授权按全集顺序展开且 data.read 前置");
    }
    // 显式授权为空数组：没有任何权限（含 data.read）——区别于 null（旧数据）。
    check(sp::projectPermissions(Json::array(), false) == Json::array(),
          "显式空授权为空集（不同于旧数据的缺省只读）");
    // 显式授权只写 data.read：等价于只有读。
    check(sp::projectPermissions(Json::array({"data.read"}), true)
              == Json::array({"data.read"}),
          "显式 data.read 覆盖旧版写授权缺省（显式优先于兼容缺省）");
    // 显式授权里的未知项被丢弃，不透传到生效集合。
    {
        const Json jsOut = sp::projectPermissions(
            Json::array({"data.manage", "not.a.permission"}), false);
        check(jsOut == Json::array({"data.read", "data.manage"}),
              "未知权限项被丢弃不进生效集合");
    }

    // validProjectPermissions：数组且每项都是已知权限才合法。
    check(sp::validProjectPermissions(Json::array({"data.read", "quality.review"})),
          "已知权限数组合法");
    check(sp::validProjectPermissions(Json::array()), "空数组合法");
    check(!sp::validProjectPermissions(Json::array({"data.read", "root.all"})),
          "未知权限项不合法");
    check(!sp::validProjectPermissions(Json::array({1, 2})), "非字符串项不合法");
    check(!sp::validProjectPermissions(Json("data.read")), "非数组不合法");
    check(!sp::validProjectPermissions(Json()), "null 不合法");

    // hasProjectPermission：仅数组精确匹配生效。
    check(sp::hasProjectPermission(Json::array({"data.read"}), "data.read"),
          "持有权限返回真");
    check(!sp::hasProjectPermission(Json::array({"data.read"}), "data.manage"),
          "未持有权限返回假");
    check(!sp::hasProjectPermission(Json(), "data.read"), "null 权限集一律返回假");
    check(!sp::hasProjectPermission(Json::array({"data.read"}), "DATA.READ"),
          "匹配区分大小写");
}

void testCapacitySteps() {
    constexpr uint64_t kCapacity = 1000000;
    for (const uint64_t u64UsedPercent : {80ULL, 90ULL, 95ULL}) {
        const sp::SpaceInfo info{(100 - u64UsedPercent) * kCapacity / 100, kCapacity};
        if (u64UsedPercent == 80) {
            sp::assertFreeCapacity(info, 1000, 0.10);
            check(true, "磁盘 80% 使用率允许小写入");
        } else {
            checkThrows([&] { sp::assertFreeCapacity(info, 1000, 0.10); }, 507,
                        "insufficient_storage", "磁盘 90/95% 使用率新增写入越过阈值返回 507");
        }
    }
    sp::assertFreeCapacity({100000, kCapacity}, 0, 0.10);
    check(true, "恰好保留 10% 且无新增需求允许通过");
}

void testMaintenanceDomainIsolation() {
    std::mutex mtxGate;
    std::condition_variable cvGate;
    bool bRelease = false;
    bool bSlowStarted = false;
    int nFastTicks = 0;
    sp::PeriodicTasks tasks;
    tasks.add(std::chrono::milliseconds(5), [&] {
        std::unique_lock<std::mutex> lkGate(mtxGate);
        bSlowStarted = true;
        cvGate.notify_all();
        cvGate.wait(lkGate, [&] { return bRelease; });
    }, [] {});
    tasks.add(std::chrono::milliseconds(5), [&] {
        std::lock_guard<std::mutex> lkGate(mtxGate);
        ++nFastTicks;
        cvGate.notify_all();
    }, [] {});
    bool bIndependent = false;
    {
        std::unique_lock<std::mutex> lkGate(mtxGate);
        bIndependent = cvGate.wait_for(lkGate, std::chrono::seconds(2), [&] {
            return bSlowStarted && nFastTicks >= 2;
        });
        bRelease = true;
    }
    cvGate.notify_all();
    tasks.stop();
    check(bIndependent, "慢维护任务未完成时其它域仍按周期执行");
}

void testCrypto() {
    // 已知向量：空串与 "abc"。
    check(sp::sha256Hex("") ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "sha256 空串");
    check(sp::sha256Hex("abc") ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "sha256 abc");
    check(sp::randomId().size() == 32, "随机 ID 长度");
    check(sp::randomToken().size() == 64, "令牌长度");
    check(sp::tokenDigest("abc") == sp::sha256Hex("abc"), "令牌摘要等于 SHA-256");
    check(sp::shortFingerprint(sp::sha256Hex("abc")).size() == 8, "短标识长度");

    const std::string strRaw = std::string("\x00\x01\xff\xfe", 4);
    std::string strDecoded;
    check(sp::base64UrlDecode(sp::base64UrlEncode(strRaw), strDecoded) && strDecoded == strRaw,
          "base64url 往返");
    check(!sp::base64UrlDecode("!!!", strDecoded), "base64url 非法输入");
}

void testPaths() {
    sp::validateManifestPath("raw/session.mcap");
    sp::validateManifestPath("标注/labels.jsonl");
    checkThrows([] { sp::validateManifestPath("/etc/passwd"); }, 400, "invalid_path", "绝对路径");
    checkThrows([] { sp::validateManifestPath("a/../b"); }, 400, "invalid_path", "路径穿越");
    checkThrows([] { sp::validateManifestPath("a/./b"); }, 400, "invalid_path", "点路径段");
    checkThrows([] { sp::validateManifestPath("a//b"); }, 400, "invalid_path", "空路径段");
    checkThrows([] { sp::validateManifestPath("a\\b"); }, 400, "invalid_path", "反斜杠");
    checkThrows([] { sp::validateManifestPath("a:b"); }, 400, "invalid_path", "冒号");
    checkThrows([] { sp::validateManifestPath("a\nb"); }, 400, "invalid_path", "控制字符");
    checkThrows([] { sp::validateManifestPath(std::string(1025, 'a')); }, 400, "invalid_path",
                "路径过长");
    checkThrows([] { sp::validateManifestPath(""); }, 400, "invalid_path", "空路径");
    checkThrows([] { sp::validateManifestPath(std::string("a\xff", 2)); }, 400, "invalid_path",
                "非法 UTF-8");

    sp::validateManifestPathSet({"a/b", "a/c", "d"});
    checkThrows([] { sp::validateManifestPathSet({"a", "a"}); }, 422, "invalid_manifest", "重复路径");
    checkThrows([] { sp::validateManifestPathSet({"a", "a/b.jsonl"}); }, 422, "invalid_manifest",
                "前缀冲突");
    // B5-6.1-07（D1）：集合校验不依赖排序后相邻。旧实现只比较相邻项，反例
    // {"a","a-b","a/c"} 中 "a/c"（后代）与 "a" 排序后被 "a-b" 隔开而漏检。
    checkThrows([] { sp::validateManifestPathSet({"a", "a-b", "a/c"}); }, 422, "invalid_manifest",
                "不相邻前缀冲突（a 与 a/c 中间隔着 a-b）");
    checkThrows([] { sp::validateManifestPathSet({"x/y/z", "x/y/z/w"}); }, 422, "invalid_manifest",
                "深层后代冲突");
    checkThrows([] { sp::validateManifestPathSet({"m", "n", "m/sub/deep.jsonl"}); }, 422,
                "invalid_manifest", "多处不相邻前缀冲突");
    // 合法集合必须通过：相似前缀但非目录边界（a 与 ab）、大小写不同、中文路径。
    sp::validateManifestPathSet({"a", "ab", "a-b"});
    sp::validateManifestPathSet({"A", "a"});
    sp::validateManifestPathSet({"标注/一.jsonl", "标注/二.jsonl"});
    sp::validateManifestPathSet({"a/b", "a/bc", "a/c/d"});
    checkThrows([] { sp::validateId("ABCDEF0123456789ABCDEF0123456789"); }, 400, "invalid_request",
                "ID 必须小写");
    checkThrows([] { sp::validateHash(std::string(63, 'a')); }, 400, "invalid_request", "hash 长度");
    checkThrows([] { sp::validateIdempotencyKey(""); }, 400, "invalid_request", "空幂等键");
    checkThrows([] { sp::validateIdempotencyKey(std::string(129, 'a')); }, 400, "invalid_request",
                "幂等键过长");
    sp::validateIdempotencyKey("abc-123_DEF");

    // B5-6.1-04：启动期 HTTP 孤儿清理只删严格命名的普通文件。
    check(sp::isHttpSpillFileName("body-" + std::string(32, 'a') + ".tmp"),
          "识别溢写文件名");
    check(!sp::isHttpSpillFileName("body-" + std::string(31, 'a') + ".tmp"), "长度不足不匹配");
    check(!sp::isHttpSpillFileName("body-" + std::string(32, 'A') + ".tmp"), "大写十六进制不匹配");
    check(!sp::isHttpSpillFileName("body-" + std::string(32, 'g') + ".tmp"), "非十六进制不匹配");
    check(!sp::isHttpSpillFileName("body-" + std::string(32, 'a') + ".TMP"), "后缀大小写敏感");
    check(!sp::isHttpSpillFileName("other-" + std::string(32, 'a') + ".tmp"), "前缀不符不匹配");
    check(!sp::isHttpSpillFileName("body-" + std::string(32, 'a') + ".tmp.bak"),
          "多余后缀不匹配");
}

void testRange() {
    const sp::ByteRange rangeFull = sp::parseRange("", 100);
    check(!rangeFull.m_bPartial && rangeFull.m_u64Length == 100, "无 Range 返回完整");

    const sp::ByteRange rangeFirst = sp::parseRange("bytes=0-9", 100);
    check(rangeFirst.m_bPartial && rangeFirst.m_u64Start == 0 && rangeFirst.m_u64Length == 10,
          "bytes=0-9");

    const sp::ByteRange rangeOpen = sp::parseRange("bytes=90-", 100);
    check(rangeOpen.m_u64Start == 90 && rangeOpen.m_u64Length == 10, "bytes=90-");

    const sp::ByteRange rangeSuffix = sp::parseRange("bytes=-10", 100);
    check(rangeSuffix.m_u64Start == 90 && rangeSuffix.m_u64Length == 10, "bytes=-10");

    const sp::ByteRange rangeClamped = sp::parseRange("bytes=90-1000", 100);
    check(rangeClamped.m_u64Length == 10, "末端超过长度时截断");

    const sp::ByteRange rangeOverSuffix = sp::parseRange("bytes=-1000", 100);
    check(rangeOverSuffix.m_u64Start == 0 && rangeOverSuffix.m_u64Length == 100,
          "后缀超过长度时截断");

    checkThrows([] { sp::parseRange("bytes=0-1,5-6", 100); }, 416, "range_not_satisfiable",
                "多区间");
    checkThrows([] { sp::parseRange("bytes=9-0", 100); }, 416, "range_not_satisfiable", "反向范围");
    checkThrows([] { sp::parseRange("bytes=100-", 100); }, 416, "range_not_satisfiable", "起点越界");
    checkThrows([] { sp::parseRange("bytes=-0", 100); }, 416, "range_not_satisfiable",
                "零长度后缀");
    checkThrows([] { sp::parseRange("bytes=0-9", 0); }, 416, "range_not_satisfiable",
                "零字节文件");
    checkThrows([] { sp::parseRange("items=0-9", 100); }, 416, "range_not_satisfiable", "单位错误");
}

void testConditional() {
    const std::string strEtag = "\"abc\"";
    // 共享判定（common/range.h）。按头字符串直接
    // 调用，覆盖 If-None-Match / Range / If-Range 的组合。
    check(sp::planBlobResponse("\"abc\"", "", "", 100, strEtag, false).m_eResult ==
              sp::ConditionalResult::kNotModified,
          "If-None-Match 命中 304");

    check(sp::planBlobResponse("W/\"abc\"", "", "", 100, strEtag, false).m_eResult ==
              sp::ConditionalResult::kNotModified,
          "弱校验前缀参与比较");

    check(sp::planBlobResponse("\"other\", \"abc\"", "", "", 100, strEtag, false).m_eResult ==
              sp::ConditionalResult::kNotModified,
          "列表中的匹配项");

    check(sp::planBlobResponse("*", "", "", 100, strEtag, false).m_eResult ==
              sp::ConditionalResult::kNotModified,
          "If-None-Match: * 命中");

    const sp::BlobResponsePlan planIgnored =
        sp::planBlobResponse("", "bytes=0-9", "\"other\"", 100, strEtag, false);
    check(planIgnored.m_eResult == sp::ConditionalResult::kFull && planIgnored.m_u64Length == 100,
          "If-Range 不匹配时忽略 Range");

    const sp::BlobResponsePlan planWeakRange =
        sp::planBlobResponse("", "bytes=0-9", "W/\"abc\"", 100, strEtag, false);
    check(planWeakRange.m_eResult == sp::ConditionalResult::kFull,
          "If-Range 为弱 ETag 时忽略 Range");

    check(sp::planBlobResponse("", "bytes=0-9", "\"abc\"", 100, strEtag, false).m_eResult ==
              sp::ConditionalResult::kPartial,
          "If-Range 匹配时返回部分内容");

    check(sp::planBlobResponse("", "bytes=0-9", "", 100, strEtag, true).m_eResult ==
              sp::ConditionalResult::kFull,
          "HEAD 忽略 Range");

    check(sp::planBlobResponse("", "bytes=0-9", "", 100, strEtag, false).m_eResult ==
              sp::ConditionalResult::kPartial,
          "无 If-Range 时 Range 生效");
}

void testTime() {
    const auto optTime = sp::parseRfc3339("2026-09-24T03:00:00Z");
    check(optTime.has_value(), "解析 Z 时间");
    check(sp::formatRfc3339(*optTime) == "2026-09-24T03:00:00Z", "格式化 UTC");
    const auto optOffset = sp::parseRfc3339("2026-09-24T11:00:00+08:00");
    check(optOffset.has_value() && *optOffset == *optTime, "时区偏移换算为 UTC");
    check(sp::parseRfc3339("2026-09-24T03:00:00.500Z").has_value(), "允许小数秒");
    check(!sp::parseRfc3339("2026-09-24 03:00:00").has_value(), "缺少 T 与 Z 被拒绝");
    check(!sp::parseRfc3339("2026-13-24T03:00:00Z").has_value(), "非法月份被拒绝");
    check(!sp::parseRfc3339("2026-09-24T03:00:00").has_value(), "缺少时区被拒绝");

    // B5-6.1-10：HTTP `Date` 用 IMF-fixdate（RFC 9110 §10.2.2），固定英文周/月名与
    // GMT，不依赖进程 locale。下面核验 epoch、已知日期及非 C locale 下仍一致。
    check(sp::formatImfFixdate(sp::TimePoint{std::chrono::seconds{0}}) ==
              "Thu, 01 Jan 1970 00:00:00 GMT",
          "IMF-fixdate: epoch");
    check(sp::formatImfFixdate(*optTime) == "Thu, 24 Sep 2026 03:00:00 GMT",
          "IMF-fixdate: 已知 UTC 时间");
    const std::optional<sp::TimePoint> optSunset =
        sp::parseRfc3339("2027-06-30T23:59:59Z");
    check(optSunset.has_value() &&
              sp::formatImfFixdate(*optSunset) == "Wed, 30 Jun 2027 23:59:59 GMT",
          "IMF-fixdate: 与 AUTH_LEGACY_SUNSET 同格式");
    // 非 C locale（若可用）下输出必须不变：strftime 的 %a/%b 会随 LC_TIME 变化，
    // 本实现用固定常量，故强制进程 locale 后仍须逐字节相同。
    {
        const char *szOldLocale = ::setlocale(LC_TIME, nullptr);
        const std::string strOldLocale = szOldLocale != nullptr ? szOldLocale : "";
        const std::string strBefore = sp::formatImfFixdate(*optTime);
        const char *szPrev = ::setlocale(LC_ALL, "");
        (void)szPrev;
        const std::string strAfter = sp::formatImfFixdate(*optTime);
        ::setlocale(LC_ALL, strOldLocale.empty() ? "C" : strOldLocale.c_str());
        check(strAfter == "Thu, 24 Sep 2026 03:00:00 GMT" && strAfter == strBefore,
              "IMF-fixdate 不随进程 locale 变化");
    }
}

void testJson() {
    const sp::Json jsFirst = sp::parseJsonStrict(R"({"b":1,"a":{"y":2,"x":[1,2]}})");
    const sp::Json jsSecond = sp::parseJsonStrict(R"({"a":{"x":[1,2],"y":2},"b":1})");
    check(sp::canonicalJson(jsFirst) == sp::canonicalJson(jsSecond), "规范形式与键顺序无关");
    check(sp::jsonDigest(jsFirst) == sp::jsonDigest(jsSecond), "摘要稳定");
    checkThrows([] { sp::parseJsonStrict(R"({"a":1,"a":2})"); }, 400, "invalid_request",
                "重复键被拒绝");
    checkThrows([] { sp::parseJsonStrict(R"({"a":1} trailing)"); }, 400, "invalid_request",
                "尾部多余内容被拒绝");
    checkThrows([] { sp::parseJsonStrict("{invalid}"); }, 400, "invalid_request", "非法 JSON");
    checkThrows(
        [] {
            sp::checkFields(sp::parseJsonStrict(R"({"unknown":1})"), {"known"}, {}, "请求体");
        },
        400, "invalid_request", "未知字段被拒绝");
    checkThrows(
        [] {
            sp::checkFields(sp::parseJsonStrict("{}"), {"known"}, {"known"}, "请求体");
        },
        400, "invalid_request", "缺少必填字段被拒绝");

    // 流式解析与字符串解析行为一致（溢写路径使用）。
    {
        std::istringstream inStream(R"({"b":1,"a":[1,2]})");
        check(sp::parseJsonStrictStream(inStream).at("b") == 1, "流式解析合法 JSON");
    }
    {
        std::istringstream inStream(R"({"a":1,"a":2})");
        checkThrows([&inStream] { sp::parseJsonStrictStream(inStream); }, 400,
                    "invalid_request", "流式解析拒绝重复键");
    }
    {
        std::istringstream inStream("{invalid}");
        checkThrows([&inStream] { sp::parseJsonStrictStream(inStream); }, 400,
                    "invalid_request", "流式解析拒绝非法 JSON");
    }
}

void testAnnotationContract() {
    // JSONL 固定路径。
    check(sp::annotationJsonlPath("annotations/lerobot_events/v1/", 7) ==
              "annotations/lerobot_events/v1/episode-000007.jsonl",
          "标注 JSONL 路径");

    // 事件校验：区间要求 start<end；瞬时要求相等；越界与重复 id 拒绝。
    std::string strError;
    const sp::Json jsOk = sp::parseJsonStrict(R"([
        {"event_id":"e1","kind":"interval","label_id":"0123456789abcdef0123456789abcdef",
         "start_us":100,"end_us":200,"note":"a"},
        {"event_id":"e2","kind":"point","label_id":"0123456789abcdef0123456789abcdef",
         "start_us":300,"end_us":300}])");
    check(sp::validateAnnotationEvents(jsOk, 1000, 500, 512, strError), "合法事件集");
    // label_id 可选：缺省/空串表示 clip 标签尚未提升为项目标签（由 note 承载文本）。
    const sp::Json jsNoLabel = sp::parseJsonStrict(R"([
        {"event_id":"e-nolabel","kind":"point","start_us":10,"end_us":10,
         "note":"未提升标签"}])");
    check(sp::validateAnnotationEvents(jsNoLabel, 1000, 500, 512, strError),
          "缺省 label_id 的事件合法");
    const sp::Json jsEmptyLabel = sp::parseJsonStrict(R"([
        {"event_id":"e-emptylabel","kind":"point","label_id":"",
         "start_us":10,"end_us":10,"note":"未提升标签"}])");
    check(sp::validateAnnotationEvents(jsEmptyLabel, 1000, 500, 512, strError),
          "空 label_id 等价缺省");
    for (const char *szBad : {"NOT-32-HEX", "0123456789ABCDEF0123456789ABCDEF",
                              "0123456789abcdef"}) {
        const sp::Json jsBadLabel = sp::parseJsonStrict(
            std::string(R"([{"event_id":"e-badlabel","kind":"point","label_id":")") + szBad +
            R"(","start_us":10,"end_us":10}])");
        check(!sp::validateAnnotationEvents(jsBadLabel, 1000, 500, 512, strError),
              "非法 label_id 仍被拒");
    }
    const sp::Json jsBadInterval = sp::parseJsonStrict(R"([
        {"event_id":"e1","kind":"interval","label_id":"0123456789abcdef0123456789abcdef",
         "start_us":200,"end_us":100}])");
    check(!sp::validateAnnotationEvents(jsBadInterval, 1000, 500, 512, strError),
          "区间起点不小于终点被拒");
    const sp::Json jsOutOfRange = sp::parseJsonStrict(R"([
        {"event_id":"e1","kind":"point","label_id":"0123456789abcdef0123456789abcdef",
         "start_us":2000,"end_us":2000}])");
    check(!sp::validateAnnotationEvents(jsOutOfRange, 1000, 500, 512, strError),
          "事件超出时长被拒");

    // v2：事件白名单与 attrs —— 未知键/非法值一律拒绝（草稿与提交同一口径，§11.1）。
    const sp::Json jsAttrs = sp::parseJsonStrict(R"([
        {"event_id":"e3","kind":"point","label_id":"0123456789abcdef0123456789abcdef",
         "start_us":10,"end_us":10,"record":"event",
         "attrs":{"arm":"left","object_id":"cup:01"}}])");
    check(sp::validateAnnotationEvents(jsAttrs, 1000, 500, 512, strError), "合法 attrs 事件");
    const sp::Json jsUnknownKey = sp::parseJsonStrict(R"([
        {"event_id":"e4","kind":"point","label_id":"0123456789abcdef0123456789abcdef",
         "start_us":10,"end_us":10,"whatever":1}])");
    check(!sp::validateAnnotationEvents(jsUnknownKey, 1000, 500, 512, strError),
          "事件未知键被拒（草稿阶段即 422）");
    const sp::Json jsBadArm = sp::parseJsonStrict(R"([
        {"event_id":"e5","kind":"point","label_id":"0123456789abcdef0123456789abcdef",
         "start_us":10,"end_us":10,"attrs":{"arm":"middle"}}])");
    check(!sp::validateAnnotationEvents(jsBadArm, 1000, 500, 512, strError), "attrs.arm 非法被拒");
    const sp::Json jsBadObject = sp::parseJsonStrict(R"([
        {"event_id":"e6","kind":"point","label_id":"0123456789abcdef0123456789abcdef",
         "start_us":10,"end_us":10,"attrs":{"object_id":"cup 01"}}])");
    check(!sp::validateAnnotationEvents(jsBadObject, 1000, 500, 512, strError),
          "attrs.object_id 非法字符被拒");

    // v2：episode 记录校验（§11.1）。
    const sp::Json jsEpisodeOk = sp::parseJsonStrict(R"({
        "record":"episode","ontology_version":"event_v2.0",
        "instruction":{"text":"把红色杯子放到盒子里。","lang":"zh","source":"annotator"},
        "outcome":"failure","failures":[{"reason":"missed_grasp","at_us":500}]})");
    check(sp::validateAnnotationEpisode(jsEpisodeOk, 1000, strError), "合法 episode 记录");
    check(!sp::validateAnnotationEpisode(
              sp::parseJsonStrict(R"({"instruction":{"source":"recorder"}})"), 1000, strError),
          "instruction.source 非法被拒");
    check(!sp::validateAnnotationEpisode(sp::parseJsonStrict(R"({"outcome":"maybe"})"), 1000,
                                         strError),
          "outcome 非法被拒");
    check(!sp::validateAnnotationEpisode(
              sp::parseJsonStrict(
                  R"({"outcome":"failure","failures":[{"reason":"x","at_us":2000}]})"),
              1000, strError),
          "failures[].at_us 超出时长被拒");
    // §6.3：失败原因取固定词表（服务端校验），自造取值必须拒绝。
    check(!sp::validateAnnotationEpisode(
              sp::parseJsonStrict(R"({"outcome":"failure","failures":[{"reason":"not_in_vocab"}]})"),
              1000, strError),
          "failures[].reason 不在受控词表被拒");
    check(sp::isAnnotationFailureReason("hardware_error") &&
              !sp::isAnnotationFailureReason("HardwareError"),
          "受控词表大小写敏感");
    check(!sp::validateAnnotationEpisode(sp::parseJsonStrict(R"({"whatever":1})"), 1000, strError),
          "episode 未知字段被拒");

    // 审核上下文校验（方案 §5/§11.5）：submit 只收 ADJUST/RELABEL；独立审核只收
    // ACCEPT/REJECT_DATA/ESCALATE；服务端填写字段一律不接受客户端提供。
    const sp::Json jsReviewAdjust = sp::parseJsonStrict(
        R"({"decision":"ADJUST","adjust_basis":"evidence","rule_ids":["R06"],"reason":"边界偏差"})");
    check(sp::validateAnnotationReview(jsReviewAdjust, true, strError), "submit 的 ADJUST 合法");
    check(!sp::validateAnnotationReview(jsReviewAdjust, false, strError),
          "独立审核不接受 ADJUST");
    check(sp::validateAnnotationReview(
              sp::parseJsonStrict(R"({"decision":"REJECT_DATA","reason":"原始数据不可用"})"), false,
              strError),
          "独立审核的 REJECT_DATA 合法");
    check(!sp::validateAnnotationReview(sp::parseJsonStrict(R"({"decision":"ACCEPT"})"), true,
                                       strError),
          "submit 不接受 ACCEPT");
    check(!sp::validateAnnotationReview(sp::parseJsonStrict(R"({"decision":"ADJUST"})"), true,
                                       strError),
          "ADJUST 缺 adjust_basis 被拒");
    check(!sp::validateAnnotationReview(
              sp::parseJsonStrict(R"({"decision":"RELABEL","adjust_basis":"guess"})"), true,
              strError),
          "adjust_basis 取值非法被拒");
    check(!sp::validateAnnotationReview(
              sp::parseJsonStrict(R"({"decision":"ACCEPT","reviewer_id":"user-x"})"), false,
              strError),
          "客户端不得提供 reviewer_id");
    check(!sp::validateAnnotationReview(
              sp::parseJsonStrict(R"({"decision":"ACCEPT","whatever":1})"), false, strError),
          "审核上下文未知键被拒");
    check(sp::validateAnnotationReview(
              sp::parseJsonStrict(R"({"decision":"ACCEPT","reason":"证据窗口被遮挡"})"), false,
              strError),
          "reason 合法长度通过");
    sp::Json jsManyRules = {{"decision", "ACCEPT"}};
    jsManyRules["rule_ids"] = sp::Json::array();
    for (int i = 0; i < 17; ++i) {
        jsManyRules["rule_ids"].push_back("R" + std::to_string(i));
    }
    check(!sp::validateAnnotationReview(jsManyRules, false, strError),
          "rule_ids 超过 16 项被拒");
    check(!sp::validateAnnotationReview(
              sp::parseJsonStrict(R"({"decision":"ACCEPT","qc_ref":{"annotation_digest":"short"}})"),
              false, strError),
          "qc_ref.annotation_digest 长度非法被拒");

    // §4.3 容量预检的净增计数：新增 v2 条目，移除该 episode 的 v1（惰性迁移）
    // 与旧 v2（同路径替换）；只有 v1 的迁移场景不得按"新增 1 条"计入（满容量会误报 413）。
    const sp::Json jsEntriesNone = sp::parseJsonStrict(R"([{"path":"a"},{"path":"b"}])");
    check(sp::annotationRequiredEntryCount(jsEntriesNone, "ann/v2/e.jsonl", "ann/v1/e.jsonl") == 3,
          "容量预检：无该 episode 条目时净增 1");
    const sp::Json jsEntriesV2 = sp::parseJsonStrict(R"([{"path":"ann/v2/e.jsonl"},{"path":"b"}])");
    check(sp::annotationRequiredEntryCount(jsEntriesV2, "ann/v2/e.jsonl", "ann/v1/e.jsonl") == 2,
          "容量预检：已有 v2 条目时同路径替换、总数不增");
    const sp::Json jsEntriesV1 = sp::parseJsonStrict(R"([{"path":"ann/v1/e.jsonl"},{"path":"b"}])");
    check(sp::annotationRequiredEntryCount(jsEntriesV1, "ann/v2/e.jsonl", "ann/v1/e.jsonl") == 2,
          "容量预检：只有 v1 条目（迁移）时不增（误报点）");
    const sp::Json jsEntriesBoth = sp::parseJsonStrict(
        R"([{"path":"ann/v2/e.jsonl"},{"path":"ann/v1/e.jsonl"},{"path":"b"}])");
    check(sp::annotationRequiredEntryCount(jsEntriesBoth, "ann/v2/e.jsonl", "ann/v1/e.jsonl") == 2,
          "容量预检：v1/v2 同时存在时净减 1");

    // v2 命名空间（标注设计 §4.2：v1/v2 双路径）：`annotationPathPrefixV2` 是**缺省推导**，
    // 引擎实际用配置值 `ANNOTATION_PATH_PREFIX_V2`（缺省即由 v1 推导，可单独覆盖）。
    check(sp::annotationPathPrefixV2("annotations/lerobot_events/v1/") ==
              "annotations/lerobot_events/v2/",
          "v2 命名空间由 v1 前缀推导");

    // JSONL 序列化（v2）：首行恒为 episode 记录，事件按 (start,end,id) 排序并带 record/attrs。
    std::map<std::string, std::string> mapNames{
        {"0123456789abcdef0123456789abcdef", "抓取"}};
    std::string strJsonl;
    check(sp::serializeAnnotationJsonl(7, jsEpisodeOk, jsOk, mapNames, strJsonl, strError),
          "序列化 v2 JSONL");
    check(strJsonl.find("\"record\":\"episode\"") != std::string::npos &&
              strJsonl.find("\"schema_version\":2") != std::string::npos &&
              strJsonl.find("\"label_name\":\"抓取\"") != std::string::npos &&
              strJsonl.find("\"episode_index\":7") != std::string::npos,
          "v2 首行 episode 记录与固化名称");
    check(strJsonl.find("\"record\":\"event\"") != std::string::npos, "v2 事件带 record=event");
    check(strJsonl.back() == '\n', "JSONL 以 LF 结尾");
    std::string strWithAttrs;
    check(sp::serializeAnnotationJsonl(7, sp::Json::object(), jsAttrs, mapNames, strWithAttrs,
                                       strError) &&
              strWithAttrs.find("\"attrs\":{\"arm\":\"left\",\"object_id\":\"cup:01\"}") !=
                  std::string::npos,
          "event attrs 原样保留");
    std::string strEmpty;
    check(sp::serializeAnnotationJsonl(7, sp::Json::object(), sp::Json::array(), mapNames,
                                       strEmpty, strError) &&
              !strEmpty.empty() &&
              strEmpty.find("\"record\":\"episode\"") != std::string::npos,
          "空事件集仍写 episode 记录行（不再是零字节）");

    // 解析：v2 取首行 episode 记录；v1 上转换为各字段 null 且不写回（§4.3）。
    const sp::AnnotationJsonlDoc docV2 = sp::parseAnnotationJsonl(strJsonl);
    check(docV2.m_bHasEpisodeRecord && docV2.m_nSchemaVersion == 2 &&
              docV2.m_jsEvents.size() == 2 &&
              docV2.m_jsEvents[0]["start_us"].get<uint64_t>() == 100,
          "v2 解析取 episode 记录与事件");
    check(docV2.m_jsEpisode["outcome"].is_string() &&
              docV2.m_jsEpisode["outcome"].get<std::string>() == "failure",
          "v2 解析保留 outcome");
    const sp::AnnotationJsonlDoc docV1 = sp::parseAnnotationJsonl(
        "{\"schema_version\":1,\"event_id\":\"e1\",\"kind\":\"point\","
        "\"label_id\":\"0123456789abcdef0123456789abcdef\",\"label_name\":\"抓取\","
        "\"start_us\":5,\"end_us\":5,\"note\":\"\"}\n");
    check(!docV1.m_bHasEpisodeRecord && docV1.m_nSchemaVersion == 1 &&
              docV1.m_jsEpisode["instruction"].is_null() &&
              docV1.m_jsEpisode["outcome"].is_null() && docV1.m_jsEvents.size() == 1,
          "v1 上转换为 episode 字段 null");

    // 合法 JSON 但非法形状/字段类型必须进入领域错误边界。
    for (const std::string &strBad : std::vector<std::string>{
             "\"abc\"\n", "[]\n", "null\n", "42\n", "{\"record\":[]}\n",
             "{\"record\":\"episode\",\"schema_version\":[]}\n",
             "{\"record\":\"episode\",\"schema_version\":18446744073709551615}\n",
             "{\"event_id\":[]}\n", "{\"note\":null}\n",
             "{\"start_us\":\"1\"}\n", "{\"end_us\":-1}\n", "{\"start_us\":1.5}\n"}) {
        bool bClassified = false;
        try {
            (void)sp::parseAnnotationJsonl(strBad);
        } catch (const sp::Error &error) {
            bClassified = error.m_nStatus == 500 && error.m_strCode == "internal_error" &&
                          std::string(error.what()).find("标注 JSONL 损坏") != std::string::npos;
        } catch (...) {
        }
        check(bClassified, "损坏 JSONL 返回可定位的 sp::Error: " + strBad);
    }

    // 标签校验：颜色格式、名称折叠后唯一、ID 唯一。
    const sp::Json jsLabels = sp::parseJsonStrict(R"([
        {"name":"抓取","color":"#ff0000","active":true},
        {"name":"放置","color":"#00FF00","active":false}])");
    check(sp::validateAnnotationLabels(jsLabels, 64, strError), "合法标签集");
    const sp::Json jsDup = sp::parseJsonStrict(R"([
        {"name":"Grasp","color":"#ff0000"},
        {"name":"grasp","color":"#00ff00"}])");
    check(!sp::validateAnnotationLabels(jsDup, 64, strError), "标签名折叠后重复被拒");
    const sp::Json jsBadColor = sp::parseJsonStrict(R"([{"name":"x","color":"red"}])");
    check(!sp::validateAnnotationLabels(jsBadColor, 64, strError), "非法颜色被拒");

    // LeRobot v3 数据集根识别：唯一根 + 必需 parquet/mp4。
    const sp::Json jsEntries = sp::parseJsonStrict(R"([
        {"path":"ds/meta/info.json","role":"raw","blob_id":"11111111111111111111111111111111"},
        {"path":"ds/meta/episodes/chunk-000/file-000.parquet","role":"raw","blob_id":"22222222222222222222222222222222"},
        {"path":"ds/data/chunk-000/file-000.parquet","role":"raw","blob_id":"33333333333333333333333333333333"},
        {"path":"ds/videos/cam0/chunk-000/file-000.mp4","role":"raw","blob_id":"44444444444444444444444444444444"}])");
    std::string strRoot;
    std::string strReason;
    check(sp::detectLeRobotV3DatasetRoot(jsEntries, strRoot, strReason) && strRoot == "ds/",
          "识别 LeRobot v3 根");
    const sp::Json jsNoVideo = sp::parseJsonStrict(R"([
        {"path":"meta/info.json","role":"raw","blob_id":"11111111111111111111111111111111"},
        {"path":"meta/episodes/chunk-000/file-000.parquet","role":"raw","blob_id":"22222222222222222222222222222222"},
        {"path":"data/chunk-000/file-000.parquet","role":"raw","blob_id":"33333333333333333333333333333333"}])");
    check(!sp::detectLeRobotV3DatasetRoot(jsNoVideo, strRoot, strReason), "缺少视频被拒");
    check(sp::rawMappingDigest(jsEntries).size() == 64, "原始映射指纹为 SHA-256");
    for (const std::string &strBad : std::vector<std::string>{
             "null", "{}", "[null]", "[[]]", "[\"abc\"]",
             "[{\"role\":[],\"path\":[]}]",
             "[{\"role\":\"raw\",\"path\":[],\"blob_id\":\"b\"}]",
             "[{\"role\":\"raw\",\"path\":\"a\",\"blob_id\":[]}]",
             "[{\"role\":\"raw\",\"path\":\"a\"}]"}) {
        const sp::Json jsBad = sp::parseJsonStrict(strBad);
        strRoot = "stale-root";
        strReason.clear();
        check(!sp::detectLeRobotV3DatasetRoot(jsBad, strRoot, strReason) &&
                  strRoot.empty() && !strReason.empty(),
              "畸形 Manifest 能力检查返回 false 与原因: " + strBad);
        bool bClassified = false;
        try {
            (void)sp::rawMappingDigest(jsBad);
        } catch (const sp::Error &error) {
            bClassified = error.m_strCode == "invalid_manifest";
        } catch (...) {
        }
        check(bClassified, "畸形映射摘要返回 invalid_manifest: " + strBad);
    }
    for (const sp::Json &jsBad : {sp::Json(), sp::Json::array({nullptr}),
                                  sp::Json::array({{{"path", sp::Json::array()}}})}) {
        bool bClassified = false;
        try {
            (void)sp::annotationRequiredEntryCount(jsBad, "v2", "v1");
        } catch (const sp::Error &error) {
            bClassified = error.m_strCode == "invalid_manifest";
        } catch (...) {
        }
        check(bClassified, "畸形容量预检返回 invalid_manifest");
    }

}

void testHttpRequest() {
    sp::HttpRequest request;
    const std::string strHead =
        "PUT /v1/uploads/abc/parts/0 HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n"
        "X-Content-SHA256: deadbeef\r\n\r\n";
    const sp::ParseOutcome outcome = sp::parseRequestHead(strHead, request);
    check(outcome.m_bComplete, "解析请求头");
    check(request.m_strMethod == "PUT" && request.m_strPath == "/v1/uploads/abc/parts/0",
          "解析方法与路径");
    check(request.m_u64ContentLength == 10 && request.m_bHasBody, "解析 Content-Length");
    check(request.m_bKeepAlive, "HTTP/1.1 默认 keep-alive");
    check(request.headerOr("x-content-sha256") == "deadbeef", "请求头大小写无关");

    sp::HttpRequest requestChunked;
    const std::string strChunked =
        "POST /v1/packages HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    check(sp::parseRequestHead(strChunked, requestChunked).m_bBadRequest,
          "拒绝 Transfer-Encoding");

    // 路径百分号解码：普通字符解码后接受（浏览器/SDK 编码空格、Unicode 等），
    // 但会改变路由段结构的编码分隔符与 dot segment 一律拒绝。
    sp::HttpRequest requestEncoded;
    const std::string strEncoded = "GET /v1/blobs/%61bc HTTP/1.1\r\n\r\n";
    check(sp::parseRequestHead(strEncoded, requestEncoded).m_bComplete &&
              requestEncoded.m_strPath == "/v1/blobs/abc",
          "百分号编码的普通字符解码后接受");

    sp::HttpRequest requestEncodedSlash;
    check(sp::parseRequestHead("GET /v1/blobs/a%2Fb HTTP/1.1\r\n\r\n", requestEncodedSlash)
              .m_bBadRequest,
          "拒绝百分号编码的斜杠");

    // 路径中的反斜杠编码与斜杠同等对待：解码后会改变路由段结构。
    sp::HttpRequest requestEncodedBackslash;
    check(sp::parseRequestHead("GET /v1/blobs/a%5Cb HTTP/1.1\r\n\r\n", requestEncodedBackslash)
              .m_bBadRequest,
          "拒绝百分号编码的反斜杠（路径）");

    // SR1110-R03：path 与 query 分开解析。列表游标形如 `package_id/episode_index`，
    // 常规 URL 编码（requests 的 params、URLSearchParams）会把它写成 `%2F`；它只是
    // 查询参数的数据，不能按路径分隔符拒绝。同样的编码出现在 path 中仍然拒绝。
    const auto fnHead = [](const std::string &strTarget) {
        return "GET " + strTarget + " HTTP/1.1\r\n\r\n";
    };
    const auto fnQuerySeparator = [&fnHead](const std::string &strSeparatorEncoded,
                                            const std::string &strSeparatorDecoded) {
        const std::string strCursorEncoded = std::string(32, 'a') + strSeparatorEncoded + "7";
        const std::string strCursorPlain = std::string(32, 'a') + strSeparatorDecoded + "7";
        const std::string strCase = "query 中的 " + strSeparatorEncoded;
        sp::HttpRequest requestQuerySeparator;
        const sp::ParseOutcome resQuerySeparator = sp::parseRequestHead(
            fnHead("/v1/quality/episodes?limit=1&cursor=" + strCursorEncoded),
            requestQuerySeparator);
        check(resQuerySeparator.m_bComplete && !resQuerySeparator.m_bBadRequest,
              strCase + " 不拒绝请求");
        check(requestQuerySeparator.m_strPath == "/v1/quality/episodes",
              strCase + " 不改变 path");
        check(requestQuerySeparator.m_strQuery == "limit=1&cursor=" + strCursorEncoded,
              strCase + " 保留 query 原始编码");
        check(requestQuerySeparator.queryValue("cursor").value_or("") == strCursorPlain,
              strCase + " 按参数语义解码为数据");
        check(requestQuerySeparator.queryValue("limit").value_or("") == "1",
              strCase + " 不干扰同串其它参数");
    };
    fnQuerySeparator("%2F", "/");   // 与 requests/URLSearchParams 的实际输出一致
    fnQuerySeparator("%2f", "/");   // 大小写等价
    fnQuerySeparator("%5C", "\\");  // 反斜杠编码在 query 中同样只是数据
    fnQuerySeparator("%5c", "\\");  // 大小写等价

    // query 中的 `%26`/`%3D` 同样是数据：解码后不得重新切分参数或键值对。
    sp::HttpRequest requestQueryDelimiters;
    check(sp::parseRequestHead(fnHead("/v1/packages?q=a%26b%3Dc&limit=10"),
                               requestQueryDelimiters)
              .m_bComplete,
          "query 接受编码的 & 与 =");
    check(requestQueryDelimiters.queryParams().size() == 2 &&
              requestQueryDelimiters.queryValue("q").value_or("") == "a&b=c" &&
              requestQueryDelimiters.queryValue("limit").value_or("") == "10",
          "query 中的 %26/%3D 解码为数据（不重新切分参数）");

    // 只解码一次：`%252F` 在 query 中是字面 `%2F`，不得做第二次 URL 解码。
    sp::HttpRequest requestDoubleEncoded;
    check(sp::parseRequestHead(fnHead("/v1/quality/episodes?cursor=a%252Fb"),
                               requestDoubleEncoded)
              .m_bComplete &&
              requestDoubleEncoded.queryValue("cursor").value_or("") == "a%2Fb",
          "%252F 在 query 中只解码一次（保留 %2F 字面量）");
    // path 中的双重编码同样只解码一次：解出字面 `%2F`，不当作分隔符二次解码。
    sp::HttpRequest requestPathDoubleEncoded;
    check(sp::parseRequestHead("GET /v1/blobs/a%252Fb HTTP/1.1\r\n\r\n",
                               requestPathDoubleEncoded)
              .m_bComplete &&
              requestPathDoubleEncoded.m_strPath == "/v1/blobs/a%2Fb",
          "path 中的 %252F 只解码一次（得到字面 %2F）");

    // query 中的非法百分号编码仍然返回 400：请求头解析通过，取参数时抛 invalid_request。
    for (const char *szBadEscape : {"%2", "%zz", "%2G"}) {
        sp::HttpRequest requestBadQuery;
        check(sp::parseRequestHead(fnHead(std::string("/v1/packages?q=") + szBadEscape),
                                   requestBadQuery)
                  .m_bComplete,
              std::string("query 非法百分号编码 ") + szBadEscape + " 不影响请求头解析");
        checkThrows([&requestBadQuery] { (void)requestBadQuery.queryParams(); }, 400,
                    "invalid_request",
                    std::string("query 非法百分号编码 ") + szBadEscape + " 返回 400");
    }

    // 只按**第一个** `?` 拆分：其后的 `?` 属于 query 数据（path 不受影响）。
    sp::HttpRequest requestSecondQuestion;
    check(sp::parseRequestHead(fnHead("/v1/packages?q=a?b&limit=5"), requestSecondQuestion)
              .m_bComplete &&
              requestSecondQuestion.m_strPath == "/v1/packages" &&
              requestSecondQuestion.queryValue("q").value_or("") == "a?b" &&
              requestSecondQuestion.queryValue("limit").value_or("") == "5",
          "按第一个 ? 拆分 path/query（后续 ? 属于 query 数据）");

    sp::HttpRequest requestEncodedDot;
    check(sp::parseRequestHead("GET /v1/blobs/%2e%2e HTTP/1.1\r\n\r\n", requestEncodedDot)
              .m_bBadRequest,
          "拒绝编码的 dot segment");

    sp::HttpRequest requestBadEncoded;
    check(sp::parseRequestHead("GET /v1/blobs/%zz HTTP/1.1\r\n\r\n", requestBadEncoded)
              .m_bBadRequest,
          "拒绝非法百分号编码");

    // 重复 Content-Length：值一致可接受，值冲突必须拒绝（请求解析歧义）。
    sp::HttpRequest requestDupSame;
    check(sp::parseRequestHead(
              "PUT /x HTTP/1.1\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\n",
              requestDupSame)
              .m_bComplete &&
              requestDupSame.m_u64ContentLength == 5,
          "重复 Content-Length 值一致");
    sp::HttpRequest requestDupConflict;
    check(sp::parseRequestHead(
              "PUT /x HTTP/1.1\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\n",
              requestDupConflict)
              .m_bBadRequest,
          "重复 Content-Length 值冲突被拒绝");

    sp::HttpRequest requestClose;
    const std::string strClose = "GET /v1/packages HTTP/1.1\r\nConnection: close\r\n\r\n";
    sp::parseRequestHead(strClose, requestClose);
    check(!requestClose.m_bKeepAlive, "Connection: close");

    sp::HttpRequest requestQuery;
    const std::string strQuery =
        "GET /v1/packages?device=robot-01&tags.scene=warehouse%20A&limit=10 HTTP/1.1\r\n\r\n";
    sp::parseRequestHead(strQuery, requestQuery);
    const auto mapParams = requestQuery.queryParams();
    check(mapParams.find("device") != mapParams.end() &&
              mapParams.find("device")->second == "robot-01",
          "解析查询参数");
    check(mapParams.find("tags.scene")->second == "warehouse A", "查询参数百分号解码");
    check(requestQuery.queryValue("limit").value_or("") == "10", "查询参数取值");

    // B5-6.1-11：重复 query 键取**第一个**值（历史行为，头文件注释曾写"最后一个"）。
    // 既有调用依赖首值，修正注释而非改变行为。
    sp::HttpRequest requestDupQuery;
    sp::parseRequestHead("GET /v1/packages?k=first&k=second HTTP/1.1\r\n\r\n", requestDupQuery);
    check(requestDupQuery.queryValue("k").value_or("") == "first",
          "重复 query 取第一个值");
    check(requestDupQuery.queryParams().count("k") == 2, "重复 query 键全部保留");

    // B5-6.1-05：头值拒绝控制字符（CTL 与 DEL），保留 SP/HTAB/可见字节。
    auto fnHeaderBad = [](const std::string &strHeadInner) {
        sp::HttpRequest requestProbe;
        return sp::parseRequestHead(strHeadInner, requestProbe).m_bBadRequest;
    };
    check(fnHeaderBad("GET /x HTTP/1.1\r\nX-Bad: a\rb\r\n\r\n"), "头值裸 CR 被拒绝");
    check(fnHeaderBad("GET /x HTTP/1.1\r\nX-Bad: a\nb\r\n\r\n"), "头值裸 LF 被拒绝");
    check(fnHeaderBad(std::string("GET /x HTTP/1.1\r\nX-Bad: a") + '\0' + "b\r\n\r\n"),
          "头值 NUL 被拒绝");
    check(fnHeaderBad("GET /x HTTP/1.1\r\nX-Bad: a\x7f" "b\r\n\r\n"), "头值 DEL 被拒绝");
    check(fnHeaderBad("GET /x HTTP/1.1\r\nX-Bad: a\x01" "b\r\n\r\n"), "头值 CTL 被拒绝");
    // 合法：HTAB、可打印空格、obs-text（0x80-0xFF）必须通过。
    {
        sp::HttpRequest requestTab;
        check(sp::parseRequestHead("GET /x HTTP/1.1\r\nX-Ok: a\tb \r\n\r\n", requestTab)
                  .m_bComplete &&
                  requestTab.headerOr("x-ok") == "a\tb",
              "头值 HTAB 与普通字符通过");
        sp::HttpRequest requestObs;
        check(sp::parseRequestHead("GET /x HTTP/1.1\r\nX-Ok: caf\xc3\xa9\r\n\r\n", requestObs)
                  .m_bComplete,
              "头值 obs-text（UTF-8 字节）通过");
    }
}

void testRouter() {
    sp::Router router;
    int nCalls = 0;
    router.add({"GET", "/v1/blobs/{id}", {}, true, false, sp::BodyMode::kNone, 0,
                "GET /v1/blobs/{id}", [&nCalls](sp::RequestContext &) { ++nCalls; }});
    router.add({"POST", "/v1/uploads", {}, true, true, sp::BodyMode::kBuffered, 0,
                "POST /v1/uploads", [&nCalls](sp::RequestContext &) { ++nCalls; }});

    std::map<std::string, std::string> mapParams;
    bool bMethodMismatch = false;
    const sp::Route *pRoute =
        router.match("GET", "/v1/blobs/0123456789abcdef0123456789abcdef", mapParams,
                     bMethodMismatch);
    check(pRoute != nullptr && mapParams.at("id") == "0123456789abcdef0123456789abcdef",
          "路由参数匹配");
    check(router.match("GET", "/v1/unknown", mapParams, bMethodMismatch) == nullptr &&
              !bMethodMismatch,
          "未匹配路径");
    check(router.match("DELETE", "/v1/uploads", mapParams, bMethodMismatch) == nullptr &&
              bMethodMismatch,
          "路径匹配但方法不支持");
    const auto vMethods = router.allowedMethods("/v1/uploads");
    check(vMethods.size() == 1 && vMethods.front() == "POST", "Allow 头方法列表");
}

void testTransportDrainBeforeClose() {
    // 字节上界：接收队列堆 32 KiB，预算 8 KiB ⇒ 只丢弃预算内的 8 KiB，其余仍在队列里。
    // 判别点：无字节预算（读到 EOF 为止）会把 32 KiB 全排空，剩余为 0。
    {
        int arrFd[2] = {-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM, 0, arrFd) == 0, "创建 socketpair（字节上界）");
        if (arrFd[0] >= 0) {
            std::unique_ptr<sp::Transport> upTransport = sp::makePlainTransport(arrFd[0]);
            const std::vector<char> vecPayload(32 * 1024, 'x');
            check(::write(arrFd[1], vecPayload.data(), vecPayload.size()) ==
                      static_cast<ssize_t>(vecPayload.size()),
                  "填充接收队列 32 KiB");
            upTransport->drainBeforeClose(std::chrono::steady_clock::now() +
                                              std::chrono::seconds(5),
                                          8ULL * 1024);
            // 剩余量直接读空测得（FIONREAD 在 AF_UNIX 上不可靠）：预算内的 8 KiB 已被
            // 丢弃，其余必须还在队列里。
            size_t nQueued = 0;
            for (;;) {
                char arrRest[8 * 1024];
                const ssize_t nRead = ::recv(arrFd[0], arrRest, sizeof(arrRest), MSG_DONTWAIT);
                if (nRead <= 0) {
                    break;
                }
                nQueued += static_cast<size_t>(nRead);
            }
            check(nQueued == vecPayload.size() - 8 * 1024,
                  "排空字节上界：8 KiB 预算只丢弃 8 KiB（队列剩余 " +
                      std::to_string(nQueued) + " 字节）");
            // 半关写发生在排空之前：对端此时读到 EOF。
            char cByte = 0;
            check(::read(arrFd[1], &cByte, 1) == 0, "排空之前已发 FIN（对端读到 EOF）");
            ::close(arrFd[1]);
        }
    }
    // 时间上界：对端一个字节都不发时，按绝对截止返回——不得无限等待（Slowloris）。
    {
        int arrFd[2] = {-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM, 0, arrFd) == 0, "创建 socketpair（时间上界）");
        if (arrFd[0] >= 0) {
            std::unique_ptr<sp::Transport> upTransport = sp::makePlainTransport(arrFd[1]);
            const auto tpStart = std::chrono::steady_clock::now();
            upTransport->drainBeforeClose(tpStart + std::chrono::milliseconds(150),
                                          64ULL * 1024);
            const auto llElapsedMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - tpStart)
                    .count();
            check(llElapsedMs >= 100 && llElapsedMs < 3000,
                  "排空时间上界：无数据时按截止返回（实测 " + std::to_string(llElapsedMs) +
                      " ms）");
            ::close(arrFd[0]);
        }
    }
}

void testWorkers() {
    sp::Workers workers(2, 8);
    const int nValue = workers.run<int>([] { return 42; });
    check(nValue == 42, "工作线程返回结果");
    bool bThrown = false;
    try {
        workers.run<int>([]() -> int { throw std::runtime_error("boom"); });
    } catch (const std::exception &) {
        bThrown = true;
    }
    check(bThrown, "工作线程异常透传");
}

void testMetrics() {
    sp::Metrics &metrics = sp::Metrics::instance();
    // 比率类指标按 0..1 原值暴露：告警表达式才能直接写文档阈值（< 0.15）。
    metrics.setGaugeDouble("sp_disk_available_ratio", 0.1523);
    metrics.setGauge("sp_write_rejected_capacity_total", 3);
    metrics.increment("sp_db_unavailable_total", 2);

    const std::string strRendered = metrics.render();
    check(strRendered.find("sp_disk_available_ratio 0.152300") != std::string::npos,
          "比率指标按 0..1 浮点渲染（不是万分比整数）");
    check(strRendered.find("sp_write_rejected_capacity_total 3") != std::string::npos,
          "容量拒绝计数渲染");
    check(strRendered.find("sp_db_unavailable_total 2") != std::string::npos,
          "数据库不可用计数渲染");

    // 直方图：累计桶 + +Inf 桶 + _sum/_count，供 histogram_quantile 使用。
    metrics.recordRequest("/v1/uploads/{id}", 200, 0.004);
    metrics.recordRequest("/v1/uploads/{id}", 200, 0.7);
    metrics.recordRequest("/v1/uploads/{id}", 500, 2.0);
    const std::string strHist = metrics.render();
    check(strHist.find("# TYPE sp_request_duration_seconds histogram") != std::string::npos,
          "延迟直方图声明 TYPE");
    check(strHist.find("sp_request_duration_seconds_bucket{route=\"/v1/uploads/{id}\",le=\"0.005\"} 1")
              != std::string::npos,
          "0.005 桶只计入最快请求（累计语义）");
    check(strHist.find("sp_request_duration_seconds_bucket{route=\"/v1/uploads/{id}\",le=\"+Inf\"} 3")
              != std::string::npos,
          "+Inf 桶等于观测总数");
    check(strHist.find("sp_request_duration_seconds_count{route=\"/v1/uploads/{id}\"} 3")
              != std::string::npos,
          "直方图 _count 与观测数一致");
    check(strHist.find("sp_request_errors_total{route=\"/v1/uploads/{id}\"} 1") !=
              std::string::npos,
          "错误计数按路由聚合（500 计入）");
    check(strHist.find("sp_requests_total{route=\"/v1/uploads/{id}\",status=\"200\"} 2") !=
              std::string::npos,
          "请求计数带状态标签");

    // 多路由独立聚合：直方图键必须包含标签。历史上只以指标名为键，首个路由的
    // 标签被保留并套用到后续所有观测，导致按路由的 P95/P99 全部失真。
    metrics.recordRequest("/v1/packages", 200, 0.01);
    metrics.recordRequest("/v1/packages", 200, 0.02);
    const std::string strMulti = metrics.render();
    check(strMulti.find(
              "sp_request_duration_seconds_count{route=\"/v1/packages\"} 2") != std::string::npos,
          "第二个路由的直方图独立聚合（不并入首个路由标签）");
    check(strMulti.find(
              "sp_request_duration_seconds_count{route=\"/v1/uploads/{id}\"} 3") != std::string::npos,
          "首个路由的直方图计数不被后续路由污染");
    check(strMulti.find("sp_request_duration_seconds_bucket{route=\"/v1/uploads/{id}\",le=\"0.005\"} 1")
              != std::string::npos,
          "各路由的桶独立累计");
    check(strMulti.find("sp_request_duration_seconds_bucket{route=\"/v1/packages\",le=\"0.025\"} 2")
              != std::string::npos,
          "第二路由的桶只统计自身观测");
    // TYPE 行对同名指标只声明一次（重复声明会让 Prometheus 抓取失败）。
    size_t nTypeCount = 0;
    for (size_t nPos = strMulti.find("# TYPE sp_request_duration_seconds histogram");
         nPos != std::string::npos;
         nPos = strMulti.find("# TYPE sp_request_duration_seconds histogram", nPos + 1)) {
        ++nTypeCount;
    }
    check(nTypeCount == 1, "同名直方图的 TYPE 行只声明一次");
}

// 决策设计 D5：同名 gauge 在整数/浮点两种存储之间切换时，只保留一种，render 只输出一个
// 样本；NaN 必须渲染成 Prometheus 标准拼写。
void testMetricsGaugeSwitchAndNan() {
    sp::Metrics &metrics = sp::Metrics::instance();
    metrics.setGauge("sp_tmp_bytes", 1234);
    metrics.setGaugeDouble("sp_tmp_bytes", std::numeric_limits<double>::quiet_NaN());
    const std::string strNan = metrics.render();
    check(strNan.find("sp_tmp_bytes NaN") != std::string::npos, "NaN 渲染为标准拼写");
    check(strNan.find("sp_tmp_bytes 1234") == std::string::npos,
          "切换成浮点后不再输出旧整数样本");
    // 只数样本行（"# TYPE sp_tmp_bytes gauge" 不是样本，不能被 find 误计）。
    size_t nSamples = 0;
    std::istringstream streamMetric(strNan);
    for (std::string strLine; std::getline(streamMetric, strLine);) {
        if (strLine.starts_with("sp_tmp_bytes ")) {
            ++nSamples;
        }
    }
    check(nSamples == 1, "同名 gauge 只输出一个样本");

    metrics.setGauge("sp_tmp_bytes", 42);
    const std::string strBack = metrics.render();
    check(strBack.find("sp_tmp_bytes 42") != std::string::npos, "采集恢复后回到整数样本");
    check(strBack.find("sp_tmp_bytes NaN") == std::string::npos, "恢复后不再残留 NaN");
}

// 主机 CPU busy 比例：只使用 /proc/stat 聚合 cpu 行的前 8 个累计计数器；idle/iowait
// 计入分母不计入 busy，guest/guest_nice 不参与。坏样本（缺行/坏值/回退/零增量/溢出）
// 必须是 NaN（未知），绝不能当成 0 busy。用合成夹具覆盖，不依赖真实 /proc 或 sleep。
void testHostCpuMetrics() {
    sp::HostCpuCounters before;
    const std::string strStat =
        "cpu0 9 9 9 9 9 9 9 9 9 9\n"
        "cpu  100 10 20 1000 50 5 3 2 40 41\n"
        "intr 0\n";
    check(sp::parseHostCpuStat(strStat, before), "解析 /proc/stat 聚合 cpu 行");
    check(before.m_arrCounters[0] == 100 && before.m_arrCounters[3] == 1000 &&
              before.m_arrCounters[7] == 2,
          "前 8 个计数器按 user..steal 顺序解析（忽略分核行与 guest 字段）");

    // 区间增量：user +10、idle +100、iowait +20 => 总 130，busy 10。
    sp::HostCpuCounters after = before;
    after.m_arrCounters[0] += 10;
    after.m_arrCounters[3] += 100;
    after.m_arrCounters[4] += 20;
    const double dRatio = sp::hostCpuBusyRatio(before, after);
    check(std::isfinite(dRatio) && std::fabs(dRatio - (10.0 / 130.0)) < 1e-12,
          "busy 比例只计非 idle/iowait 增量");

    // 合法全 idle 区间是 0，不是未知。
    sp::HostCpuCounters idleBefore;
    sp::HostCpuCounters idleAfter;
    idleBefore.m_arrCounters[3] = 100;
    idleAfter.m_arrCounters[3] = 250;
    check(sp::hostCpuBusyRatio(idleBefore, idleAfter) == 0.0,
          "全 idle 区间 busy 合法为 0（非 NaN）");

    check(std::isnan(sp::hostCpuBusyRatio(before, before)), "零区间总增量返回 NaN");
    sp::HostCpuCounters backward = before;
    backward.m_arrCounters[0] -= 1;
    check(std::isnan(sp::hostCpuBusyRatio(before, backward)), "计数器回退返回 NaN");
    sp::HostCpuCounters iowaitBackward = before;
    iowaitBackward.m_arrCounters[4] -= 1;
    check(std::isnan(sp::hostCpuBusyRatio(before, iowaitBackward)),
          "iowait 回退（内核允许）返回 NaN");
    sp::HostCpuCounters overflowBefore;
    sp::HostCpuCounters overflowAfter;
    overflowAfter.m_arrCounters[0] = std::numeric_limits<uint64_t>::max();
    overflowAfter.m_arrCounters[1] = 1;
    check(std::isnan(sp::hostCpuBusyRatio(overflowBefore, overflowAfter)),
          "累计增量求和溢出返回 NaN");

    sp::HostCpuCounters parsed;
    check(!sp::parseHostCpuStat("intr 0\n", parsed), "缺少聚合 cpu 行返回未知");
    check(!sp::parseHostCpuStat("cpu  1 2 3 4 5 6 7\n", parsed), "字段不足 8 个返回未知");
    check(!sp::parseHostCpuStat("cpu  1 2 3 4 5 6 7 x\n", parsed), "非数字字段返回未知");
    check(!sp::parseHostCpuStat("cpu  -1 2 3 4 5 6 7 8\n", parsed), "负值字段返回未知");
    check(!sp::parseHostCpuStat("cpu  18446744073709551616 2 3 4 5 6 7 8\n", parsed),
          "单个计数器超过 uint64 返回未知");
    check(!sp::parseHostCpuStat("cpu\n", parsed), "空聚合行返回未知");

    // 与既有临时指标一致的新鲜度语义：首次采样与超过三倍刷新周期均为未知。
    check(!sp::metricsSampleFresh(1000, 0, 5), "从未采样视为过期");
    check(sp::metricsSampleFresh(1000, 1000, 5), "刚采样视为新鲜");
    check(sp::metricsSampleFresh(16000, 1000, 5), "恰为三倍刷新周期仍新鲜");
    check(!sp::metricsSampleFresh(16001, 1000, 5), "超过三倍刷新周期视为过期");
    check(sp::metricsSampleFresh(500, 1000, 5), "时钟回拨按 0 龄处理");

    sp::Metrics::instance().setGaugeDouble("sp_host_cpu_busy_ratio",
                                           std::numeric_limits<double>::quiet_NaN());
    check(sp::Metrics::instance().render().find("sp_host_cpu_busy_ratio NaN") !=
              std::string::npos,
          "未知 CPU 样本渲染为 NaN（不是 0）");
}

// 决策设计 D5：readiness 的存储侧判据与临时字节统计都由 BlobStore 提供（API 层不拼路径、
// 不做系统调用）；目录不存在是 0，目录不可读必须抛出而不是当成 0。
void testTemporaryScanConcurrentRemoval(const fs::path &pathRoot) {
    const fs::path pathBase = pathRoot / "scan-removal";
    for (const bool bDirectory : {false, true}) {
        fs::remove_all(pathBase);
        fs::create_directories(pathBase / "upload");
        std::ofstream(pathBase / "stable") << "12345";
        std::ofstream(pathBase / "upload" / "part") << "123";
        bool bRemoved = false;
        bool bOk = false;
        try {
            const uint64_t u64Bytes = sp::directoryBytesStrictForTest(
                pathBase, [&](const fs::path &pathEntry) {
                    if ((bDirectory && pathEntry.filename() == "upload") ||
                        (!bDirectory && pathEntry.filename() == "part")) {
                        fs::remove_all(pathEntry);
                        bRemoved = true;
                    }
                });
            bOk = u64Bytes == 5;
        } catch (const std::system_error &) {
        }
        check(bRemoved && bOk, bDirectory ? "扫描中删除会话目录仍统计稳定文件"
                                         : "扫描中分片 rename/unlink 不使临时样本未知");
    }
    fs::remove_all(pathBase);
}

void testBlobStoreReadinessAndTmpBytes(const fs::path &pathRoot) {
    const fs::path pathBase = pathRoot / "blobstore-ready";
    fs::remove_all(pathBase);
    fs::create_directories(pathBase / "tmp" / "upload-1");
    fs::create_directories(pathBase / "http");
    sp::Config config;
    config.m_pathRoot = pathBase;
    sp::BlobStore store(config);

    std::string strDetail;
    check(store.checkReady(strDetail), "可写根目录 readiness 存储侧为真");
    check(strDetail == "ok", "可写时详情文本为 ok");

    {
        std::ofstream(pathBase / "tmp" / "upload-1" / "0.part") << std::string(10, 'a');
        std::ofstream(pathBase / "http" / "body-0123456789abcdef0123456789abcdef.tmp")
            << std::string(5, 'b');
    }
    check(store.tmpBytes() == 15, "tmp 与 http 两个目录的普通文件字节都计入");
    fs::create_symlink(pathBase / "tmp" / "upload-1" / "0.part", pathBase / "http" / "link.tmp");
    check(store.tmpBytes() == 15, "符号链接不跟随、不重复计入");

    // 目录不存在：确实没有临时文件（0），不是采集失败。
    fs::remove_all(pathBase / "http");
    check(store.tmpBytes() == 10, "http 目录不存在按 0 计");

    // 目录不可读：必须抛出（调用方据此输出 NaN），不能静默返回 0。
    fs::permissions(pathBase / "tmp", fs::perms::none);
    bool bThrew = false;
    try {
        (void)store.tmpBytes();
    } catch (const std::system_error &) {
        bThrew = true;
    }
    check(bThrew, "不可读目录的临时字节采集抛出而不是返回 0");
    fs::permissions(pathBase / "tmp", fs::perms::owner_all);

    fs::permissions(pathBase, fs::perms::owner_read | fs::perms::owner_exec);
    check(!store.checkReady(strDetail), "只读根目录 readiness 存储侧为假");
    check(strDetail == "数据目录不可写", "不可写时保持原详情文本");
    fs::permissions(pathBase, fs::perms::owner_all);
    fs::remove_all(pathBase);
}
// B5-6.1-04：HTTP 请求体溢写前的容量预约。reserveForWrite 必须原子地"检查 + 计入"，
// 否则多个并发溢写的连接会分别通过检查后一起把磁盘写到 MIN_FREE_RATIO 以下（判据点名的
// "并发预约"）。这里不依赖 HTTP，直接压 BlobStore 的预约接口。
void testBlobStoreWriteReservation(const fs::path &pathRoot) {
    const fs::path pathBase = pathRoot / "blobstore-reserve";
    fs::remove_all(pathBase);
    fs::create_directories(pathBase);

    std::error_code resEc;
    const fs::space_info infoSpace = fs::space(pathBase, resEc);
    check(!resEc, "读取预约测试根目录所在文件系统的容量");
    if (resEc) {
        return;
    }
    const uint64_t u64Avail = static_cast<uint64_t>(infoSpace.available);
    const uint64_t u64Capacity = static_cast<uint64_t>(infoSpace.capacity);

    sp::Config config;
    config.m_pathRoot = pathBase;
    // 预算 = 当前全部可用字节：把阈值压到 0 后，"超预算"这一支完全由本次预约决定，
    // 断言不依赖磁盘此刻还剩多少。
    config.m_dMinFreeRatio = 0.0;
    config.m_dWarnFreeRatio = 0.0;
    sp::BlobStore store(config);

    // (1) 预约超过可用空间 → 507 insufficient_storage（不是 500）。
    checkThrows([&] { (void)store.reserveForWrite(u64Avail + (1ULL << 30)); }, 507,
                "insufficient_storage", "预约超过可用空间 → 507 insufficient_storage");
    // 失败的预约不得留在计数器里：紧接着一整笔"可用空间"仍然可预约（边界恰好通过）。
    {
        sp::BlobStore::WriteReserve guardFull = store.reserveForWrite(u64Avail);
        check(true, "失败预约不污染预留计数（边界预约仍成功）");
    }
    // 比例分支：写入后可用比例低于 MIN_FREE_RATIO 也必须 507。
    const double dFreeRatio = static_cast<double>(u64Avail) / static_cast<double>(u64Capacity);
    if (u64Capacity > 0 && dFreeRatio + 0.02 < 1.0) {
        sp::Config configHigh = config;
        configHigh.m_dMinFreeRatio = dFreeRatio + 0.005;
        configHigh.m_dWarnFreeRatio = dFreeRatio + 0.01;
        sp::BlobStore storeHigh(configHigh);
        checkThrows([&] { (void)storeHigh.reserveForWrite(u64Capacity / 100); }, 507,
                    "insufficient_storage", "写入后比例低于 MIN_FREE_RATIO → 507");
    }

    // (2) 并发预约：8 个线程同时各请求 2/3 可用空间。检查与计入若不在同一把锁内，多个
    //     线程会一起通过检查（2/3 + 2/3 > 1），总预约越过可用空间；原子实现只能放行一个。
    const uint64_t u64Each = u64Avail * 2 / 3;
    constexpr int kThreads = 8;
    std::atomic<int> nGranted{0};
    std::atomic<int> nRejected{0};
    std::vector<sp::BlobStore::WriteReserve> vHeld;  // 成功者持有到本轮结束，避免提前归还
    std::mutex mtxGate;
    std::condition_variable cvGate;
    bool bGo = false;
    std::mutex mtxDone;
    std::condition_variable cvDone;
    int nDone = 0;
    std::vector<std::thread> vThreads;
    for (int nIndex = 0; nIndex < kThreads; ++nIndex) {
        vThreads.emplace_back([&] {
            {
                std::unique_lock<std::mutex> lkGate(mtxGate);
                cvGate.wait(lkGate, [&] { return bGo; });
            }
            try {
                sp::BlobStore::WriteReserve guardReserve = store.reserveForWrite(u64Each);
                ++nGranted;
                std::lock_guard<std::mutex> lkDone(mtxDone);
                vHeld.push_back(std::move(guardReserve));
            } catch (const sp::Error &errorReserve) {
                if (errorReserve.m_nStatus == 507 &&
                    errorReserve.m_strCode == "insufficient_storage") {
                    ++nRejected;
                }
            }
            {
                std::lock_guard<std::mutex> lkDone(mtxDone);
                ++nDone;
            }
            cvDone.notify_all();
        });
    }
    {
        std::unique_lock<std::mutex> lkDone(mtxDone);
        {
            std::lock_guard<std::mutex> lkGate(mtxGate);
            bGo = true;
        }
        cvGate.notify_all();
        cvDone.wait(lkDone, [&] { return nDone == kThreads; });
    }
    for (std::thread &threadOne : vThreads) {
        threadOne.join();
    }
    check(nGranted.load() == 1, "并发预约只放行一个（2/3 + 2/3 超过可用空间）");
    check(nRejected.load() == kThreads - 1, "其余并发预约全部 507，而不是一起通过检查");
    check(vHeld.size() == 1, "成功者持有预留直到本轮结束");

    // (3) RAII 归还：释放后同一笔仍可再次预约。
    vHeld.clear();
    {
        sp::BlobStore::WriteReserve guardAgain = store.reserveForWrite(u64Each);
        check(true, "释放后可再次预约同一笔");
    }
    fs::remove_all(pathBase);
}

void testStorageErrorMapping() {
    // ENOSPC/EDQUOT 必须映射为 507 insufficient_storage（设计文档 §9.1）：
    // 空间预检查是估算，实际写满时若不映射，客户端会把 500 当作不可重试故障。
    checkThrows([] { sp::throwFsError(ENOSPC, "写入失败"); }, 507, "insufficient_storage",
                "ENOSPC 映射为 507");
    checkThrows([] { sp::throwFsError(EDQUOT, "写入失败"); }, 507, "insufficient_storage",
                "EDQUOT 映射为 507");
    // 其他 errno 仍是普通系统错误（500），不能伪装成容量问题。
    bool bOtherIsNotSpError = false;
    try {
        sp::throwFsError(EACCES, "写入失败");
    } catch (const sp::Error &) {
        bOtherIsNotSpError = false;
    } catch (const std::system_error &) {
        bOtherIsNotSpError = true;
    }
    check(bOtherIsNotSpError, "非容量错误不映射为 507");
}

void testNodeNotMemberMapping() {
    // W4：被移除节点的对外契约（docs/api.md「被移除节点（503 node_not_member）」）。
    // 引擎在 ready() 里给出 detail=node_not_member，在 commit() 返回
    // {"ok":false,"code":"node_not_member",...}；各写方法把它包成 EngineResult 时用的状态
    // 取决于调用位置，因此这里按**两种真实形状**（409 与 503）覆盖，对外必须一律是 503 +
    // 固定正文：客户端按该 code 判终态，重试无意义。
    const sp::Json jsCanonical =
        sp::parseJsonStrict(R"({"error":{"code":"node_not_member","message":")" +
                            std::string(sp::kNodeNotMemberMessage) + R"("}})");

    const sp::engine::EngineResult resConflict = {
        409,
        {{"error",
          {{"code", "node_not_member"}, {"message", "本节点已不在集群投票集中，拒绝写入"}}}}};
    const sp::engine::EngineResult resMapped = sp::normalizeEngineFailure(resConflict);
    check(resMapped.m_nStatus == 503, "node_not_member 业务失败（409 形状）映射为 503");
    check(resMapped.m_jsBody == jsCanonical, "node_not_member 响应体为契约固定形状");

    const sp::engine::EngineResult resUnavailable = {
        503, {{"error", {{"code", "node_not_member"}, {"message", "引擎侧另一种措辞"}}}}};
    const sp::engine::EngineResult resMappedAlready = sp::normalizeEngineFailure(resUnavailable);
    check(resMappedAlready.m_nStatus == 503, "已带 503 的 node_not_member 仍是 503");
    check(resMappedAlready.m_jsBody == jsCanonical, "已带 503 的消息同样改写为契约固定正文");

    // 只映射该码：既有错误状态与正文必须逐字节保持，不能被顺手改写。
    const sp::engine::EngineResult resStorage = {
        507, {{"error", {{"code", "insufficient_storage"}, {"message", "容量不足，写入被拒绝"}}}}};
    const sp::engine::EngineResult resStorageOut = sp::normalizeEngineFailure(resStorage);
    check(resStorageOut.m_nStatus == 507 && resStorageOut.m_jsBody == resStorage.m_jsBody,
          "507 insufficient_storage 映射不变");

    const sp::engine::EngineResult resDb = {
        503, {{"error", {{"code", "database_unavailable"}, {"message", "写入未达多数派"}}}}};
    const sp::engine::EngineResult resDbOut = sp::normalizeEngineFailure(resDb);
    check(resDbOut.m_nStatus == 503 && resDbOut.m_jsBody == resDb.m_jsBody,
          "503 database_unavailable 正文与状态不变");

    const sp::engine::EngineResult resState = {
        409, {{"error", {{"code", "invalid_state"}, {"message", "状态不允许该操作"}}}}};
    const sp::engine::EngineResult resStateOut = sp::normalizeEngineFailure(resState);
    check(resStateOut.m_nStatus == 409 && resStateOut.m_jsBody == resState.m_jsBody,
          "409 invalid_state 不被改写为 503");

    // 成功响应与无 error 体的响应必须原样通过（规范化不能把 2xx 变成错误）。
    const sp::engine::EngineResult resOk = {200, {{"package_id", "p"}}};
    const sp::engine::EngineResult resOkOut = sp::normalizeEngineFailure(resOk);
    check(resOkOut.m_nStatus == 200 && resOkOut.m_jsBody == resOk.m_jsBody,
          "200 成功响应原样通过");
}

void testNetaddr() {
    // 可信代理下的客户端来源解析（登录限流的 IP 维度，§8.3）。
    check(sp::isIpLiteral("127.0.0.1"), "IPv4 字面量");
    check(sp::isIpLiteral("::1"), "IPv6 字面量");
    check(!sp::isIpLiteral("localhost"), "主机名不是 IP 字面量");
    check(!sp::isIpLiteral("127.0.0.1:8080"), "带端口不算 IP 字面量");
    check(sp::isIpCidr("10.0.0.0/8") && sp::isIpCidr("127.0.0.1") && sp::isIpCidr("::1/128"),
          "IP 与 CIDR 均可作为可信代理项");
    check(!sp::isIpCidr("10.0.0.0/33") && !sp::isIpCidr("garbage") && !sp::isIpCidr("/8"),
          "非法 CIDR 被拒");
    check(sp::ipInCidr("10.1.2.3", "10.0.0.0/8"), "IPv4 落在 CIDR 内");
    check(!sp::ipInCidr("11.1.2.3", "10.0.0.0/8"), "IPv4 不在 CIDR 内");
    check(sp::ipInCidr("192.168.1.5", "192.168.1.5"), "单地址按满前缀匹配");
    check(!sp::ipInCidr("::ffff:10.1.2.3", "10.0.0.0/8"), "不做跨族映射匹配（保守）");
    check(sp::ipInCidr("::1", "::1/128"), "IPv6 落在 CIDR 内");

    const std::vector<std::string> vTrusted = {"127.0.0.1", "10.0.0.0/8"};
    check(sp::resolveClientIp("127.0.0.1", "203.0.113.7", vTrusted) == "203.0.113.7",
          "可信对端：取 XFF 里的客户端");
    check(sp::resolveClientIp("203.0.113.9", "1.2.3.4", vTrusted) == "203.0.113.9",
          "不可信对端：忽略 XFF（防伪造）");
    check(sp::resolveClientIp("127.0.0.1", "", vTrusted) == "127.0.0.1", "无 XFF 时用对端地址");
    check(sp::resolveClientIp("127.0.0.1", "203.0.113.7, 10.0.0.5", vTrusted) == "203.0.113.7",
          "多级代理：从右往左跳过可信代理");
    check(sp::resolveClientIp("127.0.0.1", "evil", vTrusted) == "127.0.0.1",
          "XFF 非法项不被采信（退回对端）");
    check(sp::resolveClientIp("unknown", "203.0.113.7", vTrusted).empty(),
          "对端不是合法 IP 时不给来源（不并桶）");

    // 来源地址必须规范化——否则同一 IPv6 地址的多种写法会各占一个限流桶，
    // 客户端只轮换大小写/压缩形式即可绕过 IP 维度限流。
    const char *const arrIpv6Variants[] = {
        "2001:db8::1", "2001:0db8::1", "2001:0DB8::1",
        "2001:0db8:0000:0000:0000:0000:0000:0001", "2001:db8:0:0:0:0:0:1"};
    const std::string strCanonical = sp::resolveClientIp("127.0.0.1", arrIpv6Variants[0], vTrusted);
    check(strCanonical == "2001:db8::1", "IPv6 来源规范化为压缩小写形式");
    for (const char *const strVariant : arrIpv6Variants) {
        check(sp::resolveClientIp("127.0.0.1", strVariant, vTrusted) == strCanonical,
              std::string("IPv6 同址异写法归一到同一来源：") + strVariant);
    }
    check(sp::canonicalizeIp("::FFFF:203.0.113.7") == sp::canonicalizeIp("::ffff:203.0.113.7"),
          "IPv4-mapped 写法同样归一");
    check(sp::canonicalizeIp("203.0.113.7") == "203.0.113.7", "IPv4 规范化保持点分十进制");
    check(sp::canonicalizeIp("garbage").empty(), "非法输入返回空串");
    check(sp::resolveClientIp("127.0.0.1", "::1", vTrusted) == "::1", "IPv6 回环规范化");
}


void testSanitizeRecursive() {
    const sp::Json jsInput = sp::parseJsonStrict(
        R"({"details":{"password":"secret123","nested":[{"session_token":"s1"},{"ok":1}]},"name":"ok"})");
    const sp::Json jsResult = sp::sanitize(jsInput);
    check(jsResult["details"]["password"] == "[redacted]", "嵌套 password 应被脱敏");
    check(jsResult["details"]["nested"][0]["session_token"] == "[redacted]",
          "数组内对象的 session_token 应被脱敏");
    check(jsResult["details"]["nested"][1]["ok"] == 1, "数组内非敏感字段应保留");
    check(jsResult["name"] == "ok", "顶层非敏感字段应保留");
}

void testConfig() {
    ::setenv("STORAGE_ROOT", "/tmp/sp-unit", 1);
    ::setenv("PART_SIZE", "67108864", 1);
    ::setenv("MAX_PARTS", "16384", 1);
    ::setenv("MAX_FILE_SIZE", "1099511627776", 1);
    const sp::Config config = sp::Config::fromEnv();
    check(config.m_u64PartSize == 67108864 && config.m_nMaxManifestEntries == 10000,
          "配置默认值");

    // 分片上限必须能覆盖最大文件。
    ::setenv("MAX_FILE_SIZE", "1099511627776", 1);
    ::setenv("PART_SIZE", "67108864", 1);
    ::setenv("MAX_PARTS", "2", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "分片上限与文件上限不匹配时拒绝启动");

    ::setenv("MAX_PARTS", "16384", 1);
    ::setenv("LISTEN_ADDRESS", "0.0.0.0", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "非回环监听必须配置 TLS");
    ::setenv("MAX_PARTS", "16384", 1);
    ::setenv("LISTEN_ADDRESS", "0.0.0.0", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "非回环监听必须配置 TLS");
    ::unsetenv("LISTEN_ADDRESS");

    // 标注 JSONL 前缀可由环境变量配置（lerobot-annotation-design §4.3）；
    // 非法前缀（绝对路径/含 .. /未以 / 结尾）必须启动期拒绝。
    ::setenv("ANNOTATION_PATH_PREFIX", "annotations/custom/v2/", 1);
    check(sp::Config::fromEnv().m_strAnnotationPathPrefix == "annotations/custom/v2/",
          "ANNOTATION_PATH_PREFIX 可配置");
    ::setenv("ANNOTATION_PATH_PREFIX", "../escape/", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "含 .. 的前缀被拒绝");
    ::setenv("ANNOTATION_PATH_PREFIX", "/abs/", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "绝对路径前缀被拒绝");
    ::setenv("ANNOTATION_PATH_PREFIX", "no-trailing-slash", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "未以 / 结尾的前缀被拒绝");
    ::unsetenv("ANNOTATION_PATH_PREFIX");

    // v1/v2 双路径（标注设计 §4.2；方案 §11.8）：v2 缺省由 v1 前缀推导，可用
    // ANNOTATION_PATH_PREFIX_V2 单独覆盖，且与 v1 同样在启动期校验。
    check(sp::Config::fromEnv().m_strAnnotationPathPrefixV2 ==
              "annotations/lerobot_events/v2/",
          "v2 前缀缺省由 v1 推导");
    ::setenv("ANNOTATION_PATH_PREFIX", "annotations/custom/v1/", 1);
    check(sp::Config::fromEnv().m_strAnnotationPathPrefixV2 == "annotations/custom/v2/",
          "v1 前缀自定义时 v2 缺省随之推导");
    ::setenv("ANNOTATION_PATH_PREFIX_V2", "annotations/events_v2/", 1);
    check(sp::Config::fromEnv().m_strAnnotationPathPrefixV2 == "annotations/events_v2/",
          "ANNOTATION_PATH_PREFIX_V2 可单独覆盖 v2");
    ::setenv("ANNOTATION_PATH_PREFIX_V2", "no-trailing-slash", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "未以 / 结尾的 v2 前缀被拒绝");
    ::setenv("ANNOTATION_PATH_PREFIX_V2", "/abs/", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "绝对路径 v2 前缀被拒绝");
    ::setenv("ANNOTATION_PATH_PREFIX_V2", "../escape/", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "含 .. 的 v2 前缀被拒绝");
    ::unsetenv("ANNOTATION_PATH_PREFIX_V2");
    ::unsetenv("ANNOTATION_PATH_PREFIX");

    // AUTH_LEGACY_SUNSET：shadow 窗口的 Sunset 头必须可配（§9），非法值启动期拒绝。
    ::setenv("AUTH_LEGACY_SUNSET", "Wed, 30 Jun 2027 23:59:59 GMT", 1);
    check(sp::Config::fromEnv().m_strLegacySunset == "Wed, 30 Jun 2027 23:59:59 GMT",
          "AUTH_LEGACY_SUNSET 可配置");
    ::setenv("AUTH_LEGACY_SUNSET", "not-a-date", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "非法 Sunset 被拒绝");
    ::unsetenv("AUTH_LEGACY_SUNSET");

    // B5-6.1-01：响应发送绝对截止可配置，范围 1–86400。
    check(sp::Config::fromEnv().m_nResponseTimeoutSeconds == 900, "RESPONSE_TIMEOUT 默认 900");
    ::setenv("RESPONSE_TIMEOUT_SECONDS", "1", 1);
    check(sp::Config::fromEnv().m_nResponseTimeoutSeconds == 1, "RESPONSE_TIMEOUT 最小值 1");
    ::setenv("RESPONSE_TIMEOUT_SECONDS", "86400", 1);
    check(sp::Config::fromEnv().m_nResponseTimeoutSeconds == 86400,
          "RESPONSE_TIMEOUT 最大值 86400");
    ::setenv("RESPONSE_TIMEOUT_SECONDS", "0", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "RESPONSE_TIMEOUT=0 被拒绝（不提供无限）");
    ::setenv("RESPONSE_TIMEOUT_SECONDS", "86401", 1);
    checkThrows([] { sp::Config::fromEnv(); }, 0, "", "RESPONSE_TIMEOUT 超上界被拒绝");
    ::unsetenv("RESPONSE_TIMEOUT_SECONDS");

    // RAFT_SEED_MODE（P5 配置通道）：只由环境显式声明；未设置/空白 -> kAutomatic，
    // 只认 bootstrap / join-learner 两个精确取值，其它非空值启动期拒绝。
    {
        const char *szPrevSeedMode = std::getenv("RAFT_SEED_MODE");
        const char *szPrevClusterNodes = std::getenv("CLUSTER_NODES");
        const char *szPrevNodeId = std::getenv("NODE_ID");
        const char *szPrevEndpoints = std::getenv("CLUSTER_NODE_ENDPOINTS");
        const std::string strPrevSeedMode =
            szPrevSeedMode == nullptr ? std::string() : std::string(szPrevSeedMode);
        const std::string strPrevClusterNodes =
            szPrevClusterNodes == nullptr ? std::string() : std::string(szPrevClusterNodes);
        const std::string strPrevNodeId =
            szPrevNodeId == nullptr ? std::string() : std::string(szPrevNodeId);
        const std::string strPrevEndpoints =
            szPrevEndpoints == nullptr ? std::string() : std::string(szPrevEndpoints);
        ::unsetenv("RAFT_SEED_MODE");
        // 未设置：外部默认为 kAutomatic；程序内直接构造仍是 kLegacyEmbedded。
        check(sp::Config{}.m_eRaftSeedMode == sp::RaftSeedMode::kLegacyEmbedded,
              "程序内构造的 Config 默认 kLegacyEmbedded");
        check(sp::Config::fromEnv().m_eRaftSeedMode == sp::RaftSeedMode::kAutomatic,
              "RAFT_SEED_MODE 未设置 -> kAutomatic");
        // 空串与纯空白都按缺省处理（沿用本文件的环境变量风格）。
        ::setenv("RAFT_SEED_MODE", "", 1);
        check(sp::Config::fromEnv().m_eRaftSeedMode == sp::RaftSeedMode::kAutomatic,
              "RAFT_SEED_MODE 空串 -> kAutomatic");
        ::setenv("RAFT_SEED_MODE", "   ", 1);
        check(sp::Config::fromEnv().m_eRaftSeedMode == sp::RaftSeedMode::kAutomatic,
              "RAFT_SEED_MODE 纯空白 -> kAutomatic");
        // 只认两个精确取值（允许两侧空白）。
        ::setenv("RAFT_SEED_MODE", "bootstrap", 1);
        check(sp::Config::fromEnv().m_eRaftSeedMode == sp::RaftSeedMode::kBootstrap,
              "RAFT_SEED_MODE=bootstrap -> kBootstrap");
        ::setenv("RAFT_SEED_MODE", " join-learner ", 1);
        ::setenv("NODE_ID", "node-1", 1);
        ::setenv("CLUSTER_NODES", "node-1,node-2", 1);
        // 非自身节点必须有端点，否则既有端点校验会先拒绝，测不到模式本身。
        ::setenv("CLUSTER_NODE_ENDPOINTS", "node-2=127.0.0.1:9091", 1);
        check(sp::Config::fromEnv().m_eRaftSeedMode == sp::RaftSeedMode::kJoinLearner,
              "RAFT_SEED_MODE=join-learner（含空白）-> kJoinLearner");
        // 其它非空值一律拒绝，不静默降级。
        for (const char *szMode : {"automatic", "legacy", "BOOTSTRAP", "join", "0", "true"}) {
            ::setenv("RAFT_SEED_MODE", szMode, 1);
            checkThrows([] { (void)sp::Config::fromEnv(); }, 0, "",
                        std::string("RAFT_SEED_MODE 非法值被拒绝: ") + szMode);
        }
        // join-learner：CLUSTER_NODES 必须显式且含本节点之外至少一个不同 ID。
        ::setenv("RAFT_SEED_MODE", "join-learner", 1);
        ::unsetenv("CLUSTER_NODES");
        checkThrows([] { (void)sp::Config::fromEnv(); }, 0, "",
                    "join-learner 缺少显式 CLUSTER_NODES 被拒绝");
        ::setenv("CLUSTER_NODES", "node-1", 1);
        checkThrows([] { (void)sp::Config::fromEnv(); }, 0, "",
                    "join-learner 只有自身被拒绝（无投票者）");
        ::setenv("CLUSTER_NODES", "node-1,node-1", 1);
        checkThrows([] { (void)sp::Config::fromEnv(); }, 0, "",
                    "join-learner 重复 ID 去重后只有自身被拒绝");
        ::setenv("CLUSTER_NODES", "node-2,node-3", 1);
        checkThrows([] { (void)sp::Config::fromEnv(); }, 0, "",
                    "join-learner 缺少自身仍由既有 CLUSTER_NODES 校验拒绝");
        ::setenv("CLUSTER_NODES", "node-1,node-2", 1);
        check(sp::Config::fromEnv().m_eRaftSeedMode == sp::RaftSeedMode::kJoinLearner,
              "join-learner 显式且含其他节点 -> 接受");
        // bootstrap / automatic 不额外收紧节点数（保持既有语义）。
        ::setenv("RAFT_SEED_MODE", "bootstrap", 1);
        ::setenv("CLUSTER_NODES", "node-1", 1);
        check(sp::Config::fromEnv().m_eRaftSeedMode == sp::RaftSeedMode::kBootstrap,
              "bootstrap 单节点仍可用（不新增节点数限制）");
        // 清理：恢复调用前的环境，避免影响后续用例。
        if (szPrevSeedMode == nullptr) ::unsetenv("RAFT_SEED_MODE");
        else ::setenv("RAFT_SEED_MODE", strPrevSeedMode.c_str(), 1);
        if (szPrevClusterNodes == nullptr) ::unsetenv("CLUSTER_NODES");
        else ::setenv("CLUSTER_NODES", strPrevClusterNodes.c_str(), 1);
        if (szPrevNodeId == nullptr) ::unsetenv("NODE_ID");
        else ::setenv("NODE_ID", strPrevNodeId.c_str(), 1);
        if (szPrevEndpoints == nullptr) ::unsetenv("CLUSTER_NODE_ENDPOINTS");
        else ::setenv("CLUSTER_NODE_ENDPOINTS", strPrevEndpoints.c_str(), 1);
    }

    // METRICS_TOKEN 样例占位值是文档公开字符串，必须启动期拒绝；同时验证
    // 测试不会污染外部已有的值。
    const char *szPrevMetricsToken = std::getenv("METRICS_TOKEN");
    const std::string strPrevMetricsToken =
        szPrevMetricsToken == nullptr ? std::string() : std::string(szPrevMetricsToken);
    ::setenv("METRICS_TOKEN", "CHANGE_ME_metrics_token", 1);
    checkThrows([] { (void)sp::Config::fromEnv(); }, 0, "",
                "METRICS_TOKEN 样例占位值被拒绝");
    if (szPrevMetricsToken == nullptr) {
        ::unsetenv("METRICS_TOKEN");
    } else {
        ::setenv("METRICS_TOKEN", strPrevMetricsToken.c_str(), 1);
    }
}

}  // namespace

namespace {

struct TestRecord {
    std::string m_strName;
    int m_nFailures = 0;
};

// 最小 JUnit XML：崩溃时仍保留已跑用例的结果（ctest 只看退出码，报告供排查）。
void writeJunitReport(const std::string &strPath, const std::vector<TestRecord> &vRecords,
                      int nChecks, int nFailures) {
    std::ofstream stream(strPath);
    if (!stream) {
        return;
    }
    stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<testsuites>\n";
    stream << "  <testsuite name=\"storage-unit\" tests=\"" << vRecords.size()
           << "\" failures=\"" << (nFailures > 0 ? 1 : 0) << "\" checks=\"" << nChecks
           << "\">\n";
    for (const TestRecord &record : vRecords) {
        stream << "    <testcase classname=\"storage-unit\" name=\"" << record.m_strName
               << "\"";
        if (record.m_nFailures == 0) {
            stream << "/>\n";
        } else {
            stream << ">\n      <failure message=\"failed checks: "
                   << record.m_nFailures << "\"/>\n    </testcase>\n";
        }
    }
    stream << "  </testsuite>\n</testsuites>\n";
}

}  // namespace

int runHttpServerUnitTests();

int main(int argc, char **argv) {
    // 现场预置入口（python/tests/test_project_keyspace_migration.py 等）：命中环境变量时
    // 只写现场并退出，不跑单测。语义与拆分前 runEngineUnitTests 开头的预置分支一致；
    // 引擎单测已按域拆到独立 ctest 目标，预置入口仍留在 storage-unit 以保持 python
    // 集成用例的调用方式不变。
    if (seedLegacyProjectsForTest()) {
        return 0;
    }
    if (seedRepairSnapshotForTest()) {
        return 0;
    }
    if (seedLegacyManifestForTest()) {
        return 0;
    }
    std::string strFilter;
    std::string strJunitPath;
    for (int nIndex = 1; nIndex < argc; ++nIndex) {
        const std::string strArg = argv[nIndex];
        if (strArg.starts_with("--filter=")) {
            strFilter = strArg.substr(std::string("--filter=").size());
        } else if (strArg.starts_with("--junit=")) {
            strJunitPath = strArg.substr(std::string("--junit=").size());
        }
    }
    std::vector<TestRecord> vRecords;
    const auto fnRun = [&vRecords, &strFilter](const char *szName,
                                               const std::function<void()> &fnTest) {
        const std::string strName = szName;
        if (!strFilter.empty() && strName.find(strFilter) == std::string::npos) {
            return;
        }
        const int nBefore = g_nFailures;
        fnTest();
        vRecords.push_back({strName, g_nFailures - nBefore});
    };
    fnRun("testCapacitySteps", testCapacitySteps);
    fnRun("testMaintenanceDomainIsolation", testMaintenanceDomainIsolation);
    fnRun("testCrypto", testCrypto);
    fnRun("testAccountPolicy", testAccountPolicy);
    fnRun("testProjectPermissions", testProjectPermissions);
    fnRun("testPaths", testPaths);
    fnRun("testRange", testRange);
    fnRun("testConditional", testConditional);
    fnRun("testTime", testTime);
    fnRun("testJson", testJson);
    fnRun("testSanitizeRecursive", testSanitizeRecursive);
    fnRun("testAnnotationContract", testAnnotationContract);
    fnRun("testHttpRequest", testHttpRequest);
    fnRun("testRouter", testRouter);
    fnRun("testTransportDrainBeforeClose", testTransportDrainBeforeClose);
    fnRun("testWorkers", testWorkers);
    fnRun("testMetrics", testMetrics);
    fnRun("testMetricsGaugeSwitchAndNan", testMetricsGaugeSwitchAndNan);
    fnRun("testHostCpuMetrics", testHostCpuMetrics);
    fnRun("testStorageErrorMapping", testStorageErrorMapping);
    fnRun("testNodeNotMemberMapping", testNodeNotMemberMapping);
    fnRun("testConfig", testConfig);
    fnRun("testNetaddr", testNetaddr);

    // BlobStore 用例的测试根（引擎单测已拆到独立 ctest 目标，本目标只保留 BlobStore 两项）。
    // 测试根可经 SP_ENGINE_UNIT_ROOT 覆盖：同机多个 worktree 并行跑 storage-unit 时，
    // 固定的 /tmp/sp-engine-unit 会互相污染（已两次出现与改动无关的 trash 保留期/读隔离
    // 假失败）。默认值不变，单-worktree 场景无需设置。
    const char *szEngineUnitRoot = std::getenv("SP_ENGINE_UNIT_ROOT");
    const char *szEngineUnitDir =
        (szEngineUnitRoot != nullptr && *szEngineUnitRoot != '\0') ? szEngineUnitRoot
                                                                   : "/tmp/sp-engine-unit";
    const std::filesystem::path pathEngineRoot(szEngineUnitDir);
    fnRun("testTemporaryScanConcurrentRemoval",
          [&pathEngineRoot] { testTemporaryScanConcurrentRemoval(pathEngineRoot); });
    fnRun("testBlobStoreReadinessAndTmpBytes",
          [&pathEngineRoot] { testBlobStoreReadinessAndTmpBytes(pathEngineRoot); });
    fnRun("testBlobStoreWriteReservation",
          [&pathEngineRoot] { testBlobStoreWriteReservation(pathEngineRoot); });
    fnRun("runHttpServerUnitTests", [] { g_nFailures += runHttpServerUnitTests(); });

    if (!strJunitPath.empty()) {
        writeJunitReport(strJunitPath, vRecords, g_nChecks, g_nFailures);
    }
    std::cout << (g_nFailures == 0 ? "全部通过" : "存在失败") << ": " << g_nChecks
              << " 项检查，失败 " << g_nFailures << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
