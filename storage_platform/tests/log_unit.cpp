// 日志框架回归：日志实现换成 log4cplus 之后，仍必须满足既有的 JSON 行契约——
// 字段（ts/level/event + 业务字段）、小写级别名、敏感字段递归脱敏、审计与访问分流、
// 日志文件追加打开、LOG_LEVEL 过滤，以及重配置（logConfigure 可被多次调用）。
// logConfigure 是进程级全局状态，因此单独一个可执行目标运行，不与其它单测共用进程。
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

#include "common/log.h"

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

std::vector<std::string> readLines(const fs::path &pathFile) {
    std::vector<std::string> vLines;
    std::ifstream streamFile(pathFile);
    std::string strLine;
    while (std::getline(streamFile, strLine)) {
        if (!strLine.empty()) {
            vLines.push_back(strLine);
        }
    }
    return vLines;
}

nlohmann::json parseLine(const std::string &strLine, const std::string &strWhat) {
    try {
        return nlohmann::json::parse(strLine);
    } catch (const std::exception &errorThrown) {
        check(false, strWhat + " 不是合法 JSON：" + errorThrown.what());
        return nlohmann::json::object();
    }
}

void testLevelFromEnv() {
    ::unsetenv("LOG_LEVEL");
    check(sp::logLevelFromEnv() == sp::LogLevel::kInfo, "缺 LOG_LEVEL 时默认 info");
    ::setenv("LOG_LEVEL", "warn", 1);
    check(sp::logLevelFromEnv() == sp::LogLevel::kWarn, "LOG_LEVEL=warn 应解析为 warn");
    ::setenv("LOG_LEVEL", "no-such-level", 1);
    check(sp::logLevelFromEnv() == sp::LogLevel::kInfo, "未知 LOG_LEVEL 应回退 info");
    ::unsetenv("LOG_LEVEL");
}

void testJsonLineContract(const fs::path &pathRoot) {
    const fs::path pathLog = pathRoot / "server.log";
    const fs::path pathAudit = pathRoot / "audit.log";
    sp::logConfigure(pathLog.string(), pathAudit.string(), sp::LogLevel::kDebug);
    sp::logDebug("unit.debug", {{"answer", 42}});
    sp::logInfo("unit.info", {{"token", "secret-value"}, {"nested", {{"password", "plain"}}}});
    sp::logWarn("unit.warn", nlohmann::json::object());
    sp::logError("unit.error", {{"error", "boom"}});
    sp::auditEventNamed("unit.audit", {{"result", "ok"}});
    sp::logShutdown();

    const std::vector<std::string> vLogLines = readLines(pathLog);
    check(vLogLines.size() == 4U,
          "访问日志应恰好 4 行，实际 " + std::to_string(vLogLines.size()));
    if (vLogLines.size() == 4U) {
        const nlohmann::json jsDebug = parseLine(vLogLines[0], "debug 行");
        check(jsDebug.value("event", "") == "unit.debug", "第一行 event 应为 unit.debug");
        check(jsDebug.value("level", "") == "debug", "debug 行 level 应为小写 debug");
        check(jsDebug.value("answer", 0) == 42, "业务字段应原样写入");
        check(!jsDebug.value("audit", false), "访问日志不应带 audit 标记");
        const std::string strTs = jsDebug.value("ts", std::string());
        check(strTs.size() >= 20U && strTs.back() == 'Z',
              "ts 应为 UTC RFC 3339（秒精度、以 Z 结尾）：" + strTs);

        const nlohmann::json jsInfo = parseLine(vLogLines[1], "info 行");
        check(jsInfo.value("level", "") == "info", "info 行 level 应为小写 info");
        check(jsInfo.value("token", "") == "[redacted]", "顶层 token 应脱敏");
        check(jsInfo["nested"].value("password", "") == "[redacted]", "嵌套 password 应脱敏");
        check(jsInfo.dump().find("secret-value") == std::string::npos,
              "明文 token 不得出现在日志里");

        check(parseLine(vLogLines[2], "warn 行").value("level", "") == "warn",
              "warn 行 level 应为小写 warn");
        check(parseLine(vLogLines[3], "error 行").value("level", "") == "error",
              "error 行 level 应为小写 error");
    }

    const std::vector<std::string> vAuditLines = readLines(pathAudit);
    check(vAuditLines.size() == 1U,
          "审计日志应恰好 1 行，实际 " + std::to_string(vAuditLines.size()));
    if (!vAuditLines.empty()) {
        const nlohmann::json jsAudit = parseLine(vAuditLines[0], "审计行");
        check(jsAudit.value("event", "") == "unit.audit", "审计行 event 应为 unit.audit");
        check(jsAudit.value("audit", false), "审计行应带 audit:true");
        check(jsAudit.value("level", "") == "info", "审计行级别固定为 info");
        check(jsAudit.value("result", "") == "ok", "审计业务字段应保留");
    }
    for (const std::string &strLine : vLogLines) {
        check(strLine.find("unit.audit") == std::string::npos,
              "审计事件不得写进访问日志");
    }
}

