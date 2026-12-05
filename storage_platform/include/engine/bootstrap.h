#pragma once

/**
 * @file bootstrap.h
 * @brief 离线引导命令：创建项目、签发与吊销令牌、创建与禁用用户、授权与撤销授权。
 *
 * 依据 `docs/store-design.md` §2 与「管理操作的在线化」。
 *
 * 约束：
 *   - 引导不直写本地 MetaState。每个改状态命令生成一条完整的管理命令（写死的
 *     `admin_op_id`、操作者、`offline_queue` 来源与时间戳），写入本节点队列
 *     `admin_queue/<seq>`：与 Raft 日志同库、独立键空间、不进快照。节点启动后由消费器按序
 *     经 Raft 提交，命令随复制到全集群，因此有快照也能生效；快照恢复不碰队列
 *     （§5.9.1/§5.9.4）。
 *   - 幂等：入队的 `admin_op_id` 写死，重试仍是同一命令；启动消费时若在「提交成功、删队列
 *     项前」崩溃，重放被 `adminop/<id>` 去重（同键同指纹回放缓存结果）。
 *   - 只读命令（list-*）直接读本地 MetaState，不做任何限制。
 *   - 除审计写入外，所有函数返回 0 表示成功、非 0 为错误码，错误信息经 `strError` 返回。
 *     改状态命令返回成功只表示已入队，是否生效要用 `bootstrap-feature-status` 等只读查询
 *     确认。
 *   - 首个管理员经 `bootstrap-user --admin` 引导创建。
 *   - 与 RPC 层一致，本工具只操作引擎自己的 RocksDB 状态，不经任何外部服务。
 */

#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "common/config.h"

