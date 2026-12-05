#pragma once

/**
 * @file log.h
 * @brief 结构化事件日志、审计日志与日志脱敏。
 *
 * 约束：
 *   - 输出为 JSON 行；审计日志与访问日志分流，便于单独投递与访问控制。
 *   - 字段中不得包含明文令牌、文件正文或数据库密码。
 *   - 实现基于 third_party/log4cplus（Logger + FileAppender/ConsoleAppender + 自定义
 *     JSON Layout）；调用方 API 与输出格式不变，格式契约见 docs/store-design.md 变更记录。
 */

#include <nlohmann/json.hpp>

#include <string>

namespace sp {

enum class LogLevel { kDebug = 0, kInfo = 1, kWarn = 2, kError = 3 };

/**
 * @brief 初始化日志后端并打开访问/审计两路输出。
 * @param strLogPath   访问日志路径；空表示 stderr。
 * @param strAuditPath 审计日志路径；空表示与访问日志同流。
 * @param eMinLevel    低于该级别的事件被丢弃。
 */
void logConfigure(const std::string &strLogPath, const std::string &strAuditPath,
                  LogLevel eMinLevel);
/** @brief 刷新并关闭日志后端，进程退出前调用。 */
void logShutdown();

/** @brief 输出一条结构化事件日志。 */
void logEvent(LogLevel eLevel, const std::string &strEvent, const nlohmann::json &jsFields);
/**
 * @brief 输出一条审计日志。
 * @note 字段为请求 ID、项目、令牌不可逆短标识、操作、对象、结果、耗时。
 */
void auditEvent(const nlohmann::json &jsFields);
/**
 * @brief 递归脱敏：对象逐键、数组逐元素，敏感键的值替换为 "[redacted]"。
 * @note 公开仅为让单测直接覆盖脱敏规则，业务代码不直接调用。
 */
nlohmann::json sanitize(const nlohmann::json &jsFields);
/**
 * @brief 输出带事件名的审计日志行。
 * @param strEvent 日志事件名；§8.5 要求每条审计记录都含 event。
 * @note 同时保留 audit:true 标记，便于审计流与访问日志分离收集。
 */
void auditEventNamed(const std::string &strEvent, const nlohmann::json &jsFields);

void logDebug(const std::string &strEvent, const nlohmann::json &jsFields);
void logInfo(const std::string &strEvent, const nlohmann::json &jsFields);
void logWarn(const std::string &strEvent, const nlohmann::json &jsFields);
void logError(const std::string &strEvent, const nlohmann::json &jsFields);

/** @brief 读取环境变量 LOG_LEVEL（debug/info/warn/error）得到最小级别。 */
LogLevel logLevelFromEnv();

}  // namespace sp