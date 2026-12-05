#pragma once

/**
 * @file chunkgctask.h
 * @brief 跨节点 GC 清理任务的编解码与墓碑投影。
 *
 * 一个代际对应一个不可变任务，键为 `chunkgc_pending/<chunk_id>/<be64 generation>`（chunks CF，见
 * `keycodec.h`）。值为确定性 canonical JSON（对象键升序、紧凑、无空白）：
 *
 *     {"chunk_id":"<64 hex>","deleted_at_ms":N,"generation":G,"replica_nodes":[...],"schema":1}
 *
 * 约束（协议的一部分，不能按直觉放宽）：
 *   - `replica_nodes` 非空、唯一、排序，取自删除时 committed 记录的副本集合。空集合或坏
 *     集合既不能清理也不能猜当前 PG：猜错等于按当前放置删掉别人的文件。
 *   - `deleted_at_ms` 是删除时刻，由 Leader 提供。回填保留原值（旧单块删除可为 0，表示
 *     未知），绝不凭回填时的时钟重新定龄。
 *   - `schema` 固定为 1，不参与墓碑四字段投影比较：墓碑是另一套历史格式，比较的是字段值，
 *     不是两种格式的原始 JSON 字节。
 *   - `task_digest` 是完整 canonical 值的 SHA-256。可变的确认进度不写进任务，否则摘要随
 *     进度漂移，完整值 CAS（完成命令）永远不匹配。
 */

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/jsonutil.h"

namespace sp {
namespace engine {

/** @brief 任务值的协议版本，即 `schema` 字段的值。 */
inline constexpr uint64_t kChunkGcTaskSchema = 1;

/**
 * @brief 回填命令单页最多携带的墓碑条数（回填游标每页最多 128 条）。
 *
 * 编码侧、驱动侧与测试共用这一份常量，避免出现「驱动每页 256、指令上限 128」的漂移。
 */
inline constexpr size_t kChunkGcBackfillPageSize = 128;

/**
 * @brief 保留辅助函数的结论。
 *
 * 启用标记为 true 后，所有会删除或覆盖旧墓碑的 apply 路径都必须调用同一个辅助函数，把
 * 「墓碑 → pending」与其余业务写进同一批；标记为 false 时保留历史语义，不追加任何键，
 * 行为逐字节不变。
 */
enum class ChunkGcRetention {
    kNotEnabled,       // 标记未启用：历史语义，本批不追加任何键
    kRetained,         // 已追加 pending 写（同值幂等时无需追加）
    kUnrepresentable,  // 墓碑无法规范化成任务（旧代/缺字段/坏副本集合）：不得清墓碑
    kConflict,         // 同代已有矛盾任务：本批必须整体放弃，不覆盖副本集合
};
/** @brief 一个 GC 清理任务的字段，对应 canonical 值中的五个键。 */
struct ChunkGcTask {
    std::string m_strChunkId;
    uint64_t m_u64Generation = 0;
    std::vector<std::string> m_vReplicaNodes;
    int64_t m_i64DeletedAtMs = 0;
};

/**
 * @brief 读取非负整数字段。
 * @return 字段缺失、为浮点、字符串、负数或超出 uint64 时返回 false。
 * @note 命令输入与状态值共用同一判定，避免 Leader 侧能编码、apply 侧读不出来的格式漂移。
 */
bool readChunkGcUint64(const Json &jsObject, const char *szKey, uint64_t &u64Out);
/** @brief 读取非负 int64 字段；判定规则同 readChunkGcUint64。 */
bool readChunkGcInt64(const Json &jsObject, const char *szKey, int64_t &i64Out);

/**
 * @brief 规范化副本集合：去重并排序。
 * @return 出现空字符串时返回 false；空或坏的集合不能用于清理。
 */
bool normalizeChunkGcReplicaNodes(const std::vector<std::string> &vNodes,
                                  std::vector<std::string> &vOut);

/**
 * @brief 编码任务值。
 * @return canonical JSON；字段非法时返回空串（`chunk_id` 非 64 位十六进制、
 *         `generation` 为 0、`deleted_at_ms` 为负、副本集合为空或含空元素），调用方不得
 *         落盘半个任务。
 */
std::string encodeChunkGcTaskValue(const ChunkGcTask &task);
/**
 * @brief 严格解码任务值。
 * @return 要求 `schema` 为 1、字段齐全且类型正确、副本集合已规范化、无未知字段，并且规范
 *         重编码逐字节等于输入；任何不符返回 `std::nullopt`。
 */
std::optional<ChunkGcTask> decodeChunkGcTaskValue(std::string_view vValue);
/** @brief 完整 canonical 值的 SHA-256，即 `task_digest`。 */
std::string chunkGcTaskDigest(std::string_view vCanonicalValue);

/**
 * @brief 把墓碑（`chunkgc/<id>`）投影成任务四字段。
 * @param pstrReason [out] 可选失败原因，未传则丢弃。
 * @return 含其它未知字段、缺字段、类型错或代际为 0（旧墓碑）时返回 false；此时不得据此
 *         清墓碑，也不得推断构造「可删除任务」。`schema` 允许出现但不参与比较；副本集合
 *         在出参中规范化。
 */
bool chunkGcTombstoneProjection(const Json &jsTombstone, ChunkGcTask &taskOut,
                                std::string *pstrReason);

/**
 * @brief 编码墓碑值（历史格式，四字段、无 `schema`）。
 *
 * 与任务值共用同一份规范化副本集合，使完成命令的四字段投影比较逐字段相等。
 */
std::string encodeChunkGcTombstoneValue(const ChunkGcTask &task);

}  // namespace engine
}  // namespace sp
