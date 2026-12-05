#pragma once

/**
 * @file active_learning_feedback.h
 * @brief 纯内存、只读的主动学习验证反馈观察器。
 *
 * 边界（与 `docs/active-learning-feedback-intake-contract.md` §4 及
 * `docs/active-learning-design.md` §2 对齐）：
 *   - 只解析调用方给出的一个已固定文件字节串；不读取文件、包、Blob、Raft、
 *     StorageEngine、配置、时钟或网络。
 *   - 返回 `inspection`、`feedback`、`groups`、`gaps`、`exclusions`、`evidence`、
 *     `comparability`、`authority` 八项；`artifact` 与 `registration` 由后续集成层
 *     补充，本函数不声称文件存在、已登记或已核验。
 *   - 未知格式、malformed、audit-only、pending、unverified 是观察状态，不是
 *     登记结果或可规划结论。
 *   - 不把 `independent_test` 重分类，不聚合指标、不计算比率、不把浮点写入
 *     整数计数/血缘载荷；原始浮点只出现在 `groups[].raw_metrics`。
 */

#include <cstddef>
#include <string_view>

#include <nlohmann/json.hpp>

namespace sp::engine {

/// 单次观察允许读取的原文件最大字节数；集成层同步使用该上限。
inline constexpr std::size_t kActiveLearningFeedbackMaxBytes = 8U * 1024U * 1024U;
/// JSON 递归深度上限；解析回调在进入更深一层前中止。
inline constexpr std::size_t kActiveLearningFeedbackMaxDepth = 64;
/// JSON 节点预算（容器 + 标量），在构建 DOM 前由解析回调计数中止。
inline constexpr std::size_t kActiveLearningFeedbackMaxNodes = 65536;
/// 单个反馈文件允许的 group 数量上限。
inline constexpr std::size_t kActiveLearningFeedbackMaxGroups = 64;
/// 每个 group 允许的 metric 数量上限。
inline constexpr std::size_t kActiveLearningFeedbackMaxMetricsPerGroup = 32;
/// 每个命名引用数组（model_evidence_refs、case_refs、source_report_refs 等）上限。
inline constexpr std::size_t kActiveLearningFeedbackMaxRefsPerField = 32;
/// 单个字符串字段的 UTF-8 字节上限。
inline constexpr std::size_t kActiveLearningFeedbackMaxStringBytes = 4096;

/**
 * @brief 观察一段反馈 JSON 字节。
 *
 * 严格拒绝非法 UTF-8、重复键、非法 JSON、超过深度/节点/输入上限。格式可读时按
 * §4 状态区分 `malformed`、`unsupported`、`audit_only`、`pending`、`unverified`。
 * 输入内容与输出均不修改调用方状态；本函数不写日志、不抛业务异常。
 */
nlohmann::json inspectActiveLearningFeedback(std::string_view svBytes);

}  // namespace sp::engine
