#pragma once

/**
 * @file recollection_evidence.h
 * @brief 复采预览的只读证据归一化。
 *
 * 边界（与 `docs/active-learning-recollection-design.md` §3 对齐）：
 *   - 本函数只消费调用方提供的已登记反馈和两个只读访问器；不访问 RocksDB、Blob、
 *     Raft、文件系统、时钟或网络，也不写任何记录。
 *   - `fnReadArtifact` 必须按现有 `readActiveLearningArtifact` 语义校验项目归属、
 *     PUBLISHED 状态、完整包 pin、Manifest 唯一路径、已提交 Blob 和实际字节摘要。
 *   - `fnReadSnapshot` 必须按现有 workflow `snapshot-export` 语义返回当前项目内真实
 *     冻结快照 `{snapshot_id,manifest_digest,files:{path: bytes string...}}`。
 *   - 缺少、不可读或不完整的证据返回普通 200 正文，`complete=false` 并给出稳定
 *     `reasons`。只有结构上无法解释的输入（非对象、未知 schema、错误字段类型）才
 *     返回 422。
 *   - 预览不改变数据资格、不占用采集额度、不生成复采请求。
 */

#include <functional>
#include <string>

#include "common/jsonutil.h"
#include "engine/storage_engine.h"

namespace sp::engine {

/// 单个固定 artifact 的读取上限，与现有主动学习证据单元一致。
inline constexpr std::size_t kRecollectionEvidenceMaxArtifactBytes = 8U * 1024U * 1024U;
/// 训练段/父链上限；超出整份拒绝诊断，不截断后声称完整。
inline constexpr std::size_t kRecollectionEvidenceMaxSegments = 32;
/// 逐案例评估上限。
inline constexpr std::size_t kRecollectionEvidenceMaxCases = 512;
/// 受保护成员/快照 episode 上限。
inline constexpr std::size_t kRecollectionEvidenceMaxMembers = 2048;
/// 单个分组或引用数组上限。
inline constexpr std::size_t kRecollectionEvidenceMaxRefsPerField = 64;
/// 单次消费清单条目上限。
inline constexpr std::size_t kRecollectionEvidenceMaxUsageItems = 4096;
/// 单个字符串字段的 UTF-8 字节上限。
inline constexpr std::size_t kRecollectionEvidenceMaxStringBytes = 4096;
/// v1 固定案例聚合策略。
inline constexpr char kRecollectionCaseAggregationAnyFailAllPassV1[] =
    "any_fail_all_pass_v1";

/**
 * @brief 归一化一份 `recollection-input.json` v1 及其固定引用。
 *
 * @param jsRegisteredFeedback 已登记反馈（归一化 record，含 `feedback` 与 `artifact`；
 *        兼容直接传入 `evaluation-feedback.json` 对象）。
 * @param jsInputArtifact `recollection-input.json` 的固定 artifact 引用；单元测试也可
 *        直接传入同一文档对象。
 * @param fnReadArtifact 固定 artifact 字节读取器（校验 pin 与实际字节）。
 * @param fnReadSnapshot 真实原生快照导出读取器。
 * @return 正常 200 预览正文；格式不可解释时 422 错误正文。
 */
EngineResult normalizeRecollectionEvidence(
    const Json &jsRegisteredFeedback, const Json &jsInputArtifact,
    const std::function<EngineResult(const Json &, std::string &)> &fnReadArtifact,
    const std::function<EngineResult(const std::string &)> &fnReadSnapshot);

}  // namespace sp::engine