void testFilterAndAppend(const fs::path &pathRoot) {
    const fs::path pathLog = pathRoot / "filter.log";
    const fs::path pathAudit = pathRoot / "filter-audit.log";

    // 第一轮：warn 门槛。info 必须被丢弃，审计不受门槛影响。
    sp::logConfigure(pathLog.string(), pathAudit.string(), sp::LogLevel::kWarn);
    sp::logInfo("unit.dropped.info", nlohmann::json::object());
    sp::logWarn("unit.keep.warn", nlohmann::json::object());
    sp::auditEventNamed("unit.audit.first", {{"result", "ok"}});

    // 第二轮：同一文件、更高门槛（error）。追加打开，旧行必须仍在。
    sp::logConfigure(pathLog.string(), pathAudit.string(), sp::LogLevel::kError);
    sp::logWarn("unit.dropped.warn", nlohmann::json::object());
    sp::logError("unit.keep.error", nlohmann::json::object());
    sp::auditEventNamed("unit.audit.second", {{"result", "ok"}});
    sp::logShutdown();

    const std::vector<std::string> vLogLines = readLines(pathLog);
    check(vLogLines.size() == 2U,
          "级别过滤后访问日志应 2 行（warn + error），实际 " + std::to_string(vLogLines.size()));
    if (vLogLines.size() == 2U) {
        check(parseLine(vLogLines[0], "第一行").value("event", "") == "unit.keep.warn",
              "第一轮 warn 行应保留（追加打开）");
        check(parseLine(vLogLines[1], "第二行").value("event", "") == "unit.keep.error",
              "第二轮 error 行应写入同一文件");
    }
    check(readLines(pathLog).size() == 2U, "重配置不得截断日志文件");

    const std::vector<std::string> vAuditLines = readLines(pathAudit);
    check(vAuditLines.size() == 2U,
          "两轮审计都应写入（不受 LOG_LEVEL 影响），实际 " + std::to_string(vAuditLines.size()));
    if (vAuditLines.size() == 2U) {
        check(parseLine(vAuditLines[0], "审计第一行").value("event", "") == "unit.audit.first",
              "第一轮审计行应为 unit.audit.first");
        check(parseLine(vAuditLines[1], "审计第二行").value("event", "") == "unit.audit.second",
              "第二轮审计行应为 unit.audit.second");
    }
}

void testFallbackToStderr(const fs::path &pathRoot) {
    // 目录不存在：不得凭空创建文件，必须告警后回退 stderr 并照常服务（不崩溃）。
    const fs::path pathBad = pathRoot / "missing-dir" / "server.log";
    sp::logConfigure(pathBad.string(), "", sp::LogLevel::kInfo);
    sp::logInfo("unit.fallback.stderr", {{"note", "stderr"}});
    sp::logShutdown();
    check(!fs::exists(pathBad), "目录不存在时不应创建日志文件");
}

}  // namespace

int main() {
    const fs::path pathRoot =
        fs::temp_directory_path() / ("sp-log-unit-" + std::to_string(::getpid()));
    std::error_code ecRemove;
    fs::remove_all(pathRoot, ecRemove);
    fs::create_directories(pathRoot);

    testLevelFromEnv();
    testJsonLineContract(pathRoot);
    testFilterAndAppend(pathRoot);
    testFallbackToStderr(pathRoot);

    fs::remove_all(pathRoot, ecRemove);
    std::cout << (g_nFailures == 0 ? "PASS" : "FAIL") << " log-unit: " << g_nChecks
              << " 项检查，" << g_nFailures << " 项失败\n";
    return g_nFailures == 0 ? 0 : 1;
}
