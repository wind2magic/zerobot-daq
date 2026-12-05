/**
 * @file log.cpp
 * @brief 访问日志与审计日志的 JSON 行输出配置。
 *
 * 约束：
 *   - 每行一个完整 JSON 对象，字段为 ts/level/event 加业务字段，行内不出现换行。
 *   - 敏感键在写入前替换为 "[redacted]"，嵌套对象与数组一并处理。
 *   - 审计 logger 的级别恒为 ALL，不随 LOG_LEVEL 变化。
 */

#include "common/log.h"

#include <log4cplus/appender.h>
#include <log4cplus/config.hxx>
#include <log4cplus/consoleappender.h>
#include <log4cplus/fileappender.h>
#include <log4cplus/helpers/loglog.h>
#include <log4cplus/layout.h>
#include <log4cplus/logger.h>
#include <log4cplus/spi/loggingevent.h>

#include <cstdio>
#include <cstdlib>
#include <ios>
#include <mutex>
#include <set>
#include <string>
#include <string_view>

#include "common/timeutil.h"

namespace sp {
namespace {

// 防御性过滤：即使调用方误传，也不把敏感字段写进日志。
const std::set<std::string> kForbiddenKeys = {
    "token", "plaintext_token", "authorization", "password", "db_password",
    "body", "content", "file_content",
    "cookie", "set-cookie", "session_token", "csrf_token",
    "secret", "api_key", "credential", "private_key", "nonce"};

// 把内部级别映射为日志行里的 level 文本。
const char *levelName(LogLevel eLevel) {
    switch (eLevel) {
        case LogLevel::kDebug: return "debug";
        case LogLevel::kInfo: return "info";
        case LogLevel::kWarn: return "warn";
        case LogLevel::kError: return "error";
    }
    return "info";
}

// 把内部级别映射为 log4cplus 的级别，供 isEnabledFor 与过滤判断使用。
log4cplus::LogLevel toLog4cplusLevel(LogLevel eLevel) {
    switch (eLevel) {
        case LogLevel::kDebug: return log4cplus::DEBUG_LOG_LEVEL;
        case LogLevel::kInfo: return log4cplus::INFO_LOG_LEVEL;
        case LogLevel::kWarn: return log4cplus::WARN_LOG_LEVEL;
        case LogLevel::kError: return log4cplus::ERROR_LOG_LEVEL;
    }
    return log4cplus::INFO_LOG_LEVEL;
}

// 把调用方拼好的整行文本交给 appender，只补行终止符。
//
// - 日志格式是对外契约，整行由 buildLine 生成，Layout 不参与字段拼接。
// - 不用 PatternLayout 另拼人类可读格式：解析方与既有测试都按当前 JSON 行读取。
// - log4cplus 仍负责级别过滤、Appender 生命周期与刷新。
class JsonLineLayout : public log4cplus::Layout {
public:
    void formatAndAppend(log4cplus::tostream &osStream,
                         const log4cplus::spi::InternalLoggingEvent &event) override {
        const log4cplus::tstring &strMessage = event.getMessage();
        osStream.write(strMessage.data(), static_cast<std::streamsize>(strMessage.size()));
        osStream.write(eolString.data(), static_cast<std::streamsize>(eolString.size()));
    }
};

// 把一条事件渲染成单行 JSON 对象。
//
// - ts 取当前 UTC 秒精度时间；bAudit 为 true 时附加 audit=true。
// - dump 用 replace 错误策略，非法 UTF-8 被替换而不是抛异常。
std::string buildLine(LogLevel eLevel, const std::string &strEvent,
                      const nlohmann::json &jsFields, bool bAudit) {
    nlohmann::json jsRecord = nlohmann::json::object();
    jsRecord["ts"] = formatRfc3339Now();
    jsRecord["level"] = levelName(eLevel);
    jsRecord["event"] = strEvent;
    for (auto iterField = jsFields.begin(); iterField != jsFields.end(); ++iterField) {
        jsRecord[iterField.key()] = *iterField;
    }
    if (bAudit) {
        jsRecord["audit"] = true;
    }
    return jsRecord.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// 进程级日志状态，所有可变字段都在 mtx 下读写。
//
// - logConfigure 在运行期会被重入（测试与引导路径都改道日志），状态因此必须加锁；
//   log4cplus 的 Appender 自带锁，与 mtx 不冲突。
// - 状态有意泄漏：只分配一次、不析构。log4cplus 的库内静态对象（hierarchy、LogLog）
//   在退出期析构顺序不确定，本文件的智能指针先析构会释放到已销毁的单例上。
// - 不用 log4cplus::Initializer 管生命周期：logShutdown 会在引擎与 RPC 析构路径
//   多次调用，那里不能关闭全局 hierarchy。
struct LogState {
    LogState() {
        log4cplus::initialize();
        // log4cplus 自身诊断（LogLog）默认写 stderr；服务日志是机器可读的 JSON 行，
        // 第三方诊断混进来会破坏按行解析。打开失败由 createAppender() 自己打印中文告警。
        log4cplus::helpers::getLogLog().setQuietMode(true);
        eAccess = log4cplus::Logger::getInstance("sp.access");
        eAudit = log4cplus::Logger::getInstance("sp.audit");
        // 两个 logger 都不向上继承 root：否则任何一次 root.addAppender 都会重复投递。
        eAccess.setAdditivity(false);
        eAudit.setAdditivity(false);
        // 审计不按 LOG_LEVEL 过滤；配置之前的兜底也写到 stderr。
        eAudit.setLogLevel(log4cplus::ALL_LOG_LEVEL);
        log4cplus::SharedAppenderPtr pFallback(new log4cplus::ConsoleAppender(true, true));
        pFallback->setLayout(std::make_unique<JsonLineLayout>());
        eAudit.addAppender(pFallback);
        pAuditAppender = pFallback;
    }

    std::mutex mtx;
    log4cplus::Logger eAccess;
    log4cplus::Logger eAudit;
    log4cplus::SharedAppenderPtr pAccessAppender;
    log4cplus::SharedAppenderPtr pAuditAppender;
};

LogState &state() {
    static LogState *s_pState = new LogState();
    return *s_pState;
}

// 按路径创建文件 appender，打开失败时回退到 stderr 的 console appender。
log4cplus::SharedAppenderPtr createAppender(const std::string &strPath) {
    if (!strPath.empty()) {
        // FileAppender 打开失败只会走已静默的 LogLog 并丢日志。
        // 先探测一次：失败时打印告警并回退到 stderr，日志不会悄无声息地消失。
        std::FILE *hProbe = std::fopen(strPath.c_str(), "a");
        if (hProbe != nullptr) {
            std::fclose(hProbe);
            // 必须追加打开：日志跨重启累积，运维与测试按追加读取历史；
            // log4cplus 默认打开方式是 trunc，直接用会删掉上一次运行的记录。
            log4cplus::SharedAppenderPtr pFile(
                new log4cplus::FileAppender(strPath, std::ios_base::app, true));
            pFile->setLayout(std::make_unique<JsonLineLayout>());
            return pFile;
        }
        std::fprintf(stderr, "无法打开日志文件 %s，回退到 stderr\n", strPath.c_str());
    }
    log4cplus::SharedAppenderPtr pConsole(new log4cplus::ConsoleAppender(true, true));
    pConsole->setLayout(std::make_unique<JsonLineLayout>());
    return pConsole;
}

}  // namespace

// 递归替换敏感键的值为 "[redacted]"，其余字段原样保留。
nlohmann::json sanitize(const nlohmann::json &jsFields) {
    if (jsFields.is_object()) {
        nlohmann::json jsOut = nlohmann::json::object();
        for (auto iterField = jsFields.begin(); iterField != jsFields.end(); ++iterField) {
            if (kForbiddenKeys.contains(iterField.key())) {
                jsOut[iterField.key()] = "[redacted]";
            } else {
                // 嵌套对象/数组同样可能带敏感字段，必须递归而不是只处理顶层。
                jsOut[iterField.key()] = sanitize(*iterField);
            }
        }
        return jsOut;
    }
    if (jsFields.is_array()) {
        nlohmann::json jsOut = nlohmann::json::array();
        for (const auto &jsItem : jsFields) {
            jsOut.push_back(sanitize(jsItem));
        }
        return jsOut;
    }
    return jsFields;
}

void logConfigure(const std::string &strLogPath, const std::string &strAuditPath,
                  LogLevel eMinLevel) {
    LogState &sState = state();
    std::lock_guard<std::mutex> lkGuard(sState.mtx);
    log4cplus::SharedAppenderPtr pAccess = createAppender(strLogPath);
    // 审计路径为空时与访问日志同流；审计 logger 级别是 ALL，
    // 因此 LOG_LEVEL=error 也不会漏掉审计行。
    log4cplus::SharedAppenderPtr pAudit =
        strAuditPath.empty() ? pAccess : createAppender(strAuditPath);
    sState.eAccess.setLogLevel(toLog4cplusLevel(eMinLevel));
    sState.eAccess.removeAllAppenders();
    sState.eAccess.addAppender(pAccess);
    sState.eAudit.setLogLevel(log4cplus::ALL_LOG_LEVEL);
    sState.eAudit.removeAllAppenders();
    sState.eAudit.addAppender(pAudit);
    sState.pAccessAppender = pAccess;
    sState.pAuditAppender = pAudit;
}

void logShutdown() {
    LogState &sState = state();
    std::lock_guard<std::mutex> lkGuard(sState.mtx);
    // 立即刷新模式下每行 append 后已落盘；这里只等异步队列排空，
    // 换成 AsyncAppender 时退出前不会丢最后几条日志。
    if (sState.pAccessAppender) {
        sState.pAccessAppender->waitToFinishAsyncLogging();
    }
    if (sState.pAuditAppender && sState.pAuditAppender != sState.pAccessAppender) {
        sState.pAuditAppender->waitToFinishAsyncLogging();
    }
}

void logEvent(LogLevel eLevel, const std::string &strEvent, const nlohmann::json &jsFields) {
    LogState &sState = state();
    const log4cplus::LogLevel nLevel = toLog4cplusLevel(eLevel);
    std::lock_guard<std::mutex> lkGuard(sState.mtx);
    // 级别门放在 log4cplus（即 Logger/Appender 的现成语义），被过滤掉的事件不构造 JSON。
    if (!sState.eAccess.isEnabledFor(nLevel)) {
        return;
    }
    sState.eAccess.log(nLevel, buildLine(eLevel, strEvent, sanitize(jsFields), false));
}

void auditEventNamed(const std::string &strEvent, const nlohmann::json &jsFields) {
    LogState &sState = state();
    std::lock_guard<std::mutex> lkGuard(sState.mtx);
    // 审计走独立 logger（additivity=false），不受 LOG_LEVEL 过滤，也不经过访问日志的级别门。
    sState.eAudit.log(log4cplus::INFO_LOG_LEVEL,
                      buildLine(LogLevel::kInfo, strEvent, sanitize(jsFields), true));
}

void auditEvent(const nlohmann::json &jsFields) {
    auditEventNamed("audit", jsFields);
}
void logDebug(const std::string &strEvent, const nlohmann::json &jsFields) {
    logEvent(LogLevel::kDebug, strEvent, jsFields);
}
void logInfo(const std::string &strEvent, const nlohmann::json &jsFields) {
    logEvent(LogLevel::kInfo, strEvent, jsFields);
}
void logWarn(const std::string &strEvent, const nlohmann::json &jsFields) {
    logEvent(LogLevel::kWarn, strEvent, jsFields);
}
void logError(const std::string &strEvent, const nlohmann::json &jsFields) {
    logEvent(LogLevel::kError, strEvent, jsFields);
}

// 从 LOG_LEVEL 读取级别；未设置或取值无法识别时按 info 处理。
LogLevel logLevelFromEnv() {
    const char *szValue = std::getenv("LOG_LEVEL");
    if (szValue == nullptr) {
        return LogLevel::kInfo;
    }
    const std::string_view vText(szValue);
    if (vText == "debug") return LogLevel::kDebug;
    if (vText == "info") return LogLevel::kInfo;
    if (vText == "warn") return LogLevel::kWarn;
    if (vText == "error") return LogLevel::kError;
    return LogLevel::kInfo;
}

}  // namespace sp
