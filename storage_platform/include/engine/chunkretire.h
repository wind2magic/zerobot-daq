#pragma once

/**
 * @file chunkretire.h
 * @brief 跨节点 GC 的逐副本退役判据。
 *
 * 副本确认与完成的判据：
 * 与「开发锁顺序与持久化原语」。
 *
 * 约束：
 *   - 本模块只放纯判据：不读文件、不取锁、不访问 MetaState，三个使用方共用同一份语义。
 *     使用方为 RetireChunkGeneration 的接收端（RPC 后端，先判授权）、ChunkStore 的块锁内
 *     执行（拿到文件、标记与 committed 记录代际后判动作）、单测（逐条覆盖枚举与失败原因）。
 *   - 判据不满足时一律 RETRY：宁可留垃圾，也不删可能在用的副本。
 *   - 结果枚举与 proto 的数值一一对应（0=UNKNOWN…4=RETRY）；线上解析只按数值，不靠名字，
 *     新增值只能往后追加。
 */

#include <cstdint>
#include <optional>
#include <string>

namespace sp {
namespace engine {

/**
 * @brief 单个副本的退役结果，数值与 proto ChunkRetireResult 绑定（0..4）。
 *
 * `kUnknown` 只出现在没有有效应答的解析路径上，服务端不会正常返回它。
 */
enum class ChunkRetireOutcome : int {
    kUnknown = 0,
    kDeleted = 1,
    kAlreadyAbsent = 2,
    kNewerPreserved = 3,
    kRetry = 4,
};

/** @brief RETRY 的原因：任务尚未在本节点 apply。 */
inline constexpr char kChunkRetireReasonNotApplied[] = "not_applied";
/** @brief RETRY 的原因：任务值、代际或节点集合与本节点不一致。 */
inline constexpr char kChunkRetireReasonStateConflict[] = "state_conflict";
/** @brief RETRY 的原因：读写文件失败。 */
inline constexpr char kChunkRetireReasonIoError[] = "io_error";
/** @brief RETRY 的原因：文件存在但代际标记缺失或不可解析。 */
inline constexpr char kChunkRetireReasonBadMarker[] = "bad_marker";
/**
 * @brief 传输层专用原因：没有可用 RPC（未编译 gRPC、未配置节点端点、对端不可达）。
 *
 * 它同样是未确认，发送侧必须保留任务，绝不能据此完成。
 */
inline constexpr char kChunkRetireReasonRpcUnavailable[] = "rpc_unavailable";

/**
 * @brief 结果的小写名，用于日志与指标标签。
 * @return 稳定的 ASCII 名；数值不在枚举内时返回 `unknown`。
 */
const char *chunkRetireOutcomeName(ChunkRetireOutcome eOutcome);

/**
 * @brief 该结果是否构成副本确认。
 *
 * 只有三种结果算确认：`kDeleted`（已移入 trash）、`kAlreadyAbsent`（本就不在）、
 * `kNewerPreserved`（更新的副本受保护）。`kRetry` 与 `kUnknown` 都不是确认，调用方不得
 * 据此推进任何元数据。
 */
bool chunkRetireOutcomeIsConfirmed(ChunkRetireOutcome eOutcome);

/**
 * @brief 接收端的授权判据结果。
 *
 * `m_optRecordGeneration` 由调用方在块锁内补上 committed 记录的代际，本函数不读文件。
 */
struct ChunkRetireGrant {
    bool m_bGranted = false;
    std::string m_strReason;                   // 未授权时的有界原因
    std::optional<uint64_t> m_optRecordGeneration;  // 由调用方在块锁内补（committed 记录代际）
};

/**
 * @brief 判断本节点是否应执行该副本的退役。
 * @param strSelfNodeId      本节点 ID，必须出现在任务的 `replica_nodes` 中。
 * @param optPendingValue    已 apply 的 GC 任务值；无值表示任务尚未在本节点 apply。
 * @param strTaskDigest      任务值摘要，用于确认两端看到的是同一份任务。
 * @param u64MaxGcGeneration 本节点已 apply 的最大删除代际；小于 `u64Generation` 说明删除
 *                           元数据还没追上。
 * @return 授权或拒绝原因；拒绝时 `m_bGranted` 为 false，原因取 `kChunkRetireReasonNotApplied`
 *         或 `kChunkRetireReasonStateConflict`。
 * @note 请求方自称 Leader 不构成任何授权：不校验副本集合，任何节点都能凭一条 RPC 删掉别人
 *       的副本。任务值解不开时不猜副本集合与代际，直接判冲突。
 */
ChunkRetireGrant chunkRetireGrant(const std::string &strSelfNodeId,
                                  const std::string &strChunkId, uint64_t u64Generation,
                                  const std::string &strTaskDigest,
                                  const std::optional<std::string> &optPendingValue,
                                  uint64_t u64MaxGcGeneration);

/**
 * @brief 本地待删副本的观察值，由调用方在块锁内读取后传入。
 */
struct ChunkRetireLocalState {
    bool m_bFileExists = false;
    std::optional<uint64_t> m_optTag;                  // 写入预约代际（.gen 侧车）
    std::optional<uint64_t> m_optRecordGeneration;     // 当前 committed 块记录代际
};

/**
 * @brief 决定本地副本删除、保护还是重试。
 * @param u64Generation 待清理代际。
 * @param strReason     [out] 返回 RETRY 时写入有界原因，其余情况清空。
 * @return 按下述顺序判定：
 *         - 文件不存在：旧在线副本确实不在，返回 `kAlreadyAbsent`；目录同步由执行层补做，
 *           不能把缺失当作持久化成功。
 *         - 文件存在但没有代际标记：无法判定属于哪一代，返回 `kRetry` / `bad_marker`；
 *           无标记的历史文件不得仅凭缺标记判旧并删除。
 *         - 标记大于待清理代：更新一次写入产生的新副本，返回 `kNewerPreserved`，不动文件、
 *           不删新标记。
 *         - 标记不大于待清理代但 committed 记录代际更新：本地没有一致性证据证明它就是新
 *           副本，返回 `kRetry` / `state_conflict`，不删、不猜。
 *         - 其余情况返回 `kDeleted`。
 * @note 保护判据是「标记 > 待清理代」，不是「标记 == committed 记录代际」：预约 N 与 apply
 *       分配的 N+1 允许差 1，用等值判定会把合法的新副本判成坏副本。
 */
ChunkRetireOutcome chunkRetireLocalDecision(const ChunkRetireLocalState &state,
                                            uint64_t u64Generation, std::string &strReason);

}  // namespace engine
}  // namespace sp