namespace sp {
namespace engine {

/**
 * @brief 离线账号操作写本地审计日志 `<storage_root>/bootstrap-audit.jsonl`（§8.5）。
 *
 * 只记操作名、参数、操作者（OS 用户）与退出码；口令经 stdin 传入，绝不落盘。
 */
void auditBootstrapOperation(const std::string &strRoot, int argc, char **argv,
                             int nExitCode);

/**
 * @brief 改状态命令入队后的回执（§10.1/§10.2）。
 *
 * - `m_u64Seq` 是 `admin_queue/<大端 seq>` 的序号，同一节点内单调。
 * - `m_strAdminOpId` 与写进队列的载荷逐字一致；重试与对账只能靠它，调用方不得另行生成。
 * - 多条依赖命令（如 bootstrap-user 的「建用户 + 逐项目授权」）按入队顺序全部回填：
 *   只给最后一条会让运维误判整条链的长度与顺序。
 */
struct AdminQueueReceipt {
    uint64_t m_u64Seq = 0;
    std::string m_strAdminOpId;
    std::string m_strAction;  // 命令的 op 名（按序展示用；不含任何业务载荷/凭据）
};

/**
 * @brief 创建项目的引导命令。
 * @param strOptProjectId 为空时按随机 ID 生成（单节点默认）。
 * @param pvReceipts      [out] 入队回执，可为空。
 * @note 改状态成功返回时经 `pstrWarning` 回传「将在节点启动后经 Raft 提交对全集群生效」
 *       的提示，调用方应打印到 stderr。多节点部署只在约定节点（node-1）入队，命令经 Raft
 *       复制到全集群，不再要求逐台引导。
 */
int bootstrapCreateProject(const std::string &strRoot, const std::string &strName,
                            std::string &strProjectId, std::string &strError,
                            const std::string &strOptProjectId = std::string(),
                            std::string *pstrWarning = nullptr,
                            std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/**
 * @brief 签发项目令牌。
 * @param strOptToken 为空时随机生成。
 * @note 命令只携带令牌 SHA-256 摘要与非敏感元数据（issued_at、can_write、project_id），
 *       明文绝不进入命令、审计或日志。
 */
int bootstrapIssueToken(const std::string &strRoot, const std::string &strProjectId,
                         bool bCanWrite, std::string &strToken, std::string &strError,
                         const std::string &strOptToken = std::string(),
                         std::string *pstrWarning = nullptr,
                         std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
int bootstrapListTokens(const std::string &strRoot, const std::string &strProjectId,
                         std::string &strOut, std::string &strError);
/**
 * @brief 创建用户，可同时指定管理员角色。
 * @param vProjects 项目与写权限列表，至少一项。
 * @param bAdmin    置管理员标志（§5.9.3 首版布尔角色；存量用户默认为 false）。
 * @param strPassword 密码，经参数传入（main 从隐藏输入或受控管道读取），不写日志。
 * @note 只能在服务停止或引导模式下执行，避免默认口令与服务运行期竞态
 *       （`docs/ui-username-password-auth-design.md` §7）。
 */
int bootstrapCreateUser(const std::string &strRoot, const std::string &strUsername,
                         const std::string &strPassword, const std::string &strDisplayName,
                         const std::vector<std::pair<std::string, bool>> &vProjects,
                         std::string &strUserId, std::string &strError,
                         const std::string &strOptUserId = std::string(),
                         std::string *pstrWarning = nullptr, bool bAdmin = false,
                         std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/** @brief 为用户授予或更新项目权限。 */
int bootstrapGrantUserProject(const std::string &strRoot, const std::string &strUserId,
                              const std::string &strProjectId, bool bCanWrite,
                              std::string &strError, std::string *pstrWarning = nullptr,
                              std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/**
 * @brief 撤销用户的项目权限。
 *
 * 命令删除 `user/project/<user>/<project>` 键，不置 `can_write=false`（§5.9.2 裁决）。
 */
int bootstrapRevokeUserProject(const std::string &strRoot, const std::string &strUserId,
                               const std::string &strProjectId, std::string &strError,
                               std::string *pstrWarning = nullptr,
                               std::vector<AdminQueueReceipt> *pvReceipts = nullptr);

/**
 * @brief 列出项目。
 *
 * 读 `project/<id>` 记录，过渡期并入旧键 `package/<id>/meta` 中的项目记录。
 */
int bootstrapListProjects(const std::string &strRoot, std::string &strOut,
                          std::string &strError);
/** @brief 列出项目令牌，每行 `<digest> <can_write> <revoked|active>`。 */
int bootstrapListTokensInfo(const std::string &strRoot, const std::string &strProjectId,
                            std::string &strOut, std::string &strError);
/**
 * @brief 吊销单个令牌。
 *
 * 命令携带摘要；apply 幂等，记录不存在也算成功。
 */
int bootstrapRevokeToken(const std::string &strRoot, const std::string &strDigest,
                         std::string &strError, std::string *pstrWarning = nullptr,
                         std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/**
 * @brief 吊销某项目的全部令牌。
 *
 * 一条有界命令写项目级撤销水位，不扫描令牌集；`strOut` 返回 `all`。
 */
int bootstrapRevokeAllTokens(const std::string &strRoot, const std::string &strProjectId,
                             std::string &strOut, std::string &strError,
                             std::string *pstrWarning = nullptr,
                             std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/** @brief 列出用户，每行 `<user_id> <username> <disabled|active>`。 */
int bootstrapListUsers(const std::string &strRoot, std::string &strOut, std::string &strError);
/**
 * @brief 禁用或启用用户。
 *
 * 禁用时同一批次推进该用户的会话撤销水位，既有会话立即失效。
 */
int bootstrapSetUserDisabled(const std::string &strRoot, const std::string &strUserId,
                             bool bDisable, std::string &strError,
                             std::string *pstrWarning = nullptr,
                             std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/**
 * @brief 吊销某用户的全部会话。
 *
 * 一条有界命令写会话撤销水位，不扫描会话集；`strOut` 返回 `all`。
 */
int bootstrapRevokeUserSessions(const std::string &strRoot, const std::string &strUserId,
                                std::string &strOut, std::string &strError,
                                std::string *pstrWarning = nullptr,
                                std::vector<AdminQueueReceipt> *pvReceipts = nullptr);

// 复制功能标记：查询与启用（§4 与 §5.3）。
//
// - 查询只读，直接读本地 MetaState；服务运行期间实例锁会拒绝打开。
// - 启用命令离线入队，节点启动后经 Raft 提交并走多数派门控。入队成功不等于已生效，
//   最终结果用 bootstrapFeatureStatus 查。

/**
 * @brief 输出各复制功能标记的当前状态。
 *
 * 逐行 `<标记>: true|false`，覆盖 safe_blob_gc_enabled、chunkref_index_enabled、
 * chunkref_index_backfill_complete、conversion_cancel_resolution_enabled、
 * resumable_upload_assembly_enabled、credential_order_v1_enabled。输出不含任何凭据。
 */
int bootstrapFeatureStatus(const std::string &strRoot, std::string &strOut,
                           std::string &strError);
/**
 * @brief 启用 safe_blob_gc（cv=3 复制边界命令）。
 * @param strOut [out] 本次入队的 `admin_op_id`，用于重试查询与去重对账。
 */
int bootstrapEnableSafeBlobGc(const std::string &strRoot, std::string &strOut,
                              std::string &strError, std::string *pstrWarning = nullptr,
                              std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/**
 * @brief 启用 chunkref 反向索引（cv=2 命令集）。
 *
 * 只打开索引维护，不回填，也不置回填完成标志；回填由节点上的审计任务推进。
 */
int bootstrapEnableChunkRefIndex(const std::string &strRoot, std::string &strOut,
                                 std::string &strError, std::string *pstrWarning = nullptr,
                                 std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/**
 * @brief 启用 conversion_cancel_resolution（cv=3 复制边界命令，与 safe_blob_gc 同属一批）。
 * @param strOut [out] 本次入队的 `admin_op_id`。
 */
int bootstrapEnableConversionCancelResolution(const std::string &strRoot, std::string &strOut,
                                              std::string &strError,
                                              std::string *pstrWarning = nullptr,
                                              std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/** @brief 启用 resumable_upload_assembly（cv=3 复制边界命令，§6.3）。 */
int bootstrapEnableResumableUploadAssembly(const std::string &strRoot, std::string &strOut,
                                           std::string &strError,
                                           std::string *pstrWarning = nullptr,
                                           std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/**
 * @brief 启用 credential_order_v1（撤销按 Raft 顺序裁决的复制边界，cv=3 命令）。
 *
 * 启用前的影响（需重签的令牌数、需重登的会话数）用 `GET /v1/admin/features` 的
 * `credential_order_v1.impact` 只读查看。
 */
int bootstrapEnableCredentialOrderV1(const std::string &strRoot, std::string &strOut,
                                     std::string &strError,
                                     std::string *pstrWarning = nullptr,
                                     std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/**
 * @brief 单步成员变更，即 add learner、promote 与 remove 的统一形态。
 *
 * 离线入队，节点启动后由队列消费者在 Leader 上经 Raft 提交；入队成功不等于已生效。
 */
int bootstrapClusterMembership(const std::string &strRoot,
                               const std::vector<std::string> &vVoters,
                               const std::vector<std::string> &vLearners, std::string &strOut,
                               std::string &strError, std::string *pstrWarning = nullptr,
                               std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/**
 * @brief 替换式退役节点的离线入队（native 队列旁路，`--retired/--target` 显式给出）。
 *
 * 入队一条**专用**队列命令 `cluster_promote_replacement`（不是通用的
 * `cluster_change_membership`），载荷除绝对目标集合外还带一个仅供队列消费的嵌套字段：
 * `replacement: {retired, target, expected_conf_index}`。用专用 op 的原因是旧队列消费者
 * 不认识它，必须显式拒绝而不能把它当普通 promote 静默执行。
 *
 * - 只入队：不做 Raft 提交、不改配置索引、不改命令版本与 op 注册表。
 * - `expected_conf_index` 由调用方以十进制无符号整数传入（`0` 合法；缺省、负号、尾随
 *   文本与溢出都拒绝）。
 * - 节点 ID 必须：互不相同且非空；`target` 在目标 voters 内且不在 learners；`retired`
 *   不在任何目标集合内；voters/learners 各自无重复且互不重叠。
 * - **混跑/回退不支持**：旧二进制消费到未知 op 可能 fail-stop（不静默成功）；部署前必须
 *   先停服务再入队，并由新二进制消费。入队成功不等于已生效。
 * @param u64ExpectedConfIndex 期望的成员配置索引（无默认值，必须显式传入）。
 */
int bootstrapClusterPromoteReplacement(const std::string &strRoot,
                                       const std::string &strRetired,
                                       const std::string &strTarget,
                                       uint64_t u64ExpectedConfIndex,
                                       const std::vector<std::string> &vVoters,
                                       const std::vector<std::string> &vLearners,
                                       std::string &strOut, std::string &strError,
                                       std::string *pstrWarning = nullptr,
                                       std::vector<AdminQueueReceipt> *pvReceipts = nullptr);
/**
 * @brief 处置不可规范化的墓碑，作为退出路径的另一半。
 * @param strAction 取 `delete` 或 `quarantine`。
 * @note 只读打开本节点状态机取现场墓碑原文（完整值 CAS 的预期值由离线入口钉住），再把
 *       `dispose_chunk_gc_tombstone`（cv=3）入队，节点启动后经 Raft 提交。前置条件：标记
 *       chunk_gc_v2 已启用、墓碑存在且不可规范化；可规范化的墓碑会被 apply 逐项拒绝，必须
 *       走回填。入队成功不等于已处置，也不删任何块文件。
 */
int bootstrapDisposeChunkGcTombstone(const std::string &strRoot, const std::string &strChunkId,
                                     const std::string &strAction, const std::string &strReason,
                                     std::string &strOut, std::string &strError,
                                     std::string *pstrWarning = nullptr,
                                     std::vector<AdminQueueReceipt> *pvReceipts = nullptr);

// §10.2：带 pending 依赖的机器可读查询。
//
// - 输出按序给出本地已应用的目标与「队列中更早的创建目标」（pending），形状为：
//   {"projects":[{"project_id":"..","name":"..","state":"applied|pending","queue_seq":7|null}],...}
//   {"users":[{"user_id":"..","username":"..","name_normalized":"..",
//              "state":"..","queue_seq":..}],...}
// - pending 只来自队列里尚未提交的创建命令（create_project、admin_create_web_user），绝不
//   混入「当前有效项目/用户/授权」的默认列表。
// - 损坏的队列条目、重复的待创建目标、更早的 blocked 条目一律返回非零并在 strError 说明，
//   查询不许任意挑一个目标。
// - 不暴露命令原始载荷，只给 ID、规范化名称、状态与序号。

/** @brief 项目列表（JSON），可选并入队列中的待创建项目。 */
int bootstrapListProjectsJson(const std::string &strRoot, bool bIncludePending,
                              std::string &strOut, std::string &strError);
/**
 * @brief 拓扑状态查询与迁移入队。
 * @param strAction 取 `placement-status`（输出 placement 状态与退休任务抽样计数）、
 *                  `repair-status`（按游标分页列出修复任务）或 `placement-migrate`。
 * @param vBaseNodes  首次迁移的基准节点，`placement-migrate` 且状态机尚无 placement 记录时
 *                    必填。
 * @param vTargetNodes 迁移目标节点，至少三个。
 * @param strTaskId    `repair-status` 的分页游标。
 */
int bootstrapTopology(const Config &config, const std::string &strAction,
                      const std::vector<std::string> &vBaseNodes,
                      const std::vector<std::string> &vTargetNodes,
                      const std::string &strTaskId, std::string &strOut, std::string &strError);

/** @brief 用户列表（JSON），可选并入队列中的待创建用户。 */
int bootstrapListUsersJson(const std::string &strRoot, bool bIncludePending,
                           std::string &strOut, std::string &strError);

}  // namespace engine
}  // namespace sp
