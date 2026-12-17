#pragma once

/**
 * @file distributed_engine.h
 * @brief Raft、RocksDB 与三副本 ChunkStore 组成的存储引擎。
 *
 * 依据 `docs/store-architecture.md` 与 `docs/store-design.md`。
 *
 * 写入路径（§6.1）：
 *   - Gateway 以幂等键查结果，向 Leader 创建 CREATING 对象并取得 PG 与块布局。
 *   - 客户端把块发到主副本；主副本写 staging、校验、持久化，再复制到从副本。
 *   - 至少 2 个副本 durable 后，Leader 把 ChunkRef 与进度写入 Raft。
 *   - 全部块完成后提交 COMMITTED，返回对象版本、摘要与提交索引。
 *
 * 读取路径（§6.2）：取对象元数据（需要最新时走 ReadIndex），选本地已应用且健康的副本按范围
 * 读取并校验，失败切换其他副本。
 *
 * 约束：
 *   - 单节点部署时副本数退化为 1，加入节点后自动变为三副本与 2 durable 写确认。代码结构对
 *     两者一致，只有副本集大小不同。
 *   - apply 必须确定性：命令内的时间戳、时长与门控结果一律由 Leader 带入，apply 不读时钟与
 *     配置。
 */

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "common/config.h"
#include "engine/ai_task_input.h"
#include "engine/chunkstore.h"
#include "engine/engine_components.h"
#include "engine/lineage_report_blob.h"
#include "engine/metastate.h"
#include "engine/placement.h"
#include "engine/placement_auto.h"
#include "engine/raftnode.h"
#include "common/ratelimit.h"
#include "engine/rpc.h"
#include "engine/qc_worker_heartbeat_fence.h"
#include "engine/storage_engine.h"
#include "engine/types.h"

namespace sp {
namespace engine {

// 前向声明：P4 测试专用的已提交激活 apply 夹具（实现位于测试 TU）。只用于授予友元，使其能在
// `Raft::start` 之前直接驱动下面的私有专用方法；不新增任何生产公开访问器，也不改变启动/apply
// 路径或命令版本登记。
namespace lineage_evidence_fixture {
class CommittedActivationApplyHarness;
}  // namespace lineage_evidence_fixture

/** @brief 已上传的一个分片。 */
struct UploadPartRecord {
    int m_nNumber = 0;
    uint64_t m_u64Size = 0;
    std::string m_strSha256;
};

/** @brief 上传会话的引擎内部表示：分片元数据、装配所有权与展示字段。 */
struct UploadState {
    std::string m_strUploadId;
    std::string m_strBlobId;
    std::string m_strProjectId;
    uint64_t m_u64Size = 0;
    std::string m_strSha256;
    uint64_t m_u64PartSize = 0;
    std::string m_strState;      // OPEN / ASSEMBLING / COMPLETE / EXPIRED
    std::string m_strExpiresAt;
    std::vector<UploadPartRecord> m_vParts;
    // 装配起点：由 begin_assemble 命令携带的 Leader 时刻写入，供 ASSEMBLING 会话的过期
    // 判定（apply 不读时钟与配置）。
    //
    // 旧快照恢复时缺失为 0，视为未装配；0 的会话不会被 expire_upload 当作可过期，保守跳过。
    int64_t m_i64AssemblingStartedMs = 0;
    // 发起装配的节点（诊断用，可选）。
    std::string m_strAssemblerNodeId;
    // ---- 装配所有权（cv=3，§6.1；只在 feature/resumable_upload_assembly 启用后生效） ----
    // 装配所有权代次：OPEN 为 0，首次 claim 分配 1，每次合法接管递增，不回退、不复用。
    //
    // - 旧会话缺该字段时为 0（升级前进入 ASSEMBLING）。首次合法接管分配 1；不带代次的旧
    //   装配提交一律被拒绝。
    // - 它是区分新旧装配实例的唯一权威：同 node_id 重启的旧实例与接管者只能靠 epoch 区分，
    //   不能只看 assembler_node_id。
    uint64_t m_u64AssemblyEpoch = 0;
    // 当前 epoch 的租约到期时刻，取 Leader 写入的 now_ms 加租约时长；apply 只比较命令时间。
    int64_t m_i64AssemblyLeaseExpiresMs = 0;
    // 总装配期限，取首次装配起点加 ASSEMBLING_TTL；接管不重置它，它是总期限而非每次尝试的
    // 期限。
    //
    // 0 表示旧会话缺该字段（未知）：此时接管被拒绝并要求显式迁移，绝不把未知当成无限续期。
    int64_t m_i64AssemblyDeadlineMs = 0;
    // 当前装配者标识（诊断用；权威是 epoch）。
    std::string m_strAssemblyOwner;
    // 会话被强制结束的原因（如首次整文件校验失败）。诊断用，不参与状态机判定。
    std::string m_strExpireReason;
    // 展示用原始文件名（客户端创建上传时提供，可为空）。
    //
    // 只用于 `GET /v1/uploads` 列表回显；不得作为本地路径或键的一部分，也不参与内容寻址与
    // 幂等指纹。
    std::string m_strFilename;
    // 会话创建时刻，取 Leader 写入的 RFC3339。
    //
    // 旧会话缺该字段时为空，列表排序回落到 `expires_at`：同一 TTL 配置下与创建顺序一致，
    // TTL 改过时只影响旧记录的相对顺序。
    std::string m_strCreatedAt;
    // 上传者身份，创建会话时由网关认证上下文带入；旧记录为空。
    //
    // 展示用，不参与鉴权：权限仍由每次请求的项目授权裁决，历史记录只回答「谁传的」。
    std::string m_strUploadedById;
    std::string m_strUploadedByName;
    // 完成时刻，取 Leader 写入的 RFC3339；旧记录或装配前完成路径可能为空。
    //
    // 列表用它与 created_at 的差值给出传输耗时；apply 不读时钟。
    std::string m_strCompletedAt;
};

/**
 * @brief 离线管理队列单项的消费结果分类（§10.1）。
 *
 * 纯函数、无状态：把「提交返回了什么」与「该怎么处置队列」分开，四类判据可被单独覆盖。
 *
 * - `kTransientRetry`：未提交、Leader 未知、网络或多数派失败、版本门控、落盘失败。保留原
 *   条目、有限退避重试，不越过该序号。
 * - `kSuccess`：确定性业务成功或命中成功缓存。同步删除条目与本地状态，按序继续。
 * - `kBlocked`：确定性业务失败或命中失败缓存。保留原条目加 blocked 诊断，停止重试。
 * - `kAnomaly`：无法解析的响应。保留并报告异常，不推断成功，阻断消费与 readiness。
 *
 * 关键约束：提交成功不等于业务成功。`ok=false` 必须是 `kBlocked`，绝不能走删除路径。
 */
enum class AdminQueueOutcome { kTransientRetry, kSuccess, kBlocked, kAnomaly };

/** @brief 分类一次提交结果，输入是 commit 或 propose 返回的原始字符串。 */
AdminQueueOutcome classifyAdminQueueOutcome(const std::optional<std::string> &optResult);

/**
 * @brief 在队列视角归类共享预检的拒绝（P2）。
 *
 * 共享预检把"版本门控拒绝"与"成员配置在途拒绝"分成两类；队列侧对它们都是**保留条目、不写
 * blocked、短退避重试**，但原因标签不同以便日志可分辨。版本门控一项沿用既有"只认错误码"的
 * 判据（与 `isClusterVersionRejection` 同口径但不复用/不扩大它），在途一项单独认自己的错误码。
 */
enum class AdminQueueGateRetry { kNone = 0, kVersionGate, kPredecessorConfInFlight };

/** @brief 由共享预检拒绝结果得到队列重试类别；非重试类别返回 `kNone`（单次解析）。 */
AdminQueueGateRetry classifyAdminQueueGateRetry(const std::string &strResult);


/**
 * @brief 一次回填推进的报告，只含观测值，不含业务数据。
 *
 * 放在类外以便测试与观测代码命名它；内容全部由本地游标与提交结果派生，不参与任何 apply
 * 判据。
 */
struct ChunkGcBackfillReport {
    bool m_bRan = false;
    std::string m_strRefused;  // not_leader / not_enabled / version_gate
    uint64_t m_u64Pages = 0;
    uint64_t m_u64Items = 0;
    uint64_t m_u64Applied = 0;
    uint64_t m_u64Skipped = 0;
    bool m_bPassComplete = false;
    bool m_bReconciled = false;
    uint64_t m_u64Remaining = 0;
    uint64_t m_u64Unrepresentable = 0;
    std::string m_strError;  // scan_failed / commit_failed / reconcile_failed
};

/**
 * @brief 共享提交预检的结果类别（P2）。
 *
 * 只表达"该命令此刻能否被**提交**"，不表达业务成败，也不含任何要通过结论：
 * 通过由 `kAccepted` 单独表达，仍然只是"允许继续走到 append"。
 *
 * - `kAccepted`：没有被预检阻断，可以继续走既有 append 路径。
 * - `kVersionGateRejected`：既有提交侧版本门控拒绝（`cluster_version_too_old`）。
 * - `kPredecessorConfInFlight`：观察到的 Leader 仍有在途成员配置，拒绝该休眠选择器对应的命令。
 */
enum class SubmissionPreflightOutcome {
    kAccepted = 0,
    kVersionGateRejected,
    kPredecessorConfInFlight,
};

/**
 * @brief 共享提交预检裁决：类别 + 已拼装好的业务错误结果。
 *
 * `m_strRejection` 只在非 `kAccepted` 时填写，就是回给调用方的完整结果 JSON；
 * 它由预检内部按既有文案拼装，调用方不得改写或另造文案。
 */
struct SubmissionPreflight {
    SubmissionPreflightOutcome m_eOutcome = SubmissionPreflightOutcome::kAccepted;
    std::string m_strRejection;
};

/**
 * @brief 存储引擎：对象与版本的读写、上传装配、转换任务、标注与在线管理。
 *
 * 只经 StorageEngine 接口对外；Raft 与 RocksDB 的状态推进全部在 apply 内完成。
 */
class DistributedEngine : public StorageEngine, public NodeRpcBackend {
public:
    /**
     * @brief Blob 读取的本地持久化模式。
     *
     * - kNormal：现有 Blob/API 行为；摘要不符可隔离坏副本，远端回退可重建本地副本。
     * - kNoLocalPersistence：只读观察（主动学习反馈检查）；保留同样的本地优先、
     *   远端回退与字节/摘要校验，但不得隔离、覆盖或写入任何本地副本。
     */
    enum class BlobReadMode { kNormal, kNoLocalPersistence };
    /**
     * @brief 副本复制结果：durable 副本数（含主副本）与是否至少一个目标因容量不足被拒。
     *
     * 后者让最终 HTTP 响应在未达写门槛时区分 507 与 503。放在命名空间作用域，便于测试钩子
     * 的 friend 声明引用。
     */
    struct ReplicaCopyResult {
        int m_nDurable = 0;
        bool m_bCapacityRejected = false;
    };

    explicit DistributedEngine(const Config &pConfig);
    DistributedEngine(const Config &pConfig, EngineComponents components);
    ~DistributedEngine() override;
    DistributedEngine(const DistributedEngine &) = delete;
    DistributedEngine &operator=(const DistributedEngine &) = delete;

    bool start() override;
    void stop() override;
    bool ready(std::string &strDetail) override;
    bool isClusterVoter() const override;
    std::string backendName() const override;

    // ---- 命令版本与滚动升级 ----
    /**
     * @brief apply 是否已因未知命令或命令版本不匹配 fail-stop。
     *
     * 置位后本节点不再推进 lastApplied（Raft 层短路），readiness 失败，但进程不退出、数据
     * 不清除：halt 的原因是版本不匹配而不是数据损坏，降级为只读加告警比崩溃重启更可运维，
     * 重启也无济于事。
     */
    bool applyHalted() const { return m_bApplyHalted.load(); }
    /** @brief 首个致停命令的 op（空串表示命令无法解析）与 Raft 日志索引，诊断用。 */
    std::string applyHaltedOp() const;
    uint64_t applyHaltedIndex() const;

    EngineResult createUpload(const std::string &strProjectId, uint64_t u64Size,
                              const std::string &strSha256, const std::string &strFilename,
                              const std::string &strUploadedById,
                              const std::string &strUploadedByName,
                              const std::string &strIdempotencyKey) override;
    EngineResult getUpload(const std::string &strProjectId,
                           const std::string &strUploadId) override;
    EngineResult listUploads(const std::string &strProjectId, int nLimit,
                             const std::string &strCursor,
                             const std::string &strState) override;
    /** @brief 兼容 4 参旧调用点（单元测试、离线工具）：没有文件名等价于空文件名。 */
    EngineResult createUpload(const std::string &strProjectId, uint64_t u64Size,
                              const std::string &strSha256,
                              const std::string &strIdempotencyKey) {
        return createUpload(strProjectId, u64Size, strSha256, std::string(), std::string(),
                            std::string(), strIdempotencyKey);
    }
    EngineResult putPart(const std::string &strProjectId, const std::string &strUploadId,
                         int nPartNumber, const char *pData, uint64_t u64Length,
                         const std::string &strDeclaredSha256) override;
    EngineResult putPartStream(const std::string &strProjectId,
                               const std::string &strUploadId, int nPartNumber,
                               uint64_t u64Length,
                               const std::function<size_t(char *, size_t)> &fnRead,
                               const std::string &strDeclaredSha256) override;
    EngineResult completeUpload(const std::string &strProjectId,
                                const std::string &strUploadId) override;
    EngineResult deleteUpload(const std::string &strProjectId,
                              const std::string &strUploadId) override;

    EngineResult readBlob(const std::string &strProjectId, const std::string &strBlobId,
                           const std::string &strRangeHeader, const std::string &strIfNoneMatch,
                           const std::string &strIfRange, bool bHead) override;

    EngineResult createPackage(const std::string &strProjectId,
                                const std::string &strIdempotencyKey) override;
    EngineResult createVersion(const std::string &strProjectId, const std::string &strPackageId,
                               const std::string &strIdempotencyKey,
                               int nExpectedParentVersion,
                               const std::optional<Json> &optSource,
                               const std::string &strNote) override;
    EngineResult setManifest(const std::string &strProjectId, const std::string &strPackageId,
                             int nVersion, const Json &jsManifest) override;
    EngineResult publishVersion(const std::string &strProjectId,
                                const std::string &strPackageId, int nVersion,
                                const std::string &strManifestDigest,
                                const std::string &strIdempotencyKey) override;
    EngineResult reserveFeedbackRaw(const std::string &strProjectId,
                                    const Json &jsRequest,
                                    const std::string &strIdempotencyKey) override;
    EngineResult getVersion(const std::string &strProjectId, const std::string &strPackageId,
                             int nVersion) override;
    EngineResult listVersions(const std::string &strProjectId,
                              const std::string &strPackageId, int nLimit,
                              const std::string &strCursor, bool bCanWrite) override;
    EngineResult deleteVersion(const std::string &strProjectId,
                               const std::string &strPackageId, int nVersion) override;

    // ---- 主动学习反馈只读检查（docs/active-learning-feedback-intake-contract.md）----
    //
    // 只读、无命令提交：先经 ReadIndex 取得新鲜读视图，再按“项目归属 -> 版本存在 ->
    // PUBLISHED -> Manifest 摘要 -> 唯一路径 -> Blob 大小/归属/已提交 -> 实际字节摘要”
    // 顺序 fail-closed 检查。反馈解析只在本进程内存中进行，未知格式保留原文件。
    EngineResult activeLearningCapability(const std::string &strProjectId) override;
    EngineResult inspectActiveLearningFeedback(const std::string &strProjectId,
                                              const std::string &strPackageId, int nVersion,
                                              const std::string &strManifestDigest,
                                              const std::string &strPath,
                                              const std::string &strSha256) override;

    EngineResult listPackages(const std::string &strProjectId,
                              const PackageQuery &query) override;
    EngineResult projectSummary(const std::string &strProjectId) override;

    EngineResult authenticate(const std::string &strToken, bool bRequireWrite) override;

    // ---- 用户账号与会话（docs/ui-username-password-auth-design.md §5.2）----
    EngineResult webLogin(const std::string &strUsername, const std::string &strPassword,
                          const std::string &strClient, const std::string &strClientIp) override;
    EngineResult webSession(const std::string &strSessionDigest,
                                    const std::string &strProjectId = "",
                                    bool bTouch = true) override;
    EngineResult webSelectProject(const std::string &strSessionDigest,
                                  const std::string &strProjectId) override;
    EngineResult webRenewCsrf(const std::string &strSessionDigest,
                              const std::string &strCsrfDigest) override;
    EngineResult webLogout(const std::string &strSessionDigest) override;

    // ---- 在线管理入口 ----
    // 操作者与会话摘要由受信入口构造，来源恒为 online；接口注释见 storage_engine.h。
    EngineResult adminListProjects(int nLimit, const std::string &strCursor) override;
    EngineResult adminCreateProject(const std::string &strOperatorUserId,
                                    const std::string &strSessionDigest,
                                    const std::string &strAdminOpId,
                                    const std::string &strProjectName,
                                    const std::string &strProjectId) override;
    EngineResult adminListTokens(const std::string &strProjectId, int nLimit,
                                 const std::string &strCursor) override;
    EngineResult adminIssueToken(const std::string &strOperatorUserId,
                                 const std::string &strSessionDigest,
                                 const std::string &strAdminOpId, const std::string &strProjectId,
                                 bool bCanWrite, const std::string &strTokenPlaintext) override;
    EngineResult adminRevokeToken(const std::string &strOperatorUserId,
                                  const std::string &strSessionDigest,
                                  const std::string &strAdminOpId,
                                  const std::string &strDigest) override;
    EngineResult adminRevokeAllTokens(const std::string &strOperatorUserId,
                                      const std::string &strSessionDigest,
                                      const std::string &strAdminOpId,
                                      const std::string &strProjectId) override;
    EngineResult workflowRequest(const std::string &strProjectId, const std::string &strUserId,
                                  const std::string &strSessionDigest, const std::string &strOperation,
                                  const Json &jsInput, const std::string &strIdempotencyKey) override;
    /**
     * @brief 主动学习人工工作流唯一入口（docs/active-learning-workflow-contract.md）。
     *
     * 写操作（feedback-register / inventory-freeze / plan-*）要求项目 `data.manage`、用户会话
     * 与 `Idempotency-Key`，全部经独立的 cv=14 `active_learning_v1` 命令提交；读操作
     * （feedback-list / inventory-list / plan-list / plan-get / plan-export）走 ReadIndex
     * 新鲜读，不写状态机。草稿计划只对有管理写权限的会话可见。
     *
     * 服务端不采信请求正文里的项目、操作者、权限、状态、评审人或返回名单：项目与操作者由
     * 受信入口传入，时间由服务端在提交时填入命令。
     */
    EngineResult activeLearningRequest(const std::string &strProjectId, const std::string &strUserId,
                                       const std::string &strSessionDigest,
                                       const std::string &strOperation, const Json &jsInput,
                                       const std::string &strIdempotencyKey) override;
    /**
     * @brief 采集任务与执行单唯一入口（docs/collection-task-management-design.md §7）。
     *
     * 与主动学习工作流独立。读操作
     * （capability/list/get/revision-list/closure-export/handover-get/return-get）走
     * ReadIndex 新鲜读，不写状态机；写操作
     * （create/confirm/assign/register/refresh/dispose/close/reopen/issue/return-import/
     * revise/activate/discard-revision/order-revise/cancel-request/cancel-confirm）要求
     * 项目 `data.manage`、用户会话与 `Idempotency-Key`。未迁移任务继续经 cv=17
     * `collection_task_v1`；修订写入、执行单生命周期与迁移后任务的常规写入经 cv=18
     * `collection_task_v2`。参数顺序与 activeLearningRequest 不同：幂等键在输入之前。
     */
    EngineResult collectionTaskRequest(const std::string &strProjectId,
                                       const std::string &strUserId,
                                       const std::string &strSessionDigest,
                                       const std::string &strOperation,
                                       const std::string &strIdempotencyKey,
                                       const Json &jsInput) override;
    /**
     * @brief 读血缘能力：功能开关、登记水位、命令版本与固定限制。
     *
     * 只读本地状态机（经 ReadIndex 屏障），不提交命令；关闭时仍返回历史水位。
     */
    EngineResult lineageCapability(const std::string &strProjectId) override;
    EngineResult lineageListParsers() override;
    EngineResult lineageCreateImport(const std::string &strProjectId, const std::string &strUserId,
                                     const std::string &strSessionDigest, const Json &jsRequest,
                                     const std::string &strIdempotencyKey) override;
    EngineResult lineageListImports(const std::string &strProjectId, const std::string &strState,
                                    int nLimit, const std::string &strCursor) override;
    EngineResult lineageGetImport(const std::string &strProjectId,
                                  const std::string &strImportId) override;
    EngineResult lineageListImportItems(const std::string &strProjectId,
                                        const std::string &strImportId,
                                        const std::string &strStatus, int nLimit,
                                        const std::string &strCursor) override;
    EngineResult lineageImportAction(const std::string &strProjectId,
                                     const std::string &strImportId, const std::string &strAction,
                                     const Json &jsRequest, const std::string &strUserId,
                                     const std::string &strSessionDigest,
                                     const std::string &strIdempotencyKey) override;
    EngineResult lineageQuery(const std::string &strProjectId, const std::string &strDirection,
                              const Json &jsRequest, const std::string &strUserId,
                              const std::string &strSessionDigest = std::string(),
                              const std::string &strIdempotencyKey = std::string()) override;
    EngineResult lineageGetQuery(const std::string &strProjectId, const std::string &strQueryId,
                                 int nLimit, const std::string &strCursor) override;
    EngineResult lineageExportQuery(const std::string &strProjectId, const std::string &strQueryId,
                                    const std::string &strFormat) override;
    EngineResult lineagePurgeQuery(const std::string &strProjectId, const std::string &strQueryId,
                                   const Json &jsRequest, const std::string &strUserId,
                                   const std::string &strSessionDigest,
                                   const std::string &strIdempotencyKey) override;
    EngineResult lineageGetEvidence(const std::string &strProjectId,
                                    const std::string &strEvidenceId) override;
    EngineResult lineageListConflicts(const std::string &strProjectId, const std::string &strState,
                                      int nLimit, const std::string &strCursor) override;
    EngineResult lineageGetConflict(const std::string &strProjectId,
                                    const std::string &strConflictId) override;
    EngineResult lineageResolveConflict(const std::string &strProjectId,
                                        const std::string &strConflictId, const Json &jsRequest,
                                        const std::string &strUserId,
                                        const std::string &strSessionDigest,
                                        const std::string &strIdempotencyKey) override;
    EngineResult lineageCreateBackfill(const std::string &strProjectId, const Json &jsRequest,
                                       const std::string &strUserId,
                                       const std::string &strSessionDigest,
                                       const std::string &strIdempotencyKey) override;
    EngineResult lineageGetBackfill(const std::string &strProjectId,
                                    const std::string &strTaskId) override;
    EngineResult lineageSetFeature(const std::string &strUserId, const std::string &strSessionDigest,
                                   const Json &jsRequest,
                                   const std::string &strIdempotencyKey) override;
    EngineResult lineageEnableReportBlobGate(const std::string &strUserId,
                                             const std::string &strSessionDigest,
                                             const Json &jsRequest,
                                             const std::string &strIdempotencyKey) override;
    EngineResult lineageEnableReportBlobRetireGate(const std::string &strUserId,
                                                   const std::string &strSessionDigest,
                                                   const Json &jsRequest,
                                                   const std::string &strIdempotencyKey) override;
    /**
     * @brief CV47 Phase A 精确副本写入：本地 ChunkStore + 冻结目标 RPC。
     *
     * 只有 `kDurableFresh`/`kDurableExisting` 计为 durable；conflict 或容量不足直接拒绝，
     * 不做部分发布。`vDurable` 返回排序去重的目标子集，供 chunk-commit/publish 使用。
     */
    bool lineageWriteReportBlobStageReplicas(
        const ReportBlobStageWriteRequest &request, std::vector<std::string> &vDurable,
        std::vector<lineage_report_blob::ReplicaProof> &vProofs, std::string &strReason,
        ReportBlobStageWriteStatus &eStatus);
    EngineResult lineageCreateRebuild(const std::string &strProjectId, const Json &jsRequest,
                                      const std::string &strUserId,
                                      const std::string &strSessionDigest,
                                      const std::string &strIdempotencyKey) override;
    EngineResult lineageGetRebuild(const std::string &strProjectId,
                                   const std::string &strTaskId) override;
    // ---- AI 官方端点配置与能力（Pass 2）----
    /** @brief 读取 OpenAI 配置；未配置时返回默认官方根与 revision=0。 */
    EngineResult aiOpenAiConfigGet() override;
    /** @brief PUT 配置；入口只做归一化/形状校验，管理员与 revision 在 apply 复核。 */
    EngineResult aiOpenAiConfigPut(const std::string &strUserId,
                                   const std::string &strSessionDigest,
                                   const Json &jsRequest,
                                   const std::string &strIdempotencyKey) override;
    /** @brief 项目 AI 能力；任务未启用前恒为 disabled。 */
    EngineResult aiCapability(const std::string &strProjectId) override;
    /** @brief cv28 全局 AI 能力开关（管理员会话 + revision CAS）；默认全关。 */
    EngineResult aiSetFeatures(const std::string &strUserId,
                               const std::string &strSessionDigest, const Json &jsRequest,
                               const std::string &strIdempotencyKey) override;
    /** @brief 读取当前 AI 能力开关头（管理员 read）。 */
    EngineResult aiGetFeatures() override;
    /** @brief cv28 登记项目 AI Worker（服务端派生会话绑定，只收 user/project）。 */
    EngineResult aiRegisterWorker(const std::string &strUserId,
                                  const std::string &strSessionDigest,
                                  const Json &jsRequest,
                                  const std::string &strIdempotencyKey) override;
    /** @brief cv28 更新登记（enabled 关闭立即撤销领取/写入资格）。 */
    EngineResult aiUpdateWorker(const std::string &strUserId,
                                const std::string &strSessionDigest,
                                const std::string &strWorkerId, const Json &jsRequest,
                                const std::string &strIdempotencyKey) override;
    /** @brief 读取单条 Worker 登记（管理员 read）。 */
    EngineResult aiGetWorker(const std::string &strWorkerId) override;
    /** @brief 列出 Worker 登记（可按项目过滤，有界）。 */
    EngineResult aiListWorkers(const std::string &strProjectId, int nLimit) override;
    /** @brief 读取单项目 AI 激活（管理员）；bQc 选择独立 QC 激活族。 */
    EngineResult aiProjectActivationGet(const std::string &strProjectId,
                                        bool bQc = false) override;
    EngineResult qcWorkerReadinessGet(const std::string &strAdminUserId,
                                      const std::string &strAdminSessionDigest,
                                      const std::string &strProjectId) override;
    EngineResult qcWorkerReadinessPut(const std::string &strAdminUserId,
                                      const std::string &strAdminSessionDigest,
                                      const std::string &strProjectId,
                                      const Json &jsRequest,
                                      const std::string &strIdempotencyKey) override;
    EngineResult qcWorkerReadinessHeartbeat(const std::string &strSessionDigest,
                                            const Json &jsRequest) override;
    /** @brief cv33/cv35 写入/更新单项目 AI 激活（管理员 + revision CAS）。 */
    EngineResult aiProjectActivationPut(const std::string &strUserId,
                                        const std::string &strSessionDigest,
                                        const std::string &strProjectId,
                                        const Json &jsRequest,
                                        const std::string &strIdempotencyKey,
                                        bool bQc = false) override;
    /** @brief cv33/cv35 撤销单项目 AI 外发（管理员 + revision CAS）。 */
    EngineResult aiProjectActivationDisable(const std::string &strUserId,
                                            const std::string &strSessionDigest,
                                            const std::string &strProjectId,
                                            std::uint64_t u64ExpectedRevision,
                                            const std::string &strIdempotencyKey,
                                            bool bQc = false) override;
    /** @brief 专用 QC Worker 有界队列发现；只返回 task_id/游标。 */
    EngineResult aiNextQcTask(const std::string &strProjectId,
                              const std::string &strUserId,
                              const std::string &strSessionDigest,
                              const std::string &strAfterTaskId,
                              bool bAllowSyncClaims = false) override;
    /** @brief cv33 签发专用 Worker 凭据；明文令牌只在创建响应出现一次。 */
    EngineResult aiWorkerCredentialIssue(const std::string &strUserId,
                                         const std::string &strSessionDigest,
                                         const std::string &strWorkerId,
                                         const Json &jsRequest,
                                         const std::string &strIdempotencyKey) override;
    /** @brief cv33 撤销专用 Worker 凭据（摘要 + generation CAS）。 */
    EngineResult aiWorkerCredentialRevoke(const std::string &strUserId,
                                          const std::string &strSessionDigest,
                                          const std::string &strWorkerId,
                                          const Json &jsRequest,
                                          const std::string &strIdempotencyKey) override;
    /** @brief 项目内任务摘要；跨项目/不存在统一 404，不返回 digest/secret。 */
    EngineResult aiGetTask(const std::string &strProjectId,
                           const std::string &strTaskId) override;
    /** @brief 项目内成功结果读取；只返回规范化结果、稳定投影与 stale/applicable。 */
    EngineResult aiGetTaskResult(const std::string &strProjectId,
                                 const std::string &strTaskId) override;
    /**
     * @brief AI 任务准入入口：需项目 AI 能力（annotation/qc）开启且存在已登记 Worker。
     *
     * 不读 HTTP 时长；通过 prepareAiTaskInput 读取本地预览索引/Blob/chunk 后冻结输入。
     * 不论开关如何，响应一律 execution_supported=false：任务级只读授权闸门落地之前不
     * 声称可执行。历史 provisional 夹具仅用于单测。
     */
    EngineResult aiCreateTaskAdmission(const std::string &strProjectId,
                                       const Json &jsRequest,
                                       const std::string &strUserId,
                                       const std::string &strSessionDigest,
                                       const std::string &strIdempotencyKey);
    /** @brief 仅测试：为临时项目开启 provisional 准入闸门；不暴露 HTTP。 */
    bool enableAiAdmissionForTest(const std::string &strProjectId);
    /** @brief 仅测试：登记绑定项目+program 会话的 AI 执行身份。 */
    bool registerAiWorkerForTest(const std::string &strProjectId,
                                 const std::string &strUserId,
                                 const std::string &strSessionDigest);
    /** @brief 专用 worker 领取任务；生产路由默认因无登记而关闭。 */
    EngineResult aiClaimTask(const std::string &strProjectId, const std::string &strTaskId,
                             const Json &jsRequest, const std::string &strUserId,
                             const std::string &strSessionDigest);
    /** @brief 隔离执行的 v2 领取：服务端生成一次性 lease token，返回冻结描述符。 */
    EngineResult aiClaimTaskV2(const std::string &strProjectId,
                               const std::string &strTaskId, const Json &jsRequest,
                               const std::string &strUserId,
                               const std::string &strSessionDigest);
    /** @brief 仅测试/隔离服务：按任务+租约读取冻结索引/相机 Blob。 */
    EngineResult aiReadTaskScopedBlob(const std::string &strProjectId,
                                      const std::string &strTaskId,
                                      const std::string &strLeaseToken,
                                      const std::string &strBlobId,
                                      const std::string &strRangeHeader,
                                      const std::string &strIfNoneMatch,
                                      const std::string &strIfRange, bool bHead,
                                      const std::string &strUserId,
                                      const std::string &strSessionDigest);
    /** @brief 仅测试：开启隔离执行闸门（无 HTTP 入口，生产不可激活）。 */
    bool enableAiIsolatedExecutionForTest(const std::string &strProjectId);
    /** @brief 专用 worker 单次 begin-call 授权；runtime 默认关闭。 */
    EngineResult aiBeginWindowCall(const std::string &strProjectId,
                                   const std::string &strTaskId,
                                   const std::string &strWindowId, const Json &jsRequest,
                                   const std::string &strUserId,
                                   const std::string &strSessionDigest);
    /** @brief 专用 worker 失败/未知成本/耗尽结果与 FAILED 终结；成功语义仍关闭。 */
    EngineResult aiRecordWindowResult(const std::string &strProjectId,
                                      const std::string &strTaskId,
                                      const std::string &strWindowId,
                                      const Json &jsRequest, const std::string &strUserId,
                                      const std::string &strSessionDigest);
    /**
     * @brief 条件更新功能开关（cv=11）。
     * @note 管理入口负责权限与幂等；本方法只提交并翻译结果。
     */
    EngineResult lineageAdmin(bool bEnabled, uint64_t u64ExpectedRevision, int64_t i64NowMs,
                              const std::string &strUserId = std::string(),
                              const std::string &strSessionDigest = std::string());
    /**
     * @brief 提交一批已规范化的 native_fact（内部路径，不开放 HTTP 写接口）。
     *
     * 供自动登记/补登记使用；事实级去重由 apply 内的规范存储完成。
     */
    EngineResult lineageIngest(const std::string &strProjectId, const std::vector<Json> &vFacts);
    EngineResult adminListUsers(int nLimit, const std::string &strCursor) override;
    EngineResult adminCreateUser(const std::string &strOperatorUserId,
                                 const std::string &strSessionDigest,
                                 const std::string &strAdminOpId,
                                 const std::string &strUsername, const std::string &strPassword,
                                 const std::string &strDisplayName, bool bAdmin) override;
    EngineResult adminSetUserDisabled(const std::string &strOperatorUserId,
                                      const std::string &strSessionDigest,
                                      const std::string &strAdminOpId,
                                      const std::string &strUserId, bool bDisabled) override;
    EngineResult adminSetUserProject(const std::string &strOperatorUserId,
                                     const std::string &strSessionDigest,
                                     const std::string &strAdminOpId,
                                     const std::string &strUserId,
                                     const std::string &strProjectId, bool bCanWrite) override;
    EngineResult adminRevokeUserProject(const std::string &strOperatorUserId,
                                        const std::string &strSessionDigest,
                                        const std::string &strAdminOpId,
                                        const std::string &strUserId,
                                        const std::string &strProjectId) override;
    EngineResult adminRevokeUserSessions(const std::string &strOperatorUserId,
                                         const std::string &strSessionDigest,
                                         const std::string &strAdminOpId,
                                         const std::string &strUserId) override;
    /** @brief 复制功能标记的状态查询（§4 与 §5.3）。 */
    EngineResult adminFeatureFlags() override;
    EngineResult adminEnableSafeBlobGc(const std::string &strOperatorUserId,
                                       const std::string &strSessionDigest,
                                       const std::string &strAdminOpId) override;
    EngineResult adminEnableChunkRefIndex(const std::string &strOperatorUserId,
                                          const std::string &strSessionDigest,
                                          const std::string &strAdminOpId) override;
    /**
     * @brief conversion_cancel_resolution 复制功能标记的启用入口，本体为 cv=3 的复制边界命令。
     */
    EngineResult adminEnableConversionCancelResolution(const std::string &strOperatorUserId,
                                                       const std::string &strSessionDigest,
                                                       const std::string &strAdminOpId) override;
    /**
     * @brief admin_result_v1 复制边界的启用入口（cv=3 字面登记，§9 第 8 条）。
     *
     * 启用后 apply 才把确定性失败的首结果与审计并入同一 WriteBatch；边界之前的重放维持历史
     * 行为。
     */
    EngineResult adminEnableAdminResultV1(const std::string &strOperatorUserId,
                                          const std::string &strSessionDigest,
                                          const std::string &strAdminOpId) override;
    /**
     * @brief resumable_upload_assembly 复制边界的启用入口（cv=3 字面登记，§6.3）。
     *
     * 启用后装配所有权只由带代次的命令推进，无代次的旧装配命令被拒绝；边界之前维持历史
     * 行为。
     */
    EngineResult adminEnableResumableUploadAssembly(const std::string &strOperatorUserId,
                                                    const std::string &strSessionDigest,
                                                    const std::string &strAdminOpId) override;
    /**
     * @brief credential_order_v1 复制边界的在线启用入口，撤销改按 Raft 顺序裁决。
     *
     * 与其它复制标记入口同构：操作者与会话由受信入口传入，命令经 Raft 提交，并在 apply 内
     * 复核当前权限、去重、审计后写 `feature/credential_order_v1`（cv=3 字面登记）。
     *
     * 在线路由 `POST /v1/admin/features/credential-order-v1`、离线队列与 bootstrap、
     * sp-admin 入口都经 StorageEngine 接口委派到这里，gateway 不碰引擎内部。
     */
    EngineResult adminEnableCredentialOrderV1(const std::string &strOperatorUserId,
                                              const std::string &strSessionDigest,
                                              const std::string &strAdminOpId) override;

    EngineResult createConversion(const std::string &strProjectId,
                                  const std::string &strIdempotencyKey,
                                  const std::string &strSourcePackageId, int nSourceVersion,
                                  const std::string &strConverter,
                                  const Json &jsParameters) override;
    EngineResult listConversions(const std::string &strProjectId,
                                 const std::string &strStateFilter,
                                 const std::string &strPackageFilter, int nLimit,
                                 const std::string &strCursor) override;
    EngineResult getConversion(const std::string &strProjectId,
                               const std::string &strTaskId) override;
    EngineResult cancelConversion(const std::string &strProjectId,
                                  const std::string &strTaskId) override;
    EngineResult claimConversion(const std::string &strProjectId,
                                 const std::string &strWorkerId) override;
    EngineResult claimConversion(const std::string &strProjectId,
                                 const std::string &strWorkerId,
                                 const Json &jsCapabilities) override;
    EngineResult heartbeatConversion(const std::string &strProjectId,
                                     const std::string &strTaskId,
                                     const std::string &strWorkerId, int nProgress) override;
    EngineResult completeConversion(const std::string &strProjectId,
                                    const std::string &strTaskId,
                                    const std::string &strWorkerId,
                                    const std::string &strResultPackageId, int nResultVersion,
                                    const std::string &strConverterVersion) override;
    EngineResult failConversion(const std::string &strProjectId, const std::string &strTaskId,
                                 const std::string &strWorkerId,
                                 const std::string &strError) override;
    // ---- 时间标注（docs/lerobot-annotation-design.md §5）----
    EngineResult annotationCapability(const std::string &strProjectId,
                                      const std::string &strPackageId, int nVersion,
                                      bool bCanWrite) override;
    /**
     * @brief AI 任务固定输入准备（Pass 3，未接 HTTP/命令）。
     *
     * 入口在鉴权与用户选择之后调用：从 READY 工作区读取预览包/版本，按预览 Manifest 的
     * `previews/index.json` 条目读取并核验索引正文，取目标集真实 `duration_us`，复核
     * HDF5→LeRobot 派生完整性，再把冻结证据交给 `ai::readAiTaskInputWithPreviewEvidence`
     * 做 MetaState-only 复核。不写状态、不提交命令、不接受用户自带时长。
     *
     * @return `kTransient` 只表示本节点本次 Blob 读取失败；业务不匹配为 stale/incomplete/
     *         unauthorized。
     */
    ai::AiTaskInputResult prepareAiTaskInput(const ai::AiTaskInputRequest &request);
    EngineResult annotationPreviewSummary(const std::string &strProjectId,
                                          const std::string &strPackageId, int nVersion) override;
    EngineResult annotationPreviewEpisode(const std::string &strProjectId,
                                          const std::string &strPackageId, int nVersion,
                                          uint64_t u64EpisodeIndex) override;
    EngineResult annotationPrepare(const std::string &strProjectId,
                                   const std::string &strPackageId, int nVersion,
                                   const std::string &strIdempotencyKey) override;
    EngineResult annotationRebindPreview(const std::string &strProjectId,
                                         const Json &jsRequest) override;
    EngineResult annotationGetLabels(const std::string &strProjectId) override;
    EngineResult annotationPutLabels(const std::string &strProjectId, uint64_t u64ExpectedRevision,
                                     const Json &jsLabels) override;
    EngineResult annotationGetEpisode(const std::string &strProjectId,
                                      const std::string &strPackageId, int nVersion,
                                      uint64_t u64EpisodeIndex) override;
    EngineResult annotationClaim(const std::string &strProjectId, const std::string &strPackageId,
                                 uint64_t u64EpisodeIndex, const std::string &strUserId) override;
    EngineResult annotationRenew(const std::string &strProjectId, const std::string &strPackageId,
                                 uint64_t u64EpisodeIndex,
                                 const std::string &strLeaseToken) override;
    EngineResult annotationRelease(const std::string &strProjectId, const std::string &strPackageId,
                                   uint64_t u64EpisodeIndex,
                                   const std::string &strLeaseToken) override;
    EngineResult annotationSaveDraft(const std::string &strProjectId,
                                     const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                     const std::string &strLeaseToken, uint64_t u64ExpectedRevision,
                                     const Json &jsEvents, const Json &jsEpisode) override;
    EngineResult annotationSaveDraftAi(const std::string &strProjectId,
                                       const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                       const std::string &strLeaseToken,
                                       uint64_t u64ExpectedRevision, const Json &jsEvents,
                                       const Json &jsEpisode, const Json &jsEditReasons,
                                       const std::string &strUserId,
                                       const Json &jsActor) override;
    EngineResult annotationAiImport(const std::string &strProjectId,
                                    const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                    const std::string &strLeaseToken,
                                    uint64_t u64ExpectedDraftRevision,
                                    const std::string &strTaskId,
                                    const std::vector<std::string> &vSuggestionIds,
                                    const std::string &strIdempotencyKey,
                                    const std::string &strUserId,
                                    const Json &jsActor) override;
    EngineResult annotationSubmit(const std::string &strProjectId, const std::string &strPackageId,
                                  uint64_t u64EpisodeIndex, const std::string &strLeaseToken,
                                  uint64_t u64DraftRevision,
                                  uint64_t u64BaseEpisodePublishedVersion,
                                  const std::string &strIdempotencyKey, const Json &jsReview,
                                  const std::string &strUserId, const Json &jsActor = Json::object()) override;
    EngineResult annotationPutReview(const std::string &strProjectId,
                                     const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                     const std::string &strLeaseToken, const Json &jsReview,
                                     const std::string &strUserId,
                                     const std::string &strIdempotencyKey) override;
    EngineResult annotationListReviews(const std::string &strProjectId,
                                       const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                       int nLimit, const std::string &strCursor) override;
    EngineResult annotationListEpisodes(const std::string &strProjectId,
                                        const std::string &strPackageId, int nLimit,
                                        const std::string &strCursor) override;
    EngineResult annotationReadPreview(const std::string &strProjectId,
                                       const std::string &strPreviewPackageId, int nVersion,
                                       uint64_t u64EpisodeIndex, const std::string &strCameraKey,
                                       const std::string &strRangeHeader,
                                       const std::string &strIfNoneMatch,
                                       const std::string &strIfRange, bool bHead) override;

    EngineResult collectMetrics() override;
    int recoverExpiredLeases(int nLimit) override;
    int purgeDeletedVersions(int nLimit) override;
    int reclaimOrphans(int nLimit) override;
    /**
     * @brief 过期限流记录回收。
     *
     * login-attempt 记录按 60 秒窗口计数；保留 1 小时宽限后由 Leader 经 Raft 删除，避免未认证
     * 请求把复制日志与状态机撑大。
     */
    int sweepLoginAttempts(int nLimit) override;
    /** @brief 过期幂等记录回收（api.md 幂等约定）：按 IDEMPOTENCY_TTL_SECONDS 回收，返回删除条数。 */
    int sweepIdempotency(int nLimit) override;
    /** @brief 已撤销会话立即回收；已过期会话超过宽限期回收。返回本次删除条数。 */
    int sweepWebSessions(int nLimit) override;
    /**
     * @brief `adminop/` 去重记录的保留期回收（§5.9.4 遗留）。
     *
     * - 只按 Raft 日志压缩边界回收，不按时间过期：判据是记录里的 apply_index 加
     *   `kAdminOpReclaimSafetyMargin` 不超过当前快照 lastIncludedIndex，即该命令的日志条目
     *   已被压缩、不可能再作为日志条目重放。
     * - 未压缩到的记录一律保留（即使很旧）；时间不参与判定，因此不会删掉还能被重放的记录。
     * - Leader 门控、有界批（最多 max(nLimit,1)×4 条扫描、nLimit 条删除），经 Raft 提交。
     */
    int reclaimAdminOpRecords(int nLimit) override;
    /**
     * @brief Leader 维护：按激活记录有界扫描并提交既有 AI 任务过期 CAS。
     *
     * - 每轮最多处理一个激活项目，任务扫描为单页；游标有界，不累积项目/候选列表。
     * - 只提交 `ai_task_expire_v1`（cv27）既有命令；失去领导权立即停止，不推进游标。
     * - 激活记录含 disabled；停用项目仍可能有历史任务需要过期释放 pin。
     */
    int expireAiTasks(int nLimit) override;
    /**
     * @brief `admin_audit/` 审计的显式保留期回收。
     *
     * `ADMIN_AUDIT_RETENTION_DAYS <= 0` 表示不回收（默认）。只删 now_ms 不晚于截断时刻的
     * 条目，删除动作写独立族的留痕记录。
     */
    int pruneAdminAuditRecords(int nLimit) override;
    /**
     * @brief `adminop/` 回收的安全余量（条）。
     *
     * 命令显式携带它，apply 用同一值复核：即使将来不同二进制对本常量取值不同，各节点也按
     * 命令里的值得到一致结果。
     */
    static constexpr uint64_t kAdminOpReclaimSafetyMargin = 64;
    /** @brief 一条回收命令携带的 admin_op_id 上限（有界批的硬上界）。 */
    static constexpr size_t kAdminReclaimBatchMax = 256;
    /**
     * @brief 修复巡检（§6.3）：把本节点应持有但本地缺失的块从健康副本拉回。
     *
     * 只做存在性与长度检查，并处理已知坏块事件；整块 SHA-256 由独立 scrub 线程负责，不把维护
     * 主循环阻塞在哈希上。
     * @return 修复的块数。
     */
    int repairMissingReplicas(int nLimit);
    /**
     * @brief 启用或停用 safe_blob_gc 复制功能标记。
     *
     * 经 Raft 提交 enable_safe_blob_gc（cv=3，受提交侧混跑门控保护）。apply 成功即复制边界：
     * 边界之后迟到的旧 delete_object 与 purge_object 保守跳过，Manifest 与发布复核生效；边界
     * 之前重放旧日志维持历史语义。
     * @return 提交失败（门控拒绝、未达多数派、落盘失败）返回 false，标记状态不变；调用方不得
     *         把 false 当成已启用。
     */
    bool enableSafeBlobGc(bool bEnabled);
    /** @brief 只读：safe_blob_gc 标记是否已启用，供运维巡检与测试断言。 */
    bool safeBlobGcEnabled();
    /**
     * @brief 启用或停用 conversion_cancel_resolution 复制功能标记（§3.1 第 3、4 条）。
     *
     * 经 Raft 提交 enable_conversion_cancel_resolution（cv=3，受提交侧混跑门控保护）。apply
     * 成功即复制边界：边界之后失败终态与租约回收以当前记录的 cancel_requested 裁决，边界
     * 之前重放旧日志维持历史语义。
     * @return 提交失败返回 false，标记状态不变；调用方不得把 false 当成已启用。
     */
    bool enableConversionCancelResolution(bool bEnabled);
    /** @brief 只读：conversion_cancel_resolution 标记是否已启用，供运维巡检与测试断言。 */
    bool conversionCancelResolutionEnabled();
    /**
     * @brief 建立「可恢复且有期限的上传装配」的复制边界（§6.3）。
     *
     * 经 Raft 提交 enable_resumable_upload_assembly（cv=3，受提交侧混跑门控保护）。apply 成功
     * 即边界：之后装配所有权（epoch、租约、总期限）只由 claim、renew、complete_v3 推进，无
     * 代次的旧装配命令被拒绝；边界之前重放旧日志维持历史语义。
     * @return 提交失败返回 false，标记不变。
     */
    bool enableResumableUploadAssembly(bool bEnabled);
    /** @brief 只读：resumable_upload_assembly 标记是否已启用；apply 内读状态机键，确定性。 */
    bool resumableUploadAssemblyEnabled();
    /**
     * @brief 周期 scrub 线程主体。
     *
     * 按 chunk_id 分页扫描本地应存副本，每块强制完整校验，发现坏块走既有隔离与修复路径，不在
     * 本地自行推进副本元数据；按 SCRUB_BANDWIDTH 限速。单轮失败只记日志，不终止线程。
     */
    void scrubLoop();
    /**
     * @brief 单页 scrub：扫描最多 nMax 个本地块，返回已校验块数。
     *
     * 游标在内存（`m_strScrubAfterChunkId`），重启可从头开始。
     */
    size_t scrubLocalChunks(size_t nMax);
    /** @brief ticker 线程主体；把异常边界移出线程入口，便于 fail-stop 前记录。 */
    void tickerLoop();
    /**
     * @brief 血缘导入串行 worker 主体（独立于 Raft tick）。
     *
     * 导入物化可能长时间阻塞；放在 ticker 线程会停掉 `m_raft->tick()`，健康 Leader 会在单次
     * 阻塞导入期间失去选举。该线程独占执行 `lineageImportSweep()`，同一时刻最多一个扫描/物化。
     * 停机通过条件变量立即唤醒，join 有界。
     */
    void lineageImportLoop();
    /**
     * @brief 在独立线程执行装配恢复。
     *
     * 维护入口只投递一次有界扫描，不能把 ticker 阻塞在完整对象装配或停机收尾上。
     */
    void recoverAssemblingBatch(int nLimit);
    /**
     * @brief ticker fail-stop：尽力记录后 `_Exit(EXIT_FAILURE)`。
     *
     * `m_fnTestFailStop` 非空时为测试缝，不真终止进程。
     */
    void tickerFailStop(const std::string &strDetail);
    /**
     * @brief 反向索引审计与回填：Leader 门控加有界批量。
     *
     * 抽样重建期望索引键集并与实际对比：
     * - 缺失立即补写，经 Raft repair_chunk_refs，保守方向、宁多勿漏。
     * - 多余只告警 `engine.chunkref_orphan` 并保留；绝不凭单点证据直接删，多余索引挡住的是
     *   删除，误删索引才会丢数据。
     *
     * 标记已启用时，首轮完成全量对账后置回填完成标志。
     */
    int auditChunkRefs(int nLimit) override;
    bool maybeSnapshot() override;
    void recoverAssembling(int nLimit) override;
    /** @brief 测试与停机辅助：等待当前异步装配恢复轮收尾；生产维护入口不调用。 */
    void waitAssemblyRecoveryForTest();
    void expireStaleUploads(int nLimit) override;
    void cleanupTemporaryDirs(int nLimit) override;

    // ---- NodeRpcBackend：把对端 RPC 转成本地引擎动作 ----
    std::optional<RequestVoteReply> onRequestVote(const RequestVoteArgs &args) override;
    std::optional<AppendEntriesReply> onAppendEntries(const AppendEntriesArgs &args) override;
    bool onInstallSnapshot(uint64_t u64Term, const std::string &strLeaderId,
                           uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm,
                           const std::string &strSnapshot) override;
    /** @brief 分块快照接收：转发给本地 RaftNode；接收侧无开关兼容。 */
    bool onInstallSnapshotChunked(const SnapshotChunkMessage &msg) override;
    /** @brief 本节点快照能力，随 Membership 上报。 */
    SnapshotCapabilities onSnapshotCapabilities() const override;
    uint64_t onCurrentTerm() const override;
    /**
     * @brief 身份判定，转发给本地 RaftNode 的成员视图。
     *
     * 供 RPC 层在任期处理之前拒绝非成员或被移除的节点（身份先于任期，见
     * `docs/raft-membership` 设计 §4.10）。
     * @return Raft 尚未装配时返回 `std::nullopt`（不知道），由 RPC 层退回配置表判定。
     */
    std::optional<bool> onIsMember(const std::string &strNodeId) const override;
    std::optional<bool> onIsVoter(const std::string &strNodeId) const override;
    ReplicaWriteStatus onStoreReplicaChunk(const std::string &strChunkId, uint64_t u64Generation,
                                           const char *pData, uint64_t u64Length,
                                           std::string &strError) override;
    /** @brief typed 报告 Blob stage 副本写；只读校验 stage/hold/placement，不写元数据。 */
    ReportBlobStageWriteResult onStoreReportBlobStageChunk(
        const ReportBlobStageWriteRequest &request) override;
    bool onReadReplicaChunk(const std::string &strChunkId, uint64_t u64Offset,
                            uint64_t u64Length, std::string &strOut,
                            std::string &strError) override;
    bool onDeleteReplicaChunk(const std::string &strChunkId, uint64_t u64Generation) override;
    /**
     * @brief 带分类的副本删除裁决。
     *
     * 授权的唯一来源是本节点已 apply 且可解析的 `chunkgc/<id>` 墓碑，且请求代际精确等于墓碑
     * 代际。墓碑尚未 apply 返回 `kRetryable`（发送侧保留意图，追平后重试）；墓碑不可解析或
     * 代际冲突返回 `kRejected`；删除落盘失败返回 `kIoError`。
     * @param strDetail [out] 内部诊断分类，不含凭据。
     */
    ReplicaDeleteStatus onDeleteReplicaChunkClassified(const std::string &strChunkId,
                                                       uint64_t u64Generation,
                                                       std::string &strDetail) override;
    /**
     * @brief 接收端的逐代退役。
     *
     * 授权条件是同 digest 的 pending、自身属于目标副本集合、max_gc 不小于 generation；块锁内
     * 复核后再执行清理。任一条件不满足一律 `kRetry` 加有界原因。
     */
    ChunkRetireOutcome onRetireChunkGeneration(const std::string &strChunkId,
                                               uint64_t u64Generation,
                                               const std::string &strTaskDigest,
                                               std::string &strReason) override;
    bool onReadIndex(uint64_t &u64CommitIndex, std::string &strLeaderId) override;
    bool onPropose(const std::string &strCommand, uint64_t &u64Index, std::string &strResult,
                   std::string &strLeaderId) override;
    std::vector<NodeRecord> onMembership(std::string &strLeaderId) override;
    /**
     * @brief 已提交成员配置。
     *
     * voters 与 learners 取已提交的 conf，conf_index 取当前生效的持久化配置索引；无成员视图
     * （Raft 未启动或未播种）时 `m_bAvailable` 为 false。
     */
    MembershipConfView onMembershipConf() const override;
    /**
     * @brief 本节点容量采样，随 Membership 响应上报（自动 Placement P3）。
     *
     * 只报告本节点数据根的文件系统容量；不做集群聚合。生产没有可由 HTTP/RPC 参数改写
     * 该采样的入口。
     */
    MembershipCapacitySample onMembershipCapacity() const override;
    /** @brief 本节点支持的最高命令版本，随 Membership 上报（§5.8.4）。 */
    uint64_t onCommandVersion() const override;
    std::vector<std::string> onQueryPlacement(uint32_t u32PgId) override;
    /**
     * @brief Leader 发起单步成员变更，一次只允许一条未完成配置条目。
     *
     * 管理入口（sp-admin cluster 组）与 cv 全员门控由上层提供，本接口先供引擎与测试使用。
     *
     * @param pReplacement 可选替换式升票守卫（`cluster_promote_replacement`）。
     *        - `nullptr`（缺省）：普通成员变更，行为与既往逐字节一致。
     *        - 非空：把 `{m_strRetired, m_strTarget, m_u64ExpectedConfIndex}` 原样透传为
     *          `RaftNode::proposeMembership` 的第四个参数。**权威原子校验在 Raft 侧同一把
     *          锁内完成**：本函数只在规划期做保守的失效比对（期望配置索引必须严格早于当前
     *          已提交配置索引，退役者不得在目标集内，目标必须是新 voter），命中的失效直接以
     *          `membership_replace_stale` / `membership_replace_invalid` /
     *          `membership_quorum_would_rise` 拒绝，且**不做任何追加**。
     *        - 这里的比对不是可依赖的最终判据：真实的并发/停滞由 Raft 守卫在 append 前裁决，
     *          因此不会因规划期观测导致陈旧条目被追加后又判失效。
     */
    std::optional<uint64_t> changeMembership(
        const std::vector<std::string> &vVoters,
        const std::vector<std::string> &vLearners, std::string &strError,
        const RaftNode::MembershipReplacementGuard *pReplacement = nullptr,
        const uint64_t *pExpectedConfIndex = nullptr,
        const RaftNode::MembershipHandoffMeta *pHandoff = nullptr);
    static std::string membershipHandoffPayloadDigest(
        const MembershipHandoffRequest &request);
    MembershipHandoffResponse onHandoffMembership(
        const MembershipHandoffRequest &request) override;
    /** @brief 修复面：摘要交换只读；领取与回报经 Raft apply 推进任务状态。 */
    bool onExchangeDigest(uint32_t u32PgId, const std::vector<ChunkDigestInfo> &vDigests,
                          std::vector<ChunkDigestInfo> &vMissing) override;
    std::optional<RepairClaimResult> onClaimRepairTask(
        uint32_t u32PgId, const std::string &strChunkId, uint64_t u64Generation,
        const std::string &strSourceNode, const std::string &strRequesterNodeId) override;
    std::optional<RepairProgressResult> onReportRepairProgress(
        const std::string &strTaskId, bool bSuccess, const std::string &strDetail,
        const std::string &strRequesterNodeId) override;

    /** @brief 测试专用：暴露元数据以写入管理员会话（不加业务能力）。 */
    MetaState &metaForTest() { return *m_meta; }

private:
    /**
     * @brief 启动期激活策略（P4 完成阶段 2A/2B1d；**仅测试夹具**可经私有构造选择）。
     *
     * - `kDisabled`：默认，既有启动路径逐字节不变；不读取任何激活证据。
     * - `kRetainedOnlyFixture`：只接受"证明+水位 13 已存在，且激活条目正好是已提交末端"
     *   的重启现场。它刻意拒绝任何快照/安装标记，不支持首次激活。
     * - `kLocalSnapshotFixture`：P4 2B1d；只接受"正的本机快照边界、无安装标记、单例自指
     *   conf、committed==lastApplied==lastIndex==snapshotIndex"的本地快照现场，并要求 inline-v1
     *   或 file-v1 本地见证完整通过后才执行实际 restore；无后缀/重放，因此不装配激活回调。
     *
     * 没有公开构造函数参数、配置项、环境变量或运行期 setter；也不参与命令版本登记。
     */
    enum class ActivationStartupMode {
        kDisabled,
        kRetainedOnlyFixture,
        kLocalSnapshotFixture
    };
    /** @brief 私有构造：仅友元夹具直接 `new` 使用（`std::make_unique` 无法访问私有构造）。 */
    DistributedEngine(const Config &pConfig, EngineComponents components, ActivationStartupMode eMode);
    /**
     * @brief 阶段 2A 启动前置核对（只读，成功时交回应保留的原始成对字节）。
     *
     * 条件：单节点自指配置且 ≤1 端点；成对键均存在、水位为规范 13；B3.3 成对检查与 B3.4
     * 历史证据绑定通过；只读 Raft 库的持久化 conf 明确播种且 voter 仅自己、无 learner；
     * 无快照、无描述符、无安装标记；commit==proof index==lastIndex；lastApplied 为 index
     * 或 index-1；历史前置配置亦为 solo self。
     * @param strProofBytes [out] 证明键原始字节（成功时）。
     * @param strWatermarkBytes [out] 水位键原始字节（成功时）。
     * @param strStage [out] 失败阶段标签（成功时为空）。
     * @return 全部通过返回 true；任何不确定/不支持/异常一律 false。
     */
    bool preflightRetainedActivationStart(std::string &strProofBytes,
                                          std::string &strWatermarkBytes,
                                          std::string &strStage);
    /**
     * @brief 阶段 2A 启动后核对（`m_raft->start()` 之后、RPC/ticker 之前）。
     *
     * 在既有 `m_mtxApply`→`m_mtxRaft` 顺序下串行读取：检查无 halt/失败/安装中、成对原始字节
     * 与前置核对完全一致、同一内部 RaftLog 的历史证据仍绑定、checkpoint 已推进到目标末端。
     * @param strStage [out] 失败阶段标签（成功时为空）。
     */
    bool verifyRetainedActivationAfterStart(const std::string &strProofBytes,
                                            const std::string &strWatermarkBytes,
                                            std::string &strStage);
    /**
     * @brief 阶段 2B1d 启动前置核对（只读；成功时交回原始成对字节与快照坐标）。
     *
     * 条件：单节点自指配置且 ≤1 端点；MetaState 两把原始键均存在且为规范成对形状；
     * 只读 Raft 库有正的 snapshotIndex/Term、无安装标记（读取失败/损坏即拒绝）、
     * persisted conf 明确播种且 voter 仅自己、无 learner，
     * committed==lastApplied==lastIndex==snapshotIndex（无后缀/重放）；
     * 且 `verifyLocalActivationSnapshotWitness` 或 `verifyLocalActivationSnapshotFileWitness`
     * 至少一个完整通过（两种格式各自独立排他）。只读句柄在返回前关闭。
     * 调用方必须保证 MetaState/Raft 目录与本地快照文件为测试独占且在核对/启动期间稳定；
     * 本实现不提供对抗性文件系统或外部写者隔离。
     */
    bool preflightLocalSnapshotActivationStart(std::string &strProofBytes,
                                               std::string &strWatermarkBytes,
                                               uint64_t &u64SnapshotIndex,
                                               uint64_t &u64SnapshotTerm,
                                               std::string &strStage);
    /**
     * @brief 阶段 2B1d 启动后核对（实际 restore 之后、任何 Engine 服务之前）。
     *
     * 先在既有 apply→Raft 锁序下采样原始成对字节与廉价状态，再在**不持外层 RaftNode 锁**时
     * 用同一内部 RaftLog 运行完整的本地见证校验（文件见证可能流式扫描多 MiB），最后重新取锁
     * 复核原始字节、快照坐标、commit/applied 与 halt/failed/pending 状态未变。
     */
    bool verifyLocalSnapshotActivationAfterStart(const std::string &strProofBytes,
                                                 const std::string &strWatermarkBytes,
                                                 uint64_t u64ExpectedSnapshotIndex,
                                                 uint64_t u64ExpectedSnapshotTerm,
                                                 std::string &strStage);
    /**
     * @brief 对给定 RaftLog 运行 inline-v1 或 file-v1 本地见证校验（各自独立排他）。
     *
     * 不取外层 RaftNode 锁；RaftLog 内部自行加锁/流式扫描。仅供 2B1d 前置/后置核对。
     */
    bool verifyLocalSnapshotActivationWitnessOnLog(RaftLog &log,
                                                   const std::string &strProofBytes,
                                                   const std::string &strWatermarkBytes) const;

    // ---- QC Worker presence advisory（每个 DistributedEngine 实例独立的内存注册表） ----
    struct QualityWorkerPresenceEntry {
        int64_t m_i64LastSeenMs = 0;
        bool m_bDeclared = false;
        Json m_jsCapabilities;
    };
    struct QualityWorkerPresenceRegistry {
        std::mutex m_mtx;
        std::map<std::pair<std::string, std::string>, QualityWorkerPresenceEntry> m_map;
        uint64_t m_u64LeaderTerm = 0;
        int64_t m_i64PartialUntilMs = 0;
        /**
         * @brief 测试缝：替换当前单调毫秒时钟来源；生产为空。
         *
         * 只用于确定性验证 300s 窗口的精确边界（恰好 300000ms 保留、300001ms 移除）。
         */
        std::function<int64_t()> m_fnNowMsForTest;
    };
    /**
     * @brief 记录一次本节点作为 Leader 受理的 conversion claim 轮询。
     *
     * 只保留 (project, self-reported worker_id) 的最近一次轮询声明；无能力声明的
     * legacy 轮询保留为 observed 但不兼容。Worker 成功声明后即便停止轮询，记录在
     * 300s 窗口内仍保留。调用方负责确认本节点是 Leader 并传入当前任期。
     */
    void observeQualityWorkerClaim(const std::string &strProjectId,
                                   const std::string &strWorkerId,
                                   const Json &jsCapabilities,
                                   uint64_t u64LeaderTerm);
    /**
     * @brief 构造 GET /v1/quality/capability 的 `worker_presence` 建议字段。
     *
     * `jsRequiredCapabilities` 为空表示没有可用且启用的活动配置（pause/未激活/配置
     * 无效）：此时 observed 可计数，compatible_workers 为 null。Follower 只返回
     * 空计数。过期条目从窗口中移除；容量或字段大小上限导致窗口不完整时，计数为 null。
     */
    Json qualityWorkerPresenceAdvisory(const std::string &strProjectId,
                                       bool bLocalLeader,
                                       uint64_t u64LeaderTerm,
                                       const Json &jsRequiredCapabilities);
    /** @brief 在持有 m_mtx 时清理 300s 窗口外的条目。 */
    void purgeExpiredWorkerPresenceLocked(int64_t i64NowMs);
    QualityWorkerPresenceRegistry m_qualityWorkerPresence;
    // ---- 测试钩子（QC Worker presence；生产不调用） ----
    /** @brief 替换 presence 观察窗口的时钟来源；空函数恢复真实单调时钟。 */
    friend void setWorkerPresenceClockForTest(DistributedEngine &engine,
                                              std::function<int64_t()> fnNowMs);
    /** @brief 直接喂入一次 claim 轮询观察（不经过 HTTP/Raft）。 */
    friend void observeQualityWorkerClaimForTest(DistributedEngine &engine,
                                                 const std::string &strProjectId,
                                                 const std::string &strWorkerId,
                                                 const Json &jsCapabilities,
                                                 uint64_t u64LeaderTerm);
    /** @brief 直接读取 presence 建议字段（不经过 HTTP）。 */
    friend Json qualityWorkerPresenceAdvisoryForTest(DistributedEngine &engine,
                                                     const std::string &strProjectId,
                                                     bool bLocalLeader,
                                                     uint64_t u64LeaderTerm,
                                                     const Json &jsRequiredCapabilities);

    /** @brief 提交一条命令到 Raft；返回是否有结果（无结果按未提交处理）。 */
    std::optional<std::string> commit(const std::string &strCommand);
    // ---- 命令版本与滚动升级 ----
    /**
     * @brief apply 侧 fail-stop：记录致停命令的 op 与日志索引。
     *
     * 同时置 `m_bApplyHalted`、置 `sp_apply_halted` 指标、写 `engine.apply_halted` WARN 日志，
     * 返回结构化失败结果 {"apply_halted":true,"op":"<op>"}。applyCommandChecked 据此抛异常，
     * Raft 层不推进 lastApplied。
     * @param strOp 为空表示命令无法解析。
     */
    std::string haltApply(const std::string &strOp, uint64_t u64Index);
    /**
     * @brief 缓存判定：该命令版本能否被对端接受。
     *
     * cv 为 2 至 4 要求 voter 多数派；cv 不小于 5 首次要求全部 voter 与 learner。
     * cv=8 与 cv39 在各自持久化水位证明"已在完整旧成员集上激活"后，允许未知能力成员
     * 计票（换主/旧 Leader 不可达不再否决）；本节点与显式低版本仍拒绝，其它 cv 不放宽。
     * `bAllowAutoAbortAttestation` 只对 CV44 abort 生效：持久化 plan/水位已证明完整成员集
     * 曾支持 CV44 时，允许未知能力成员按已证明支持计票，使多数派可清除既有 PLANNING；
     * 显式低报告与无持久化计划的调用仍拒绝，其它命令/版本不放宽。
     */
    bool commandVersionAcceptedByPeers(uint64_t u64CommandVersion,
                                       bool bAllowAutoAbortAttestation = false) const;
    friend bool commandVersionAcceptedByPeersForTest(const DistributedEngine &engine,
                                                     uint64_t u64Version);
    friend void setPublishAfterReadHookForTest(DistributedEngine &engine,
                                               std::function<void(const std::string &)> fnHook);
    /** @brief 设置自动 Placement 容量样本测试缝；生产为空。 */
    friend void setPlacementCapacitySampleForTest(
        DistributedEngine &engine,
        std::function<std::optional<MembershipCapacitySample>(const std::string &)> fnSample);
    friend bool captureAutoPlacementOriginForTest(
        DistributedEngine &engine, uint64_t &u64Term, uint64_t &u64LeaderEpoch,
        uint64_t &u64ConfIndex, std::vector<std::string> &vVoters, std::string &strReason);
    friend bool placementAutoTransitionAllowedForTest(DistributedEngine &engine,
                                                       const Json &jsCommand,
                                                       std::string &strReason);
    /** @brief 提交入口：缓存不足时同步刷新一次真实能力，避免新 Leader 把未刷新误报为旧版本。 */
    bool commandVersionAcceptedForSubmission(uint64_t u64CommandVersion,
                                             bool bAllowAutoAbortAttestation = false);
    /**
     * @brief 共享提交预检（P2）：先看休眠选择器的在途成员配置，再走既有版本门控。
     *
     * 顺序固定为"先前置、后版本"：
     * 1. 只有命令版本恰等于文件内 `kPredecessorPrecheckCommandVersion`（一个**休眠选择器**，
     *    不是已支持/已登记的命令版本）且存在 Raft 时，才调用**一次**
     *    `m_raft->lineageAppendContext()` 取同一把 `m_mtxRaft` 内的只读快照；Leader 且
     *    `m_u64ConfPendingIndex != 0` 时立即返回 `kPredecessorConfInFlight`
     *    （`predecessor_conf_in_flight`）。**保守**：pending 是否已确认提交存疑同样按在途。
     *    快照安装中、或只有已生效/已播种成员视图时该索引为 0，不当作在途。
     * 2. 随后**只调用一次**既有 `commandVersionAcceptedForSubmission`（其判定与副作用完全
     *    不变）；返回 false 则 `kVersionGateRejected`，业务码仍是 `cluster_version_too_old`。
     * 3. 两者都未阻断才 `kAccepted`。
     *
     * 本预检不 append、不持 `m_mtxTopologyControl`，也不保证与随后 append 的原子性：它与 apply 的
     * 复核是两道独立防线。
     * @param u64CommandVersion 已由调用方解析出的命令版本（解析失败按基线）。
     * @param szLegacyVersionMessage 版本门控拒绝时要保留的**入口专属**文案（静态存储期）。
     */
    SubmissionPreflight submissionPreflight(uint64_t u64CommandVersion,
                                           const char *szLegacyVersionMessage,
                                           bool bAllowAutoAbortAttestation = false);
    /** @brief 确定性测试：暂停后台维护，保留 Raft、RPC 与状态机以独立驱动提交入口。 */
    friend void stopEngineBackgroundForTest(DistributedEngine &engine);
    /** @brief ticker 周期调用；提交侧在缓存拒绝时补查，不可达或未上报的成员从表中移除。 */
    void refreshPeerCommandVersions();
    // ---- 测试钩子 ----
    /**
     * @brief 直接调 commit（含 cv 注入与门控）。
     *
     * 用于断言 peer 版本过旧时返回 cluster_version_too_old 业务错误而非 nullopt。
     */
    friend std::optional<std::string> commitForTest(DistributedEngine &engine,
                                                    const std::string &strCommand);
    /** @brief 注入某 peer 已上报的命令版本，模拟该节点尚未升级；生产由 Membership 刷新。 */
    friend void setPeerCommandVersionForTest(DistributedEngine &engine,
                                             const std::string &strPeerId, uint64_t u64Version);
    /** @brief 调 Raft 层的 applyCommitted，断言 halt 后它短路返回 false、不再推进 lastApplied。 */
    friend bool raftApplyCommittedForTest(DistributedEngine &engine);
    /** @brief 读取登录失败结果命令的提交次数，用于四类失败路径的一致性判据。 */
    friend uint64_t loginFailureSubmitsForTest(DistributedEngine &engine);
    // 维护与 GC 辅助。
    /**
     * @brief 上传会话是否已到期，即 `expires_at` 早于现在；字段为空视为未到期。
     *
     * 只能在 apply 之外用于 Leader 侧的维护决策：挑出该过期的会话并经 expire_upload 提交为
     * EXPIRED。apply 内读本机时钟会破坏状态机确定性。
     */
    bool sessionExpired(const UploadState &state) const;
    /**
     * @brief 释放一组块的元数据与本地副本。
     *
     * 先经 Raft 提交 delete_chunk，再按副本组向各节点发 DeleteChunk（本地文件状态不走 Raft）。
     * 已被引用的块跳过。
     * @return 实际回收的块数；提交失败或仍被引用者不计。
     */
    int releaseChunks(const std::vector<std::string> &vChunkIds);
    /**
     * @brief 处理待回收墓碑：检查删除返回值、幂等重试；被新写入取代时清墓碑不动文件。
     *
     * 启用 chunk_gc_v2 后不再认领任何墓碑（GC 只消费 pending，未迁移墓碑由回填与保留辅助
     * 函数接管），函数立即返回 0。
     * @return 本轮确认完成的块数，含确认与重试。
     */
    int processPendingChunkGc(int nLimit);
    /**
     * @brief 逐代 pending 任务的跨节点确认与完成。
     *
     * 对任务里的每个目标副本调用 RetireChunkGeneration（本地走同一处理函数），全部确认后才
     * 提交 complete_chunk_gc_pending 的完整值 CAS。任一未确认都保留任务；无 RPC 时保留。
     * @return 本轮完成的代际数。
     */
    int processPendingChunkGcV2(int nLimit);

    // ---- 存量墓碑回填的分页驱动 ----
    /**
     * @brief 按复制墓碑键顺序分页推进回填。
     *
     * - 键为 `chunkgc/` 前缀的键升序，每页最多 `kChunkGcBackfillPageSize` 即 128 条；一轮最多
     *   nMaxPages 页，避免长时间占用维护线程。
     * - 前置条件：本节点是 Leader、启用标记已为 true、提交侧 cv=3 门控放行。对端只支持 cv=2
     *   时一律不提交回填命令：提交只会落成 cluster_version_too_old、什么也不写，显式前置是
     *   为了不把门控拒绝当成回填已跑完。
     * - 游标只在内存：换 Leader 或重启后从头开始。回填按墓碑完整值 CAS 幂等，同值回填不改
     *   `deleted_at_ms` 与副本集合，墓碑只在任务同批写入时被清。
     * - 一次全量扫描结束后用迁移核对结论判定未迁移数量，不凭本地布尔改任何 apply 行为。
     */
    ChunkGcBackfillReport backfillChunkGcPending(int nMaxPages);
    /** @brief 作废本地回填游标；角色变化、重启或快照恢复后从头重扫，可接受且幂等。 */
    void resetChunkGcBackfillCursor();
    // ---- 权威块引用的统一定义（§4.1） ----
    // 「谁在引用某块」只有一份解码与枚举规则，回填审计、点查门控的兜底复核与 GC 兜底共用。
    // 四类来源全部覆盖，按 owner 键去重取并集：一个来源缺失不能抵消另一个仍有效的引用。
    //   1) 独立对象块引用记录 `meta/object/<obj>/chunk/<index>`，不要求对象已 COMMITTED，
    //      覆盖装配中间阶段。
    //   2) 对象记录内嵌块引用，任何现存状态，含尚未 purge 的 DELETED 墓碑。
    //   3) 上传会话仍为 OPEN 或 ASSEMBLING 时的分片；装配块引用由 1) 覆盖。
    //   4) 重叠来源按 owner 键 (chunk_id, owner_kind, owner_id, index) 去重取并集。
    struct AuthoritativeChunkRef {
        std::string m_strChunkId;
        std::string m_strOwnerKind;  // kChunkRefOwnerObject / kChunkRefOwnerSession
        std::string m_strObjectId;   // owner_kind == 'o'
        std::string m_strProjectId;  // owner_kind == 's'
        std::string m_strUploadId;   // owner_kind == 's'
        uint32_t m_u32Index = 0;
        // 规范的 owner 键（= 该引用应存在的反向索引键），去重与比对都用它。
        std::string indexKey() const;
    };
    /**
     * @brief 权威引用的统一枚举，供 GC 兜底与删除判定使用。
     * @return false 表示读取或解码失败：调用方绝不能把它当成没有引用，必须保留块、暂停删除，
     *         否则会删掉仍被引用的数据。
     */
    bool collectAuthoritativeChunkRefs(std::set<std::string> &setReferenced,
                                       std::string &strReason);
    // 只复用同一权威键、相同完整原始值的纯解码结果；每轮仍重新读取权威记录。
    // 缓存不是索引完成证明，不缓存扫描失败、解码失败或不存在的键。
    struct ChunkRefDecodeCacheEntry {
        std::string m_strRawValue;
        std::vector<std::string> m_vChunkIds;
        size_t m_nBytes = 0;
    };
    std::mutex m_mtxChunkRefDecodeCache;
    std::map<std::string, ChunkRefDecodeCacheEntry> m_mapChunkRefDecodeCache;
    size_t m_nChunkRefDecodeCacheBytes = 0;
    bool decodeAuthoritativeChunkIdsCached(const MetaState::RawEntry &entry,
                                           bool bObjectFamily,
                                           std::vector<std::string> &vChunkIds,
                                           std::string &strReason);
    /**
     * @brief 解码一条 meta CF `object/` 键族记录（独立块引用记录或对象记录），得到权威引用。
     * @return false 表示记录声明属于该族但无法解码：调用方保留块、阻止回填完成并报告原因。
     */
    bool decodeObjectFamilyChunkRefs(const std::string &strKey, const std::string &strValue,
                                     std::vector<AuthoritativeChunkRef> &vOut,
                                     std::string &strReason) const;
    /** @brief 解码一条 `upload-session/` 记录为会话分片引用；终态会话不再持有引用。 */
    bool decodeSessionChunkRefs(const std::string &strJson,
                                std::vector<AuthoritativeChunkRef> &vOut,
                                std::string &strReason) const;

    /**
     * @brief 审计与回填的阶段（§4.1）。
     *
     * 每个阶段有独立的键族与游标域；只有全部阶段在同一回填代次内扫完，且没有读不到或解不开
     * 的记录时，才提交带预期代次的完成标记。
     */
    enum class ChunkRefAuditPhase : uint32_t {
        kStandaloneRefs = 0,  // meta CF object/ 下 object/<obj>/chunk/<idx> 独立引用记录
        kObjectRecords = 1,   // meta CF object/ 下的对象记录（内嵌引用，含未 purge 墓碑）
        kSessionParts = 2,    // meta CF upload-session/ 下的会话分片
        kIndexReconcile = 3,  // chunkrefs CF chunkref/（多余索引诊断 + 坏键阻止完成）
        kDone = 4,
    };
    /**
     * @brief 本地审计游标（§4.1），只存内存。
     *
     * 它不是复制完成证据：角色变化、重启、安装快照或回填代次变化都会整条作废重扫，见
     * auditChunkRefs 的复核。
     */
    struct ChunkRefAuditCursor {
        bool m_bValid = false;
        uint32_t m_u32Phase = 0;
        std::string m_strResumeKey;     // 含端起点（空 = 前缀头）
        uint32_t m_u32OwnerOffset = 0;  // resumeKey 内部已处理的 owner 数
        uint64_t m_u64BackfillGeneration = 0;
        uint64_t m_u64LeaderTerm = 0;
        uint64_t m_u64RestoreEpoch = 0;
        // 本轮扫描是否遇到过"读不到/解不开"：遇到即拒绝置完成标记（保留块）。
        bool m_bSweepBlocked = false;
    };
    /** @brief 作废本地游标：角色变化、重启、代次变化或安装快照后调用。 */
    void resetChunkRefAuditCursor();
    /**
     * @brief 推进单阶段单页。
     * @param pbPhaseDone      [out] 该阶段已扫完。
     * @param pbCursorAdvanced [out] false 表示修复命令提交失败，保留原游标，下一轮重试同一页。
     * @return 本页补写的条数。
     */
    int runChunkRefAuditPage(size_t nKeyBudget, size_t nOwnerBudget, size_t nRepairBudget,
                             uint64_t u64Generation, bool *pbPhaseDone, bool *pbCursorAdvanced);
    /**
     * @brief 全部阶段扫完后的完成证明（§4.1）。
     *
     * 提交带预期代次的 v2 完成标记；v1 兼容字段也在同一份「真正扫完」的证据下置位，旧命令与
     * 旧报表读它，点查门控不再信任它。
     */
    bool commitChunkRefBackfillComplete(uint64_t u64Generation);
    /** @brief 版本记录 Manifest 引用的全部 Blob ID，用于回收对象数据；无引用返回空。 */
    std::vector<std::string> manifestBlobIds(const std::string &strVersionJson) const;

    // ---- Blob 回收（§4.1 与 §4.2） ----
    /**
     * @brief safe_blob_gc 启用标记的 apply（cv=3）。
     *
     * 只写 meta CF 的 feature/safe_blob_gc，不读时钟、不读本机配置；命令 apply 成功即一致的
     * 复制边界。
     */
    std::string applyEnableSafeBlobGc(const Json &jsCmd);
    /**
     * @brief conversion_cancel_resolution 启用标记的 apply（cv=3，§3.1 第 4 条）。
     *
     * 只写 meta CF 的 feature/conversion_cancel_resolution，不读时钟、不读本机配置、不改任务
     * 记录；命令 apply 成功即一致的复制边界。
     */
    std::string applyEnableConversionCancelResolution(const Json &jsCmd);
    /**
     * @brief delete_object_if_unreferenced 与 purge_object_if_unreferenced 的 apply（cv=3）。
     *
     * 在同一 apply 边界内复核来源版本仍为 DELETED、来源版本确实引用该 Blob，并按当前主记录
     * 扫描确认它不再被其它版本引用，之后才写对象墓碑（bPurge=false）或移除对象记录与其反向
     * 索引键（bPurge=true）。
     *
     * @return 结构化结果，`response.result` 取 `deleted`、`already_deleted`、
     *         `still_referenced` 或 `source_changed`；扫描、解析或落盘失败返回 ok=false，
     *         调用方绝不能当成无引用。
     */
    std::string applyBlobGcCommand(const Json &jsCmd, bool bPurge);
    /** @brief Blob 引用判定的扫描结果。 */
    struct BlobRefVerdict {
        bool m_bReferenced = false;           // 仍有其它版本记录引用它（不得回收）
        bool m_bProtectedByTombstone = false;  // 引用**全部**来自其它未 PURGED 的墓碑版本
        bool m_bScanFailed = false;            // 枚举/解析失败：判不出，按"可能仍被引用"处理
    };
    struct BlobReference {
        std::string m_strPackageId;
        uint64_t m_u64Version = 0;
        bool m_bTombstone = false;
    };
    /**
     * @brief 重建版本清单引用的反向索引，进程内缓存。
     *
     * 任何版本写入命令都会先失效，下一条 GC apply 重新从权威 `package/version` 键空间构建。
     * 它只减少同一维护轮连续 GC 命令的重复全量扫描，不参与状态机判决；构建失败仍 fail-closed。
     */
    bool rebuildBlobProtectionIndex();
    /**
     * @brief 按当前主记录扫描该 Blob 是否仍被其它版本引用。
     *
     * 覆盖 DRAFT、PUBLISHED 等非墓碑状态与其它未进入 PURGED 的墓碑版本，不依赖可能尚未回填
     * 完成的二级索引。来源版本自身不计入。
     * @return false 或 `m_bScanFailed` 为真表示结果不可信，调用方必须保守处理。
     */
    bool scanBlobProtection(const std::string &strBlobId, const std::string &strSourcePackageId,
                            uint64_t u64SourceVersion, BlobRefVerdict &verdict);
    /**
     * @brief Manifest 引用的 Blob 复核（§4.2）：每个条目必须存在、属本项目且状态 COMMITTED。
     * @return 通过返回空串，否则返回拒绝原因（不含业务值），调用方映射 422 invalid_manifest。
     */
    std::string validateManifestBlobs(const std::string &strProjectId, const Json &jsManifest);
    /** @brief 包记录的项目归属，apply 内使用；包记录缺失或形状不符返回空串。 */
    std::string packageProjectId(const std::string &strPackageId);
    /**
     * @brief 测试缝（§4.3）：purgeDeletedVersions 在取得候选集合之后、提交删除之前回调一次。
     *
     * 用于确定性复现「候选快照与 apply 之间插入新引用」的交错。生产为空。
     */
    std::function<void()> m_fnPurgeAfterCandidatesForTest;
    std::map<std::string, std::vector<BlobReference>> m_mapBlobProtectionIndex;
    bool m_bBlobProtectionIndexValid = false;
    friend void setPurgeAfterCandidatesHookForTest(DistributedEngine &engine,
                                                   std::function<void()> fnHook);
    /**
     * @brief 条件命令是否成功。
     *
     * `std::nullopt` 表示未提交；结果为带 `ok` 字段的 JSON 时按该字段判定；其它返回普通 JSON
     * 的命令视为成功。
     */
    static bool commitSucceeded(const std::optional<std::string> &optResult);
    /**
     * @brief 成功提交后按信封标记计"Leader 归属"指标（定义见 engine_rpc_backend.cpp）。
     *
     * 只由真正完成 propose 的两个入口调用：engine_adminqueue.cpp 的本地 commit（传已解析的
     * jsTopologyCommand）与 engine_rpc_backend.cpp 的 onPropose（传已解析的 jsForward）。
     * 命令对象由调用方给出，本函数不再重复解析命令正文。Follower 把命令转发给 Leader 后的
     * 返回分支不调用、apply/replay 也不调用，因此指标不会记到转发方或重放方。
     *
     * @param jsCommand 调用方已解析的命令对象。
     * @param strResult 本次提交返回的结果信封文本（只认严格 JSON 且 ok==true）。
     */
    static void countLeaderOwnedQualityMetric(const Json &jsCommand,
                                              const std::string &strResult);
    /**
     * @brief 需要最新结果的读的线性一致屏障（§6.1 ReadIndex）。
     *
     * Leader 确认多数派，Follower 等待本地状态机追平 Leader 的已提交索引。失败表示不能保证
     * 新鲜度。
     */
    bool ensureFreshRead();
    // 应用 Raft 已提交命令（确定性）。
    // 单元测试专用钩子：绕过 Raft 把同一条命令直接投喂给状态机，用于「同一日志在两个实例上
    // 重放后比对状态」的确定性回归。
    friend std::string applyCommandForTest(DistributedEngine &engine,
                                           const std::string &strCommand);
    // 单元测试专用钩子：绕过 Raft 以指定的 Raft 索引投喂命令，用于验证同一日志索引重放的
    // 幂等性（重放不得再分配新代际）。
    friend std::string applyCommandForTest(DistributedEngine &engine,
                                           const std::string &strCommand, uint64_t u64Index);
    // 单元测试专用钩子：直接调用质检报告核验（只读元数据与 Blob），用于验证接收规则，
    // 不必构造完整转换任务链路。
    //
    // strReportedConverter 是本次完成回报携带的转换器版本：第三腿核对照常执行，schema=2
    // 缺该值即拒收，因此钩子必须能传入它，测试才能覆盖“回报缺版本”这一路径。
    friend Json verifyWorkflowQcForTest(DistributedEngine &engine, const Json &jsTask,
                                        const std::string &strResultPackage,
                                        uint64_t u64ResultVersion,
                                        const std::string &strReportedConverter);
    // 单元测试专用钩子：直接读工作区记录（只读、不触发懒推进），用于验证工作区
    // 状态的条件更新（§4.4）确实没有把 READY 写回 RUNNING。
    friend std::string annotationWorkspaceForTest(DistributedEngine &engine,
                                                 const std::string &strProjectId,
                                                 const std::string &strPackageId);
    // 单元测试专用钩子：直接读块记录（只读），用于验证代际由状态机分配、且块记录
    // 被回收后同内容再上传不会复用已用过的代际。
    friend std::optional<ChunkRecord> chunkRecordForTest(DistributedEngine &engine,
                                                         const std::string &strChunkId);
    // 单元测试专用钩子：直接读块回收墓碑（只读），用于验证"文件标记更新时清墓碑、
    // 不动文件"（store-design §11 的落盘窗口）。
    friend std::optional<std::string> chunkGcForTest(DistributedEngine &engine,
                                                     const std::string &strChunkId);
    // 测试钩子：直接调私有的 persistUploadState（字段级合并），用于
    // 验证"整份覆盖可把 EXPIRED 改回 COMPLETE"的旧缺陷已消除：即便调用方传入一个
    // state=COMPLETE 的会话对象，合并命令也只更新允许的字段，状态一字不改。
    friend bool persistUploadStateForTest(DistributedEngine &engine,
                                          const UploadState &state);
    // 测试钩子：直接读会话记录（只读），验证状态流转 / EXPIRED 不被改回。
    friend UploadState uploadStateForTest(DistributedEngine &engine,
                                          const std::string &strProjectId,
                                          const std::string &strUploadId);
    // 测试钩子：设置"begin_assemble 之后、装配之前"的测试缝（生产为空），
    // 用于确定性复现"装配耗时超过 GC 宽限"以及"两次并发 complete"的交错。
    friend void setCompleteUploadBeforeAssembleHookForTest(DistributedEngine &engine,
                                                           std::function<void()> fnHook);
    // 单元测试专用钩子：读 Raft 的已应用索引与本地领导身份，用于验证
    // "apply 幂等则 lastApplied 前进、卡死则不前进"，以及维护门控的非 Leader 早退。
    friend uint64_t raftAppliedIndexForTest(DistributedEngine &engine);
    friend uint64_t raftCommitIndexForTest(DistributedEngine &engine);
    friend bool raftIsLeaderForTest(DistributedEngine &engine);
    // 单元测试专用钩子：只读取一次 Raft 的成员配置快照（pending 判据的唯一公开来源），
    // 用于验证提交侧预检"在途先于版本"的判定；不 append、不改任何字段。
    friend RaftNode::LineageAppendContext lineageAppendContextForTest(const DistributedEngine &engine);
    // 单元测试专用钩子：线性一致读屏障是否可用（ReadIndex）。apply 卡死时读
    // 也必须失败，用于验证修复后读路径恢复可用。
    friend bool readIndexForTest(DistributedEngine &engine);
    // 单元测试专用钩子：读对象记录状态（只读），验证维护门控未在非 Leader 时
    // 回收对象。返回状态字符串（不存在返回空）。
    friend std::string objectStateForTest(DistributedEngine &engine,
                                          const std::string &strObjectId);
    // 单元测试专用钩子：读包版本记录的 state 字段（只读），判别维护门控生效时
    // DELETED 墓碑未被推进为 PURGED。
    friend std::string packageVersionStateForTest(DistributedEngine &engine,
                                                  const std::string &strPackageId,
                                                  uint64_t u64Version);
    // 单元测试专用钩子：直接读本地副本的侧车代际标记（只读），用于验证"过期预约
    // 写入被拒、标记不被回退"（store-design §11 的写入预约复核）。
    friend std::optional<uint64_t> readChunkTagForTest(DistributedEngine &engine,
                                                       const std::string &strChunkId);
    // 单元测试专用钩子：直接调私有的写入预约复核，以确定性单线程调用覆盖
    // "水位已推进则重新分配"分支（store-design §11）。
    friend std::optional<uint64_t> revalidateChunkGenerationForTest(
        DistributedEngine &engine, const std::string &strChunkId, uint64_t u64Generation);
    // 单元测试专用钩子：直接走私有的"整块读取已提交 Blob"路径，验证读取前的大小上限
    // 在读正文之前就生效。
    friend bool readBlobFromMetadataForTest(DistributedEngine &engine,
                                            const std::string &strProjectId,
                                            const std::string &strBlobId, uint64_t u64MaxBytes,
                                            bool *pbTooLarge, std::string &strData);
    // 测试钩子：以“不隔离/不覆盖本地副本”的只读观察模式读取整份 Blob，
    // 验证主动学习检查不会产生本地持久化副作用。
    friend bool readBlobFromMetadataNoLocalPersistenceForTest(
        DistributedEngine &engine, const std::string &strProjectId,
        const std::string &strBlobId, bool *pbTooLarge, std::string &strData);
    // 单元测试专用钩子：直接以显式路径调 currentPublishedAnnotationDigest，验证摘要
    // 只由命令携带的路径与状态机内容决定（不读本机配置），并覆盖 basename 兜底判定。
    friend std::string annotationDigestForTest(DistributedEngine &engine,
                                               const std::string &strProjectId,
                                               const std::string &strPackageId,
                                               uint64_t u64EpisodeIndex,
                                               const std::string &strAnnotationPath,
                                               const std::string &strLegacyPath);
    // 测试钩子：直接驱动共用单块写入（含预约冲突重试），验证并发 alloc 交错时
    // 不再误报"未达多数派"，而是重试成功或用尽后返回可区分的冲突结果。
    friend int writeChunkWithReservationForTest(DistributedEngine &engine,
                                                const std::string &strChunkId,
                                                const std::string &strData,
                                                uint64_t u64Reservation);
    // 测试钩子：以指定副本集驱动共用单块写入，验证「接入节点不在 PG 副本集时不落本地
    // committed 块」。返回 ChunkWriteOutcome 整数值。
    friend int writeChunkWithReplicasForTest(DistributedEngine &engine,
                                             const std::string &strChunkId,
                                             const std::string &strData,
                                             const std::vector<std::string> &vReplicas);
    // 测试钩子：直接读某块"已被实际回收的最大代际"（max_gc），用于验证
    // 它只在 delete_chunk/delete_chunks 的 apply 内推进、随快照迁移、旧键缺省为 0。
    friend uint64_t chunkMaxGcForTest(DistributedEngine &engine,
                                      const std::string &strChunkId);
    // 测试钩子：直接驱动旧的墓碑驱动 GC 循环，不经维护线程，用于断言启用新协议后它不再
    // 认领任何墓碑（GC 只消费 pending）。
    friend int retryPendingChunkGcForTest(DistributedEngine &engine, int nLimit);
    // 测试钩子：直接驱动 pending 驱动的完成循环，用于确定性验证「收齐确认才完成、未确认副本
    // 保留、无 RPC 保留」。
    friend int retirePendingChunkGcForTest(DistributedEngine &engine, int nLimit);
    // 测试钩子：直接驱动回填驱动并返回报告，用于确定性验证「多页加换 Leader 续做加全量扫描后
    // 未迁移为 0」，以及「对端只支持 cv=2 时拒绝且不落半状态」。
    friend ChunkGcBackfillReport backfillChunkGcPendingForTest(DistributedEngine &engine,
                                                               int nMaxPages);
    // 测试钩子：读/重置本地回填游标（游标只在内存，换 Leader/重启即从头）。
    friend std::string chunkGcBackfillCursorForTest(DistributedEngine &engine);
    friend void resetChunkGcBackfillCursorForTest(DistributedEngine &engine);
    // 测试钩子：迁移核对结论（只读）。
    friend MetaState::ChunkGcMigrationCounts chunkGcMigrationCountsForTest(
        DistributedEngine &engine);
    // 测试钩子（交错点①/②）：回填"读出一页之后、提交之前"回调一次（生产为空）。
    // 用于确定性复现"回填预读后新 put 先保留旧任务，回填 CAS 跳过仍不丢任务"。
    friend void setChunkGcBackfillAfterPageReadHookForTest(DistributedEngine &engine,
                                                            std::function<void()> fnHook);
    // 测试钩子（交错点⑤/⑥/⑦）：完成命令"收齐确认之后、提交之前"回调一次（生产为空）。
    // 返回 false 表示"本轮不提交完成"——确定性复现"收齐确认后崩溃/换 Leader，完成命令
    // 没有进日志"：任务保留，下一轮（或新 Leader）必须重新确认全部副本再完成。
    friend void setChunkGcBeforeCompleteCommitHookForTest(DistributedEngine &engine,
                                                          std::function<bool()> fnHook);
    // 测试钩子：设置"复核后、提交前"的测试缝（生产不设置即为空）。
    friend void setChunkWriteBeforeCommitHookForTest(DistributedEngine &engine,
                                                     std::function<void()> fnHook);
    // 测试钩子：直接驱动一页 scrub（不经后台线程），返回已校验块数，
    // 用于确定性验证"坏块被隔离、热缓存强制重验、分页游标推进"。
    friend size_t scrubLocalChunksForTest(DistributedEngine &engine, size_t nMax);
    // 测试钩子：重置 scrub 游标（从头扫描）/读当前游标。
    friend void resetScrubCursorForTest(DistributedEngine &engine);
    friend std::string scrubCursorForTest(DistributedEngine &engine);
    // 测试钩子：暴露本地 ChunkStore（只读/测试用途），用于验证目录同步失败不报 durable。
    friend ChunkStore *chunkStoreForTest(DistributedEngine &engine);
    // 测试钩子：注入副本写回调，验证容量拒绝/不可达的分类。
    friend void setReplicaWriteCallbackForTest(
        DistributedEngine &engine,
        std::function<ReplicaWriteStatus(const std::string &, const std::string &, uint64_t,
                                         const char *, uint64_t)> fn);
    // 测试钩子：直接调私有的复制函数，注入可控的写回调，验证副本
    // 容量拒绝被分类、非 PG 接入不计入本地 durable。
    friend ReplicaCopyResult replicateChunkForTest(
        DistributedEngine &engine, const std::string &strChunkId, uint64_t u64Generation,
        const std::string &strData, const std::vector<std::string> &vReplicas);
    // 测试钩子：注入 ChunkStore 目录同步失败，验证 trash/隔离目录
    // fsync 失败不得报告 durable 删除。
    friend void setChunkStoreDirSyncFailureForTest(DistributedEngine &engine, bool bFail);
    // 测试钩子：直接读 package/<id>/meta 原始值，用于验证"用项目 ID 当
    // package_id 创建版本被拒、项目记录一字未改"。
    friend std::optional<std::string> packageMetaRawForTest(DistributedEngine &engine,
                                                            const std::string &strPackageId);
    // 测试钩子：直接读 annotation episode 原始值，用于验证 review_seq 不回退。
    friend std::optional<std::string> annotationEpisodeRawForTest(
        DistributedEngine &engine, const std::string &strProjectId,
        const std::string &strPackageId, uint64_t u64EpisodeIndex);
    // 测试钩子：直接读转换任务原始 JSON，用于验证心跳/取消的字段级合并。
    friend std::optional<std::string> conversionRawForTest(DistributedEngine &engine,
                                                           const std::string &strTaskId);
    // 测试钩子：直接暴露状态机，用于断言索引键布局、扫描条目计数
    // （purge 复杂度回归）与自愈/回退（手工删索引键）。只读/测试用途，生产不调用。
    friend void refreshStorageMetricsForTest(DistributedEngine &engine);
    friend MetaState *metaStateForTest(DistributedEngine &engine);
    // ---- 测试钩子（管理命令层与队列） ----
    friend bool drainAdminQueueForTest(DistributedEngine &engine);
    // 单轮消费（不退避、不重试、不等到队列清空）：故障注入用例要断言"这一轮到底发生了什么"。
    friend void drainAdminQueueOnceForTest(DistributedEngine &engine);
    friend bool adminQueuePendingForTest(DistributedEngine &engine);
    friend bool putAdminQueueEntryForTest(DistributedEngine &engine, uint64_t u64Seq,
                                          const std::string &strPayload);
    friend std::optional<std::string> adminOpForTest(DistributedEngine &engine,
                                                     const std::string &strAdminOpId);
    friend std::optional<std::string> tokenForTest(DistributedEngine &engine,
                                                   const std::string &strDigest);
    friend int64_t tokenRevokeWaterForTest(DistributedEngine &engine,
                                           const std::string &strProjectId);
    friend int64_t userSessionRevokeWaterForTest(DistributedEngine &engine,
                                                 const std::string &strUserId);
    // 测试缝：暂停 ticker 的队列消费，供确定性驱动（生产不调用）。
    friend void setAdminQueueDrainPausedForTest(DistributedEngine &engine, bool bPaused);
    // 测试缝：强制置"快照安装 pending"，验证 pending 期间暂停消费。
    friend void setRaftSnapshotInstallPendingForTest(DistributedEngine &engine, bool bPending);
    // ---- 测试钩子（队列诊断与 blocked）----
    // 直接读已落盘诊断/归档与内存 blocked 快照，并注入"诊断落盘失败""同步删除失败"。
    friend std::optional<std::string> adminQueueStatusForTest(DistributedEngine &engine,
                                                              uint64_t u64Seq);
    friend std::optional<std::string> adminQueueArchiveForTest(DistributedEngine &engine,
                                                               uint64_t u64Seq);
    friend void adminQueuePutArchiveForTest(DistributedEngine &engine, uint64_t u64Seq,
                                            const std::string &strPayload);
    friend uint64_t adminQueueBlockedSeqForTest(DistributedEngine &engine);
    friend std::optional<std::string> adminQueueBlockedDetailForTest(DistributedEngine &engine);
    friend bool removeAdminQueueEntryAndStatusForTest(DistributedEngine &engine, uint64_t u64Seq);
    friend void failNextAdminQueueStatusPutForTest(DistributedEngine &engine);
    friend void failNextAdminQueueRemoveForTest(DistributedEngine &engine);
    // ---- 测试钩子（管理记录保留期回收）----
    // 注入"当前快照 lastIncludedIndex"：只替换边界来源，判据本身（apply_index +
    // 余量 <= 边界）与被测实现完全一致，因此可以精确构造"越过/未越过"两侧。
    friend int reclaimAdminOpRecordsAtBoundaryForTest(DistributedEngine &engine,
                                                      uint64_t u64BoundaryIndex, int nLimit);
    // 注入"截断时刻"：同理只替换时钟来源（保留期配置仍真实生效）。
    friend int pruneAdminAuditRecordsAtCutoffForTest(DistributedEngine &engine, int64_t i64CutoffMs,
                                                     int nLimit);
    // 测试钩子：暴露审计任务（Leader 门控在方法内），用于验证「缺失补写、多余只告警不删」
    // 与回填完成。
    friend int auditChunkRefsForTest(DistributedEngine &engine, int nLimit);
    // 测试钩子（§4.1）：把单页字节预算压到极小，验证大对象/大会话内部的分段推进。
    friend void setChunkRefPageByteBudgetForTest(DistributedEngine &engine, uint64_t u64Bytes);
    // 测试钩子：下调本节点自报的命令版本，只允许下调，越界即 fail-closed。
    friend void setCommandVersionReportForTest(DistributedEngine &engine, uint64_t u64Version);
    // 测试钩子：手工删除某块某对象的索引键，构造"主记录在、索引缺"的不一致。
    friend void deleteChunkRefIndexForTest(DistributedEngine &engine,
                                           const std::string &strChunkId,
                                           const std::string &strObjectId, uint32_t u32Index);
    /**
     * @brief 应用 Raft 已提交命令（确定性）。
     *
     * `u64Index` 是命令的 Raft 日志索引，供状态机对重放做幂等判定（代际分配与 put_chunk 按
     * 索引去重）。负责命令版本水位（§5.8.5）：通过版本判定的命令在施加前 begin、按结果
     * finalize，使水位随命令同批推进。
     */
    std::string applyCommand(uint64_t u64Index, const std::string &strCommand);
    std::string applyCommand(uint64_t u64Index, const std::string &strCommand,
                             uint64_t u64EntryTerm);
    /**
     * @brief 命令分派主体（§5.8.5 从 applyCommand 拆出）：只做 op 分派与状态机施加，不管水位。
     *
     * `strOp` 与 `js` 由 applyCommand 解析后传入，复用同一份解析结果，不重复解析。
     */
    std::string applyCommandBody(uint64_t u64Index, uint64_t u64EntryTerm,
                                 const std::string &strOp, const Json &js,
                                 bool *pbFeedbackLegacyNarrow = nullptr);
    /**
     * @brief apply 包装：把状态机落盘失败转成异常抛出。
     *
     * 判定依据是结构化字段 `storage_failure`（由 applyStorageFailureResult 产生），不对结果
     * 字符串做子串匹配：业务条件（记录不存在、幂等删除、状态不符等）一律走成功形状，绝不触发
     * 异常。Raft 层据此停在本条之前、不推进 lastApplied，避免「应用索引已前进但状态未落盘」
     * 导致重启后状态丢失。
     */
    std::string applyCommandChecked(uint64_t u64Index, const std::string &strCommand);
    /**
     * @brief 带日志条目任期的同一 checked 包装。
     *
     * 与无任期重载共用同一份结构化失败判定，仅把 Raft 条目任期透传给 `applyCommand`：
     * CV48 心跳 apply 必须用日志项任期校验冻结的 `leader_term`，不能换成当前节点任期，
     * 也不能因为要走 checked 判定而丢失任期（否则心跳永远核不上而停用）。
     */
    std::string applyCommandChecked(uint64_t u64Index, const std::string &strCommand,
                                    uint64_t u64EntryTerm);
    /**
     * @brief P4 测试专用：对**已提交**的 cv13 激活条目执行严格 apply（无生产调用点）。
     *
     * 只由 `lineage_evidence_fixture::CommittedActivationApplyHarness` 在 `Raft::start` 之前
     * 驱动。非激活形状（含 noop/旧命令/解析失败）原样委托 `applyCommandChecked`，语义不变。
     *
     * 激活形状的判据与结果：
     * - 命令必须是精确 Stage A 字节：严格解码成功，且规范再编码与原始命令逐字节相同；合法但
     *   非规范的激活命令确定性停用、不接受证明。
     * - `pEvidence` 必须非空且可信：条目索引等于 `u64Index`、条目/上下文任期一致且非 0、原始
     *   载荷与命令逐字节相同、前置配置明确播种且 `committed_index == conf_index < entry`。
     * - 角色与 `conf_index` 的一致性由既有 B1.3 成对写入方
     *   `MetaState::persistFirstActivationForTest` 权威裁决（此处不重复语义）。
     * - `kStored`/`kReplayed` 正常成功且不额外重写；`kConflict`/`kInvalid`、缺失或不可信证据、
     *   已停用、状态机缺失一律先 `haltApply(kActivationOp, u64Index)` 再抛异常（Raft 只凭异常
     *   阻止检查点）。成对落盘失败抛可重试异常但**不停用**。
     * - 不单独写命令版本水位，也不使用 `ApplyVersionScope`：版本推进只随 B1.3 成对写入发生。
     */
    std::string applyCommittedActivationChecked(
        uint64_t u64Index, const std::string &strCommand,
        const RaftLog::HistoricalApplyEvidence *pEvidence);
    /** @brief P4 测试专用夹具：仅在 `Raft::start` 之前驱动上面的激活 apply。 */
    friend class lineage_evidence_fixture::CommittedActivationApplyHarness;
    /**
     * @brief 对象提交的前置校验，在 apply 内确定性执行。
     *
     * 每个引用块必须已登记为 COMMITTED，长度与摘要一致，块数与总长度自洽，副本集合非空。
     * 失败则对象不提交。
     */
    bool validateObjectCommit(const ObjectRecord &record, std::string &strError);
    /**
     * @brief 条件业务命令的 apply 实现：校验与多键更新在同一 WriteBatch 内原子完成。
     * @return {"ok","code","message","response"}。
     * @note 必须确定性：禁止读时钟与随机数，时间戳由 Leader 在命令里带入。
     */
    std::string applyAllocVersion(const Json &jsCmd);
    std::string applyPublishVersion(const Json &jsCmd);
    /**
     * @brief cv=3：带标注工作区 raw 冻结检查的发布。
     *
     * 两条 op 共用本实现，只由 `bCheckWorkspaceFreeze` 选择是否启用检查：幂等重放、当前摘要、
     * 发布头与原子写入必须完全一致，另写一份会让冻结只在其中一条路径生效。
     */
    std::string applyPublishVersionChecked(const Json &jsCmd, bool bCheckWorkspaceFreeze);
    std::string applyPublishVersionV2(const Json &jsCmd);
    // cv=3：字段级版本墓碑（只置 DELETED/deleted_at，不接收版本正文）。
    std::string applyDeletePackageVersion(const Json &jsCmd);
    std::string applyClaimConversion(const Json &jsCmd);
    std::string applyTransitionConversion(const Json &jsCmd);
    /**
     * @brief 创建类命令的幂等判定与写入，在 apply 内完成。
     *
     * 命令携带幂等键与响应，apply 先查幂等记录：已存在则返回缓存、不重复创建；否则业务状态
     * 与幂等记录同 WriteBatch 落盘。
     */
    std::string applyPutPackageMeta(const Json &jsCmd);
    std::string applyPutConversion(const Json &jsCmd);
    std::string applyPutUpload(const Json &jsCmd);
    std::string applyPutUploadPart(const Json &jsCmd);
    // 装配状态机 apply：begin_assemble（OPEN→ASSEMBLING）、
    // complete_upload（ASSEMBLING→COMPLETE）与会话字段级合并（merge_upload_session）。
    std::string applyBeginAssemble(const Json &jsCmd);
    std::string applyCompleteUpload(const Json &jsCmd);
    std::string applyDeleteUpload(const Json &jsCmd);
    std::string applyMergeUploadSession(const Json &jsCmd);
    // ---- cv=3 装配所有权（§6.1–§6.3）：状态机内唯一能推进 epoch / 租约 / 完成态的路径 ----
    // 全部只读状态机自身的键（会话、对象、装配块引用、功能标记），时间与时长一律取自命令。
    std::string applyEnableResumableUploadAssembly(const Json &jsCmd);
    std::string applyClaimUploadAssembly(const Json &jsCmd);
    std::string applyRenewUploadAssembly(const Json &jsCmd);
    std::string applyCompleteUploadV3(const Json &jsCmd);
    std::string applyMigrateUploadAssembly(const Json &jsCmd);
    // 带装配身份的块 / 对象提交。bAssembly 选择是否执行装配身份复核：两条 op
    // （put_chunk / put_chunk_v3、put_object / put_object_v3）共用同一份实现，避免
    // "带代次的路径少校验一项"的半套状态。
    std::string applyPutChunkChecked(const Json &jsCmd, bool bAssembly);
    std::string applyPutObjectChecked(const Json &jsCmd, bool bAssembly);
    // put_chunk_v3 / put_object_v3 的装配身份复核：从命令取 project_id / upload_id /
    // assembly_epoch / now_ms，读会话并复核。返回空串表示通过，否则为拒绝码。
    std::string resolveAssemblyWrite(const Json &jsCmd, UploadState &stateOut,
                                     std::string &strMessage) const;
    // 把装配身份复核的拒绝码映射为 HTTP 结果（Leader 侧与 apply 侧共用同一张表）。
    EngineResult assemblyRejectionResult(const std::string &strCode,
                                         const std::string &strMessage) const;
    // 反向索引门控与补偿写（cv=2）：
    //   set_chunkref_index_enabled —— 写功能标记（确定性）。
    //   repair_chunk_refs —— 幂等补写缺失的索引键（只补不删）。
    std::string applySetChunkRefIndexEnabled(const Json &jsCmd);
    std::string applyRepairChunkRefs(const Json &jsCmd);
    // cv=3：schema v2 启用 / 代次补偿写 / 代次完成标记。三者都只读状态机
    // 自身的键（标记、对象记录、会话记录），不读时钟/配置，因此 apply 确定。
    std::string applyEnableChunkRefIndexV2(const Json &jsCmd);
    std::string applyRepairChunkRefsV2(const Json &jsCmd);
    std::string applyCompleteChunkRefBackfillV2(const Json &jsCmd);
    /**
     * @brief cv=3：跨节点 GC 的四条命令。
     *
     * apply 只读状态机自身的键与命令携带的预期值、时刻，不读时钟、网络应答与本地文件状态，
     * 因此施加是确定的。
     * - `enable_chunk_gc_v2`：单向启用 `feature/chunk_gc_v2`，拒绝关闭意图。
     * - `delete_chunks_v2`：逐项复核代际、记录值与引用，同一 WriteBatch 写墓碑、任务、删记录
     *   与 max_gc；矛盾任务整批不写。
     * - `backfill_chunk_gc_pending`：逐项完整值 CAS 回填，保留原 `deleted_at_ms`。
     * - `complete_chunk_gc_pending`：完整任务值 CAS，仅四字段投影一致时清墓碑。
     */
    std::string applyEnableChunkGcV2(const Json &jsCmd);
    std::string applyDeleteChunksV2(const Json &jsCmd);
    std::string applyBackfillChunkGcPending(const Json &jsCmd);
    std::string applyCompleteChunkGcPending(const Json &jsCmd);
    //   dispose_chunk_gc_tombstone：不可规范化墓碑的显式处置，人工确认后经 Raft 施加。只接受
    //     不可规范化的墓碑、完整值 CAS，同一批写只读处置记录并删墓碑；不动块文件。
    std::string applyDisposeChunkGcTombstone(const Json &jsCmd);
    // 账号与会话命令的 apply 实现（§5.2）：校验 + 多键更新在 WriteBatch 内原子完成。
    std::string applyCreateWebUser(const Json &jsCmd);
    std::string applySetWebUserProject(const Json &jsCmd);
    /**
     * @brief 创建 Web 会话；`u64Index` 是本命令在 Raft 日志里的索引。
     *
     * 凭据顺序索引 `created_index` 由 apply 用它补齐，绝不由命令携带：签发方无法预知顺序，
     * 只让 Leader 填同样修不了迟到请求。
     */
    std::string applyCreateWebSession(const Json &jsCmd, uint64_t u64Index);
    std::string applyTouchWebSession(const Json &jsCmd);
    std::string applySelectWebProject(const Json &jsCmd);
    /**
     * @brief cv39 切换项目：在 apply 内基于复制状态确定性复核项目存在。
     *
     * - 只读 `project/<seg>`，不读本机时钟/配置；不存在返回 `not_found`（契约 404）。
     * - 旧 `select_web_project` 的 apply 语义保持不变，历史日志与混合版本重放
     *   （旧节点接受、新节点也按旧语义施加）仍逐字节一致。
     */
    std::string applySelectWebProjectV2(const Json &jsCmd);
    std::string applyRenewWebCsrf(const Json &jsCmd);
    std::string applyRevokeWebSession(const Json &jsCmd);
    std::string applyRecordLoginAttempt(const Json &jsCmd);
    std::string applyClearLoginAttempt(const Json &jsCmd);
    std::string applyRecordWebLoginFailure(const Json &jsCmd);
    /**
     * @brief 登录失败路径的统一处理。
     *
     * 以规范化用户名定位当前记录，核验期望身份与口令哈希摘要；只有匹配的启用未锁定用户且
     * 口令验证失败才计数，其余为正常无操作。
     */
    std::string applyRecordWebLoginFailureV2(const Json &jsCmd);
    std::string applyClearWebLoginFailures(const Json &jsCmd);
    std::string applyClearLoginState(const Json &jsCmd);
std::string applyDeleteLoginAttempt(const Json &jsCmd);
    std::string applyDeleteIdempotency(const Json &jsCmd);
    // 回收一条已过期/已撤销的 Web 会话（GC，§8）。
    std::string applyDeleteWebSession(const Json &jsCmd);
    // 登录时把低参数的旧口令哈希升级为当前参数（§3.3，CAS 保旧口令不被覆盖）。
    std::string applyUpdateWebPasswordHash(const Json &jsCmd);
    /**
     * @brief 记录一次登录失败。
     *
     * 计数在 apply 内自增，达上限设置锁定，时间戳由命令携带。
     * @return false 表示计数未提交，调用方必须 fail-closed（§8.3）。
     */
    bool recordLoginFailure(const std::string &strUserId);
    /**
     * @brief 四类认证失败共用的提交入口。
     *
     * 优先提交 record_login_failure_v2；提交侧因混跑窗口拒绝（cluster_version_too_old）时回退
     * 旧命令。旧命令只对存在且启用未锁定的用户计数，因此回退期间不声称已消除时序差异。
     * @param bLockCountingApplicable 供回退路径判断旧命令是否该发，与升级前的实现逐字一致。
     * @return false 表示失败结果命令未提交，调用方必须 503 fail-closed。
     */
    bool submitLoginFailure(const std::string &strUsernameNormalized, const std::string &strUserId,
                            const std::string &strHashDigest, bool bPasswordVerified,
                            bool bLockCountingApplicable);

    // ---- 时间标注（docs/lerobot-annotation-design.md §4/§6）----
    // apply 实现：校验 + 多键更新同一 WriteBatch，返回 {"ok","code","message","response"}。
    std::string applyPutAnnotationWorkspace(const Json &jsCmd);
    std::string applyPutAnnotationLabels(const Json &jsCmd);
    std::string applyClaimAnnotationEpisode(const Json &jsCmd);
    std::string applyRenewAnnotationLease(const Json &jsCmd);
    std::string applyReleaseAnnotationLease(const Json &jsCmd);
    std::string applyPutAnnotationDraft(const Json &jsCmd);
    /** @brief `put_annotation_draft_ai`（cv31）：带来源草稿保存，与来源同批写入。 */
    std::string applyPutAnnotationDraftAi(const Json &jsCmd);
    /** @brief `ai_annotation_import_v1`（cv30）：只追加 AI 候选与草稿级来源，同批写入。 */
    std::string applyAiAnnotationImport(const Json &jsCmd);
    std::string applyWorkflowRequest(const Json &jsCmd);
    // ---- 主动学习人工工作流（cv=14，docs/active-learning-workflow-contract.md）----
    /**
     * @brief `active_learning_v1` 的 apply：复核权限、预期版本、证据守卫与工作占用，再在同一
     *        WriteBatch 写入计划/事件/占用/审计与幂等记录。
     *
     * apply 不读时钟、不读本机配置、不做 Blob I/O 或外部解析：解析与可读性检查由 Leader 在
     * 提交前完成，apply 只比对命令携带的确定性证据摘要并调用守卫复核状态。
     */
    std::string applyActiveLearningCommand(const Json &jsCmd);
    /**
     * @brief `collection_task_v1`（cv=17）的 apply：复核权限、状态版本、执行单归属、固定
     *        Episode 引用与证据守卫，再在同一 WriteBatch 写入任务/执行单/Episode/去重
     *        占用/结项/审计与幂等记录。
     *
     * apply 不读时钟、不做 Blob I/O 或外部解析：Leader 已把重新核验后的观察与 guards
     * 冻结进命令，apply 只做确定性复核与计数。
     */
    std::string applyCollectionTaskCommand(const Json &jsCmd);
    /**
     * @brief `collection_task_v2`（cv=18）的 apply：不可变任务修订体、当前修订指针、
     *        修订作用域计数与迁移后任务的常规写入。
     *
     * 旧 `collection_task_v1` apply 保持不变；迁移后任务的新 cv=17 变更在 apply 内被
     * per-task fence 拒绝。apply 仍不读时钟、不做 Blob I/O。
     */
    std::string applyCollectionTaskV2Command(const Json &jsCmd);
    /**
     * @brief `collection_task_plan_v1`（cv=19）的 apply：来源创建与人工计划反馈。
     *
     * 只接受 sourced `create` 与 `plan-feedback`；来源/计划身份由命令携带的可信固定
     * 引用决定，apply 复核闭包成员、冻结来源与 guards，并在同一 WriteBatch 提交
     * CT 回执/链接与 AL 记录。
     */
    std::string applyCollectionTaskPlanCommand(const Json &jsCmd);
    /**
     * @brief `collection_task_attribution_v1`（cv=20）的 apply：append-only 归属差异
     *        事件与 current pointer；hold/no_credit 审计，不改变计数/资格。
     */
    std::string applyCollectionTaskAttributionCommand(const Json &jsCmd);
    /**
     * @brief `collection_task_attribution_v2`（cv=21）的 apply：实际 resolve/credit
     *        overlay、drop/recheck 与 correction-aware close。
     */
    std::string applyCollectionTaskAttributionV2Command(const Json &jsCmd);
    /**
     * @brief `collection_task_order_report_v1`（cv=22）的 apply：回流
     *        `reported_done` 的 attempt/saved/coverage 汇总。
     */
    std::string applyCollectionTaskOrderReportV1Command(const Json &jsCmd);
    /**
     * @brief 本节点是否可对外声称执行单人工报告（cv=22）已就绪。
     */
    bool collectionTaskOrderReportV1Enabled();
    /**
     * @brief `collection_task_completion_v1`（cv=23）的 apply：pending_acceptance/
     *        resume/cancel、pending_reference 回流的原子提升，以及已标记生命周期任务上
     *        语义不同的常规写入。旧 cv17..22 对未标记任务保持原语义。
     */
    std::string applyCollectionTaskCompletionV1Command(const Json &jsCmd);
    /**
     * @brief 本节点是否可对外声称完成生命周期（cv=23）已就绪；须同时满足前驱 cv22。
     */
    bool collectionTaskCompletionV1Enabled();
    /**
     * @brief 本节点是否可对外声称归属差异写路径（cv=20）已就绪。
     */
    bool collectionTaskAttributionEnabled();
    /**
     * @brief 本节点是否可对外声称归属纠正 resolve/credit overlay（cv=21）已就绪。
     */
    bool collectionTaskAttributionV2Enabled();
    /**
     * @brief 本节点是否可对外声称采集任务管理已就绪（§5.8 混跑门控）。
     *
     * 只读本地状态与已提交成员能力：Raft 未启动、非 voter、命令能力不足、存在在途成员
     * 配置或已提交成员未明确支持 cv=17 时返回 false。
     */
    bool collectionTaskEnabled();
    /**
     * @brief 本节点是否可对外声称采集任务修订模型（cv=18）已就绪。
     *
     * 与 `collectionTaskEnabled` 相同门控，但要求 cv=18；用于 capability 的
     * `revisions_enabled`，避免旧 Web 在只支持 cv=17 的集群上提交修订写入。
     */
    bool collectionTaskRevisionsEnabled();
    /**
     * @brief 本节点是否可对外声称计划来源/人工计划反馈（cv=19）已就绪。
     */
    bool collectionTaskPlanEnabled();
    /**
     * @brief 证据侧（另一实现单元）解析一个固定 artifact 并归一化为反馈/库存/结果证据。
     *
     * @param strKind `feedback` / `inventory` / `record`。
     * @return 成功 200，正文 `{record, guards}`；调用方不得把未核验字段改写成已查证。
     * @note 本单元只声明与调用；实现由证据实现单元提供。
     */
    EngineResult prepareActiveLearningEvidence(const std::string &strProject,
                                               const std::string &strKind,
                                               const Json &jsArtifact);
    /**
     * @brief 证据守卫在 apply 时是否仍然成立（只读状态机，不做 Blob I/O）。
     *
     * 返回 false 表示引用/权限/可读性前提已变化：相关写命令必须 409 失败，不得落半条记录。
     * @note 本单元只声明与调用；实现由证据实现单元提供。
     */
    bool activeLearningEvidenceGuardsCurrent(const std::string &strProject,
                                              const Json &jsGuards);
    /**
     * @brief 读取并校验一个固定 artifact 的实际字节（证据实现单元使用）。
     *
     * @param strOutBytes [out] 成功时为实际文件字节。
     * @return 成功 200，正文为归一化后的 artifact（证据单元写入 `m_jsBody`）。
     * @note 本单元只声明；实现由证据实现单元提供。
     */
    EngineResult readActiveLearningArtifact(const std::string &strProject,
                                            const Json &jsArtifact, std::string &strOutBytes);
    /**
     * @brief 测试缝：替换证据准备与守卫实现，供确定性引擎单测在不读取真实 Blob 的情况下
     *        驱动计划状态机。生产不设置（为空），始终走证据实现单元。
     */
    friend void setActiveLearningEvidenceHooksForTest(
        DistributedEngine &engine,
        std::function<EngineResult(const std::string &, const std::string &, const Json &)>
            fnPrepare,
        std::function<bool(const std::string &, const Json &)> fnGuard);
    /**
     * @brief 本节点是否可对外声称完整主动学习工作流已就绪。
     *
     * 只读本地状态与已提交成员能力，不做 ReadIndex 或写入预检：Raft 未启动、本节点非
     * voter、命令能力不足、存在在途成员配置，或任一已提交 voter/learner 未明确支持 cv=14
     * 时返回 false。提交门控与 apply 复核仍是独立防线。
     */
    bool activeLearningWorkflowEnabled();
    friend bool activeLearningWorkflowEnabledForTest(DistributedEngine &engine);
    /**
     * @brief 不可变项目质量配置与项目激活的复制命令（cv=10）。
     *
     * - 配置记录一经写入不可修改：同一配置 ID 已存在时只回放原记录，不覆盖。
     * - 激活按 expected_revision 做 CAS；启用要求配置存在且摘要一致。
     * - 判定结论只依赖状态机内容与命令携带的时间/操作者，重放结果一致。
     */
    std::string applyQualityProjectCommand(const Json &jsCmd);
    /** @brief 施加血缘命令（lineage_admin / lineage_ingest）。 */
    std::string applyLineageCommand(const Json &jsCmd);
    /** @brief 幂等外层的实际执行体。 */
    std::string applyLineageCommandInner(const Json &jsCmd);
    /** @brief 读取固定报告正文：优先 Blob 引用，兼容旧内联记录。 */
    bool loadLineageReport(const std::string &strProjectId, const Json &jsRecord,
                           Json &jsReport, std::string &strError);
    /** @brief 血缘写命令授权复核；返回空表示通过，否则为拒绝码。 */
    std::optional<std::string> authorizeLineageCommand(const Json &jsCmd,
                                                       const std::string &strOp);

    /**
     * @brief 给血缘写命令注入授权上下文后提交。
     *
     * 外部写命令必须带 actor_type=user/admin 与真实会话；内部投影用 internal。
     * 注入失败（命令非 JSON）直接返回 nullopt，不做无授权提交。
     */
    std::optional<std::string> commitLineage(const std::string &strCommand, const Json &jsAuth,
                                             const std::string &strIdempotencyKey = std::string(),
                                             const std::string &strIdempotencyFingerprint =
                                                 std::string());
    /**
     * @brief 为成功转换构造 platform_conversion 事实（Leader 预提交；可读 Blob）。
     *
     * @param jsTask 已冻结的提议终态任务（state=SUCCEEDED，结果字段已填）。
     * @note 只读 MetaState 与已发布版本 Blob；失败由调用方在提交前拒绝，不写任何状态。
     */
    bool prepareLineageConversionFact(const std::string &strProjectId, const Json &jsTask,
                                      const std::string &strResultPackageId,
                                      uint64_t u64ResultVersion, Json &jsFact,
                                      bool &bReportPresent, std::string &strError);
    /**
     * @brief 为成功 QC 构造 platform_qc 事实（Leader 预提交；可读报告 Blob）。
     * @param jsQualityResult verifyWorkflowQc 已核验的返回体（含 qc_ref）。
     */
    bool prepareLineageQcFact(const std::string &strProjectId, const Json &jsTask,
                              const Json &jsQualityResult, Json &jsFact, std::string &strError);
    /**
     * @brief cv26 成功转换 apply：复核任务/结果/来源/Manifest 与事实类型，追加 outbox 写。
     *
     * 只读 MetaState（不读 Blob）。血缘启用时必须给出对应类型的完整事实；否则拒绝本次
     * 成功流转，避免"业务成功但生产事实丢失"。失败返回 false 且不改 vWrites。
     */
    bool applyLineageConversionOutbox(const std::string &strProjectId, const Json &jsNext,
                                      const std::string &strResultPackageId,
                                      uint64_t u64ResultVersion,
                                      const std::vector<Json> &vFacts,
                                      std::vector<MetaState::RawWrite> &vWrites,
                                      bool &bRetryable, bool &bStorageFailure,
                                      std::string &strError);
    /** @brief 投影 outbox 中待处理事实并确认；返回成功投影条数。 */
    size_t drainLineageOutbox(const std::string &strProjectId);
    /** @brief 后台兜底扫描：对有等待项的开启项目提交内部复核命令。 */
    bool lineageReviewSweep();
    /** @brief 后台领取 QUEUED（最小年龄 1s）或租约过期的 RUNNING 导入任务并推进终态。 */
    bool lineageImportSweep();
    /** @brief 测试钩子：直接驱动一轮导入后台扫描，不经 worker/2s 等待。 */
    friend bool lineageImportSweepForTest(DistributedEngine &engine);
    // 测试钩子：直接驱动一次有界的 CV46 投影维护续跑（与 leader ticker 同一入口）。
    friend bool lineageMaintenanceSweepForTest(DistributedEngine &engine);
    /** @brief 测试钩子：停止并 join 导入 worker，供确定性直驱扫描。 */
    friend void stopLineageImportWorkerForTest(DistributedEngine &engine);
    /**
     * @brief Leader 侧 cv24 维护扫描：为已 switch 的项目调度退役 staging 代回收。
     *
     * 只回收 building/<project>/<gen> staging 前缀，canonical 实体/边保留。每轮最多 3 个
     * 项目、每项目一个连续代；版本门控拒绝时静默跳过（混跑窗口不产生孤儿写）。
     */
    bool lineageMaintenanceSweep();
    /**
     * @brief 驱动一个 CV46 投影重建任务的有限分页/收尾（公开同步路径与维护续跑共用）。
     *
     * 调用方必须已释放读快照；函数内部按页提交独立 Raft 条目，并与并发维护/同键请求
     * 通过 page_seq/CAS 收敛。返回 false 表示可重试的提交失败或不可继续状态。
     */
    bool driveLineageProjectionRebuild(const std::string &strProjectId,
                                       const std::string &strTaskId,
                                       std::uint64_t u64CanonicalVisibleGeneration,
                                       int nMaxPages, Json &jsTask, bool &bProgressed);
    /** @brief 有界退役清理驱动；与重建共用同一内部任务/命令形状。 */
    bool driveLineageProjectionRetire(const std::string &strProjectId,
                                      const std::string &strTaskId, int nMaxPages,
                                      Json &jsTask, bool &bProgressed);
    /** @brief 后台排空 outbox：解析待处理项目，最多 3 个/轮。 */
    bool lineageOutboxSweep();
    /**
     * @brief 读取固定版本并投影导入批次（创建请求与后台领取共用）。
     * @param jsRequest 与创建请求同形（source_ref / index 路径与摘要 / transfer manifest 路径与摘要 / transfer_id）。
     */
    bool materializeImportTask(const std::string &strProjectId, const Json &jsRequest,
                               Json &vRecords, Json &vItems, std::string &strErrorCode,
                               std::string &strError);
    std::string applyTrainingWorkflow(const Json &jsCmd);
    /**
     * @brief 核验质检结果版本，返回可写入流转的 quality_result。
     *
     * @param strReportedConverter 本次完成回报携带的转换器版本（未落盘的本次值）。
     *        三方核对必须用它而不是任务记录里的旧值：持久化字段是上一次结算留下的，
     *        拿它代替本次回报会让第三腿永远“自证一致”。
     */
    Json verifyWorkflowQc(const Json &jsTask, const std::string &strResultPackage,
                          uint64_t u64ResultVersion, const std::string &strReportedConverter);
    /**
     * @brief 读取质检结果版本内的单集报告正文与 Blob 摘要。
     *
     * @param strProject  项目 ID；结果包必须属于该项目。
     * @param strPackage  质检结果包 ID。
     * @param u64Version  质检结果版本；必须是 PUBLISHED。
     * @param u64Episode  集号，报告路径固定为 `qc/episodes/NNNNNN.json`。
     * @param pstrError   可选；非空时写入报告存在但不可用的原因（超限、摘要不符）。
     * @return 成功返回 `{报告正文, blob sha256}`；包/版本/清单条目不存在时返回 nullopt。
     * @note 沿用完成核验的 4MiB 上限与 Blob SHA-256 复核；不返回任何本机路径。
     */
    std::optional<std::pair<Json, std::string>> readQcReport(const std::string &strProject,
                                                             const std::string &strPackage,
                                                             uint64_t u64Version,
                                                             uint64_t u64Episode,
                                                             std::string *pstrError = nullptr);
    /**
     * @brief 读取当前报告中的完整问题列表（含 `issues_ref` 分片拼接）。
     *
     * 只给 Leader 审核预检使用：当需处理问题超过内联上限时，从报告分片读取单个问题的
     * 事实（规则、类别、硬拒绝、可接受限制标记）冻结进命令，apply 不再读报告。
     *
     * @param strProject 项目 ID。
     * @param jsQcRef   流转内的质检结果引用（含 package_id/version/report_sha256）。
     * @param pstrError 可选；非空时写入原因（报告不可读、摘要变化、分片损坏）。
     * @return 成功返回问题数组；报告不可用时返回 nullopt。
     */
    std::optional<Json> readQcReportIssues(const std::string &strProject, const Json &jsQcRef,
                                           std::string *pstrError = nullptr);
    /**
     * @brief 已提交标注的事件 ID 集合。
     *
     * @param strProject 项目 ID。
     * @param jsFlow     流转记录；优先读 `submitted_episode.events`。
     * @param bReadAnnotation 为 true 时允许按 `annotation_version` 读取已发布事件；apply 侧
     *        必须传 false，避免在状态机内读 Blob 与走远端回退。
     * @return 事件集可得时返回集合（可能为空）；版本缺失、读取失败或不可读时返回 nullopt。
     */
    std::optional<std::set<std::string>> submittedEventIds(const std::string &strProject,
                                                           const Json &jsFlow,
                                                           bool bReadAnnotation = true);
    bool workflowActorAllowed(const std::string &strProjectId, const std::string &strUserId,
                              const std::string &strSessionDigest, const std::string &strPermission,
                              int64_t i64NowMs);
    std::string applyPutAnnotationReview(const Json &jsCmd);
    /**
     * @brief 该集当前已发布标注 JSONL 的内容摘要；无条目返回空串。
     *
     * - 路径由命令携带（Leader 按配置算好后写入日志）：apply 内不再读本机配置，否则不同
     *   ANNOTATION_PATH_PREFIX 的副本重放同一命令会得到不同摘要，qc_stale 判定分叉。
     * - 精确路径优先；前缀不同但 basename 唯一同名时兜底；basename 歧义或零命中返回空。
     * - 用于审核记录的 `old_annotation_digest` 与 qc_stale 判定（§5 与 §6）。
     */
    std::string currentPublishedAnnotationDigest(const std::string &strProjectId,
                                                 const std::string &strPackageId,
                                                 uint64_t u64EpisodeIndex,
                                                 const std::string &strAnnotationPath,
                                                 const std::string &strLegacyPath);
    std::string applySubmitAnnotationEpisode(const Json &jsCmd);
    std::string applyPrepareAnnotation(const Json &jsCmd);
    /**
     * @brief cv=3：建立工作区前核验「首期来源的 raw 摘要等于当前发布头 raw 摘要」。
     *
     * 与无核验版本共用实现，只在真正要建立工作区的路径上启用。幂等重放与「已有工作区」的
     * 早退必须先于它，否则重复准备或并发准备会从 202 变成 409。
     */
    std::string applyPrepareAnnotationChecked(const Json &jsCmd, bool bVerifySourceHead);
    std::string applyPrepareAnnotationV2(const Json &jsCmd);
    /** @brief `rebind_annotation_preview_v1`（cv38）：CAS 切换 READY 工作区的预览身份。 */
    std::string applyAnnotationRebindPreviewV1(const Json &jsCmd);
    // 工作区/标签/episode 读取。
    std::optional<AnnotationWorkspaceRecord> loadAnnotationWorkspace(
        const std::string &strProjectId, const std::string &strPackageId);
    std::optional<AnnotationLabelSetRecord> loadAnnotationLabels(const std::string &strProjectId);
    std::optional<AnnotationEpisodeRecord> loadAnnotationEpisode(const std::string &strProjectId,
                                                                 const std::string &strPackageId,
                                                                 uint64_t u64EpisodeIndex);
    /**
     * @brief 依据预览转换任务的终态推进工作区状态，懒状态机（§3.1 与 §3.2）。
     *
     * SUCCEEDED 时先校验预览包 Manifest 与索引一致性，通过后才置 READY；FAILED 与 CANCELED
     * 置 FAILED。
     */
    AnnotationWorkspaceRecord resolveWorkspaceState(AnnotationWorkspaceRecord record);
    /**
     * @brief 上游闸门：候选必须是 HDF5 归档源经 `hdf5-to-lerobot-v3` 内转发布的派生包，且转换
     *        报告里的双摘要齐备（标注设计 §3.1）。
     * @return 空串表示通过，否则返回可定位原因；能力接口按 enabled=false 处理，不算准备阶段
     *         失败。
     */
    std::string checkUpstreamDerivation(const Json &jsManifest, const Json &jsSource,
                                        const std::string &strProjectId);
    /**
     * @brief 源包最新版本的原始映射指纹必须与工作区记录一致（§3.1），否则停止使用该工作区。
     * @return 空串表示一致，否则返回给用户的原因：能力接口作为 reason，claim 与 draft 作为
     *         409。
     */
    std::string checkWorkspaceRawDigest(const AnnotationWorkspaceRecord &record);
    /** @brief 只读领取信息（§5）：当前租约持有者的显示名与到期时间；无有效租约返回空对象。 */
    Json annotationLeaseHolder(const std::string &strProjectId, const std::string &strPackageId,
                               uint64_t u64EpisodeIndex);
    // 预览索引 JSON（previews/index.json）读取；用于能力响应的 episode 数量等。
    std::optional<Json> loadPreviewIndex(const AnnotationWorkspaceRecord &record);
    // 从版本记录 JSON 里定位预览索引条目（previews/index.json）的 Blob ID。
    std::string findPreviewIndexBlobId(const std::string &strVersionJson);
    /**
     * @brief 从源包某版本 Manifest 读取该集条目的事件；无条目返回空数组。
     * @param pbFound  非空时回填该版本是否含该集的标注条目。
     * @param pjsEpisode 非空时回填该集的 episode 记录。
     */
    Json loadPublishedEvents(const std::string &strProjectId, const std::string &strPackageId,
                             uint64_t u64Version, uint64_t u64EpisodeIndex,
                             bool *pbFound = nullptr, Json *pjsEpisode = nullptr);

    // 账号/会话记录编解码见 engine/webrecord.h（引导工具共用同一布局）。
    // 读取用户记录（按 ID / 规范化用户名）。
    std::optional<WebUserRecord> loadUserById(const std::string &strUserId);
    std::optional<WebUserRecord> loadUserByName(const std::string &strUsernameNormalized);
    // 生成公开会话 JSON（含 projects 列表）。
    Json webSessionJson(const WebSessionRecord &record, const WebUserRecord &user);

    // ---- 共用管理命令层（§9） ----
    /**
     * @brief 所有管理 op 的统一入口：权限复核、`adminop/` 去重与 `admin_audit/` 审计。
     *
     * 业务更新、结果与 `adminop/` 记录在同一 MetaState WriteBatch 落盘；apply 内不读时钟与
     * 随机数，时间戳由命令携带。
     *
     * 边界保持不变：
     * - 入口解析错误与操作者认证失败在落盘之前返回，不为未认证或形状不合法的请求写业务操作
     *   缓存，也不写审计。
     * - 边界之内，确定性业务判断收敛到统一结果出口：成功时业务写入、首结果与审计同批；失败
     *   时不施加业务写入，但复制边界（`feature/admin_result_v1`）之后仍在同一批记录失败首
     *   结果与审计，绝不提前 return 跳过落盘。
     * - 落盘失败整批不落，结果带 `storage_failure`，不得冒充可缓存的业务失败。
     *
     * @param u64Index 该命令的 Raft 日志索引，随 `adminop/` 记录一起落盘为 apply_index，供
     *                 保留期回收判定日志是否已压缩越过这条命令。
     */
    std::string applyAdminCommand(uint64_t u64Index, const Json &jsCmd);
    /**
     * @brief cv27 `ai_config_set_v1` 的 apply：管理员复核、幂等、revision CAS 与配置落盘。
     *
     * 命令与幂等记录同批写入；失败返回 storage_failure，不推进 lastApplied。
     */
    std::string applyAiConfigSetV1(const Json &jsCmd);
    /** @brief cv28 `ai_config_set_v2`：显式 protocol/output_mode；cv27 语义不变。 */
    std::string applyAiConfigSetV2(const Json &jsCmd);
    /** @brief cv34 `ai_config_set_v3`：追加 reasoning/context/output 元数据；v1/v2 语义不变。 */
    std::string applyAiConfigSetV3(const Json &jsCmd);
    /** @brief cv28 `ai_feature_set_v1`：管理员复核、幂等、revision CAS 与开关落盘。 */
    std::string applyAiFeatureSetV1(const Json &jsCmd);
    /** @brief cv28 `ai_worker_register_v1`：目标账户复核、唯一性、幂等与登记落盘。 */
    std::string applyAiWorkerRegisterV1(const Json &jsCmd);
    /** @brief cv28 `ai_worker_update_v1`：revision CAS、停用即撤销与登记更新。 */
    std::string applyAiWorkerUpdateV1(const Json &jsCmd);
    /** @brief cv33 `ai_project_activation_set_v1`：管理员、CAS、材料代际与幂等。 */
    std::string applyAiProjectActivationSetV1(const Json &jsCmd);
    /** @brief cv33 `ai_project_activation_disable_v1`：管理员、revision CAS 撤销。 */
    std::string applyAiProjectActivationDisableV1(const Json &jsCmd);
    /** @brief cv33 `ai_worker_credential_issue_v1`：登记/激活/账户复核后只落摘要。 */
    std::string applyAiWorkerCredentialIssueV1(const Json &jsCmd);
    /** @brief cv33 `ai_worker_credential_revoke_v1`：摘要与 generation CAS 撤销。 */
    std::string applyAiWorkerCredentialRevokeV1(const Json &jsCmd);
    /**
     * @brief 计算项目 AI 能力（默认关闭）。
     *
     * enabled 仅在显式管理员开关、已配置且受支持的端点/Profile、以及项目内仍有
     * `data.convert` 的已登记 Worker 同时成立时为 true；此外还要求任务级 blob 读取闸门
     * 已落地。任一前置不满足时以 `execution_blocker` 给出稳定原因码。
     */
    Json aiCapabilityRecord(const std::string &strProjectId);
    /** @brief 项目内是否存在启用且账户仍具 `data.convert` 的已登记 Worker。 */
    bool aiHasUsableWorker(const std::string &strProjectId, bool bRequireProfileCheck);
    /**
     * @brief cv27 `ai_task_create_v1` apply：按任务类型复核项目权限、校验固定输入与
     * 配置 revision/digest，调用 typed store 创建。
     */
    std::string applyAiTaskCreateV1(const Json &jsCmd);
    Json qcWorkerReadinessAdvisory(const std::string &strProjectId);
    std::string applyQcWorkerReadinessEnrollment(const Json &jsCmd, uint64_t u64Index);
    std::string applyQcWorkerReadinessHeartbeat(const Json &jsCmd, uint64_t u64Index,
                                                uint64_t u64EntryTerm);
    /** @brief cv27 `ai_task_claim_v1`：专用 worker 领取，store 原子写 attempt/lease。 */
    std::string applyAiTaskClaimV1(const Json &jsCmd);
    /**
     * @brief AI 执行身份的 fail-closed 判定（登记启用 + program 会话 + data.convert）。
     *
     * 生产路径只认 `ai/worker/reg/` 登记；`ai/admission/` provisional 闸门仅供历史单测
     * 夹具使用，不进入运行时。now 由命令携带，apply 不读本机时钟。
     */
    bool aiWorkerIdentityAllowed(const std::string &strProjectId,
                                 const std::string &strUserId,
                                 const std::string &strSessionDigest, std::int64_t i64NowMs);
    /**
     * @brief QC 生产 hold 复核：同一 review 租约、creator 会话与 quality.review 仍有效。
     * 返回 ai_lease_conflict；目标漂移由调用方按任务/流程另行返回 ai_stale。
     */
    bool verifyQcReviewHold(MetaState &meta, const std::string &strProjectId,
                            const std::string &strPackageId,
                            std::uint64_t u64EpisodeIndex,
                            const std::string &strCreatedBy,
                            const std::string &strLeaseDigest,
                            const std::string &strCreatorSessionDigest,
                            std::int64_t i64NowMs, std::string &strCode);
    /** @brief cv33 生产 AI 管理命令的在线管理员上下文复核。 */
    bool aiProductionAdminContext(const Json &jsCmd, std::string &strUser,
                                  std::string &strSession, std::int64_t &i64NowMs,
                                  std::string &strCode, std::string &strMessage);
    /** @brief cv27 `ai_window_begin_call_v1`：store 原子扣预算并写 call marker。 */
    std::string applyAiWindowBeginCallV1(const Json &jsCmd);
    /** @brief cv27 `ai_window_result_v1`：失败结果 + FAILED 终结，或内联成功结果原子终结。 */
    std::string applyAiWindowResultV1(const Json &jsCmd);
    /** @brief cv27 `ai_task_expire_v1`：确定性过期并同批释放全部 AI pin。 */
    std::string applyAiTaskExpireV1(const Json &jsCmd);
    /**
     * @brief 当前功能标记状态。
     *
     * 覆盖 safe_blob_gc、chunkref_index、conversion_cancel_resolution 与 admin_result_v1。
     * 查询入口与各启用入口的成功响应共用同一形状，避免启用后回读状态出现两套字段。只读、
     * 不含凭据；admin_result_v1 另带边界时刻与历史缺口标记。
     */
    Json adminFeatureFlagsBody();
    /**
     * @brief 管理权限复核，仅当命令来源为 online。
     *
     * 按命令携带的 operator_user_id 与 session_digest 核验当前用户仍为管理员、未禁用、会话未
     * 撤销，并用命令携带的 now_ms 判定会话有效期。offline_queue 来源由受信停机引导路径构造，
     * 不做会话核验，因为首次管理员引导时无人可登录。
     * @return 通过返回 true；否则返回 false 并填错误码与文案。
     */
    bool verifyAdminOperator(const Json &jsCmd, std::string &strErrCode, std::string &strErrMsg);
    // 是否存在除 strUserId 外仍启用（未禁用）的管理员（last-admin 保护判定）。
    bool hasOtherEnabledAdmin(const std::string &strUserId);
    // ---- 凭据撤销水位与顺序判定（§5.9.2 与 §7） ----
    // 水位值同时承载两个字段，同键共存，键布局见 keycodec.h：
    // - `revoked_at_ms`：旧墙钟水位。未启用 credential_order_v1 时是撤销判据；启用后保留，
    //   用于辨认 legacy 范围，无索引凭据据此被拒。
    // - `revoked_through_index`：Raft 顺序水位。启用后写入，取撤销命令 apply 的 u64Index，
    //   按 max 单调推进；凭据索引不大于非零水位即拒绝。
    struct CredentialRevokeWater {
        int64_t m_i64RevokedAtMs = 0;
        uint64_t m_u64RevokedThroughIndex = 0;
    };
    CredentialRevokeWater readTokenRevokeWater(const std::string &strProjectId);
    CredentialRevokeWater readUserSessionRevokeWater(const std::string &strUserId);
    // 令牌撤销水位（项目级，§5.9.2）：旧墙钟字段，缺省 0。鉴权点据此拒绝"签发时间不晚于
    // 水位"的令牌（仅在顺序标记未启用时作为判据），避免扫描/重写无界令牌集。
    int64_t tokenRevokeWaterMs(const std::string &strProjectId);
    // 用户会话撤销水位（§5.9.2）：旧墙钟字段，缺省 0。
    int64_t userSessionRevokeWaterMs(const std::string &strUserId);
    // 复制标记 feature/credential_order_v1 是否已建立（键缺失/损坏 = 未启用 = 旧语义）。
    bool credentialOrderEnabled();
    /**
     * @brief 唯一的凭据撤销判定。
     *
     * 所有鉴权入口（authenticate、webSession、webSelectProject、verifyAdminOperator）都调用
     * 这两个函数，避免两条鉴权路径各写一套判据而得出不同结论。
     *
     * - 未启用：按旧墙钟水位比较，`issued_at` 或 `created_at` 不晚于水位即失效。
     * - 已启用：带顺序索引的凭据与非零 `revoked_through_index` 比较，旧墙钟水位不再误杀新
     *   凭据；无索引的 legacy 凭据（索引 0）在任何非零水位下都被拒绝。目标范围已有旧撤销
     *   水位时必须重新登录或签发，这是明确的保守迁移；范围没有水位时继续可用。
     * - 单独的 `revoked` 字段与用户 `disabled` 始终生效。
     */
    bool tokenCredentialRevoked(const Json &jsToken);
    bool sessionCredentialRevoked(const WebSessionRecord &record);
    /**
     * @brief 会话的绝对期限（毫秒）；无法由记录推定返回 0。
     *
     * - 记录自带的 `absolute_expires_ms` 优先。
     * - 存量浏览器会话（升级前的 `absolute_expires_ms=0`）按
     *   `created_at + WEB_SESSION_ABSOLUTE_SECONDS` 界定；程序会话按
     *   `created_at + WEB_PROGRAM_SESSION_SECONDS`。缺 `created_at` 时无法推定，
     *   返回 0 让调用方 fail closed（当作已过期），绝不回落到客户端 Cookie 期限。
     */
    int64_t webSessionAbsoluteDeadlineMs(const WebSessionRecord &record) const;
    /**
     * @brief 会话的闲置期限（`last_seen_at + WEB_SESSION_IDLE_SECONDS`）；无法推定返回 0。
     *
     * 缺 `last_seen_at` 时回退 `created_at`；两者都缺视为证据不足（0 → fail closed）。
     */
    int64_t webSessionIdleDeadlineMs(const WebSessionRecord &record) const;
    /**
     * @brief 按给定时间判定会话是否已过期（绝对或闲置），供请求边界与 Leader 回收使用。
     *
     * 仅可用于**非复制裁决**：HTTP 请求入口（webSession/webSelectProject）与 Leader
     * 本地维护扫描（sweepWebSessions）。绝不能从 apply/verifyAdminOperator 等各节点都会
     * 重放的路径调用——它会读取本机 `m_config` 与当前状态，同一日志在不同配置/版本的
     * 节点上会得到不同结果。
     *
     * `i64NowMs` 必须来自请求时间；任一期限无法由记录推定（返回 0）都按已过期处理；
     * `i64NowMs<=0` 表示调用方没有时间证据，不做时间判定。
     *
     * @param strExpiryReason 命中时回填 `absolute` 或 `idle`（只进审计）。
     */
    bool webSessionExpired(const WebSessionRecord &record, int64_t i64NowMs,
                           std::string &strExpiryReason) const;
    /**
     * @brief 启用前脱敏影响报告（§7.2）。
     *
     * 只含目标数量，不含摘要、用户、项目标识或任何凭据正文，供运维安排重新登录与令牌替换。
     * 只读、按有界分页统计、不写任何键。
     */
    Json credentialOrderImpactReport();
    /**
     * @brief 为令牌记录补 `issued_index`。
     *
     * 启用后由 apply 用 u64Index 写入；同一摘要的既有记录保留原索引，重签发不得把旧凭据挪到
     * 撤销之后。解析失败按 legacy 原样返回。
     */
    std::string stampTokenIssuedIndex(const std::string &strDigest, const std::string &strTokenJson,
                                      uint64_t u64Index);
    /**
     * @brief 追加管理命令的审计与去重写：同一 WriteBatch 内写 `adminop/<id>` 与
     *        `admin_audit/<id>`。
     *
     * 成功与确定性业务失败都追加，失败结果同样构成首结果；复制边界之前的失败不落盘，由调用方
     * 在进入本函数之前返回。只写摘要与元数据，严禁令牌明文、密码、会话明文进入。
     *
     * @param u64Index 写入记录的 apply_index，是保留期回收的唯一边界依据，缺失即永不回收。
     */
    void appendAdminOpWrites(std::vector<MetaState::RawWrite> &vWrites, uint64_t u64Index,
                             const std::string &strAdminOpId, const std::string &strFingerprint,
                             const Json &jsResult, const std::string &strAction,
                             const std::string &strTarget, const Json &jsEnvelope);

    // ---- 管理记录保留期回收 ----
    /**
     * @brief 回收的 apply 分支（确定性）。
     *
     * 只读取命令携带的判定输入与状态机内记录，复核后删除，并在同一 WriteBatch 写一条
     * `admin_reclaim/` 留痕：独立族、不被本族回收命中，键按 Raft 索引定位，重放覆盖同键即幂等。
     */
    std::string applyReclaimAdminOp(uint64_t u64Index, const Json &js);
    std::string applyPruneAdminAudit(uint64_t u64Index, const Json &js);
    /**
     * @brief Leader 侧决策核心。
     * @param u64BoundaryIndex 当前快照的 lastIncludedIndex，生产由 RaftNode::snapshotIndex()
     *                         提供；测试缝注入同一参数以验证判据本身。
     */
    int reclaimAdminOpRecordsAtBoundary(uint64_t u64BoundaryIndex, int nLimit);
    int pruneAdminAuditRecordsAtCutoff(int64_t i64CutoffMs, int nLimit);
    // 留痕记录内容（确定性）：删除条数、被删 id 的排序后摘要、边界/截断时刻。
    static std::string adminReclaimSummaryJson(const std::string &strKind, uint64_t u64Index,
                                               const std::vector<std::string> &vDeletedIds,
                                               const Json &jsEvidence);

    // ---- 引导命令队列消费 ----
    /**
     * @brief 启动与周期性驱动队列消费，由 ticker 线程调用。
     *
     * 队列非空、可转发 Leader、且无快照安装 pending 时按序 commit；apply 成功后 sync 删除本地
     * 队列项，删前崩溃靠 `adminop/` 去重。失败保留队列、按上限指数退避，并记录队列长度、最老
     * 待办年龄、连续失败次数与告警。
     */
    void drainAdminQueue();
    /**
     * @brief 消费主体，不含「暂停 ticker」测试缝判定。
     *
     * ticker 走 drainAdminQueue，测试缝走本方法精确驱动一轮；否则测试驱动必须解冻 ticker，
     * 会与后台消费并发进入同一份仅 ticker 线程访问的消费状态（退避、失败计数、尝试次数）。
     */
    void drainAdminQueueImpl();
    /** @brief 本节点队列是否非空；readiness 门控用，未清空即未就绪，保证吊销类命令先生效。 */
    bool adminQueuePending() const;
    /**
     * @brief 落盘 blocked 或异常诊断（§10.1 第三、四行），并在内存里置停止自动重试。
     * @return 只表示诊断是否落盘成功。落盘失败时原队列项仍保留、消费仍停止、readiness 仍未
     *         就绪：诊断只是证据，不是恢复消费的开关。
     */
    bool blockAdminQueueEntry(uint64_t u64Seq, const Json &jsCommand, const std::string &strState,
                              const std::string &strCode, const std::string &strMessage,
                              const Json &jsResponse, int nAttempts);
    /** @brief 从已落盘诊断恢复 blocked 状态；进程重启不自动解除 blocked。 */
    void restoreAdminQueueBlocked(uint64_t u64Seq, const Json &jsDiagnostic);
    // 清除内存里的 blocked 状态（条目被离线处置入口移除后恢复消费时调用）。
    void clearAdminQueueBlocked();
    // 当前 blocked 条目序号（0 = 无）。readiness 与消费门控共用一个受锁保护的快照。
    uint64_t adminQueueBlockedSeq() const;
    // readiness 用的可读诊断（无 blocked 时返回 nullopt）。内容已脱敏、长度有界。
    std::optional<std::string> adminQueueBlockedDetail() const;

    /**
     * @brief 对象写入：分块、主副本落盘、复制到副本、2 副本 durable、Raft 提交。
     */
    EngineResult writeObject(const std::string &strProjectId, const std::string &strObjectId,
                             const std::string &strSha256, const std::string &pData,
                             uint64_t u64Size);
    /**
     * @brief 副本复制，返回 durable 副本数（含主副本）与是否有目标因容量不足被拒。
     *
     * `u64Generation` 是写文件之前由 Raft 分配的代际（§11）：随 ReplicateChunk 下发，副本据此
     * 与实际文件绑定，删除时才能核对。
     */
    ReplicaCopyResult replicateChunk(const std::string &strChunkId, uint64_t u64Generation,
                                     const char *pData, uint64_t u64Length,
                                     const std::vector<std::string> &vReplicas);
    /**
     * @brief 在写文件之前为一个块分配代际（Raft 命令 alloc_chunk_generations，§11）。
     *
     * 分配值单调递增且跨回收不复用。
     * @return `std::nullopt` 表示未提交，调用方按未达多数派处理。
     */
    std::optional<uint64_t> allocChunkGeneration(const std::string &strChunkId);
    /**
     * @brief 写入前复核提前分配的代际预约（§5.7，三条主写入路径共用）。
     *
     * alloc 拿到预约 R 后、写文件前，该块那一代可能已被 GC 回收。判据是 max_gc（本块已被实际
     * 回收的最大代际）：R 不大于 max_gc 时重新分配一次并返回新代际，否则原样返回 R；普通
     * alloc 推进的水位不再使预约失效。
     * @return `std::nullopt` 表示重新分配未提交，调用方按未达多数派处理。
     */
    std::optional<uint64_t> revalidateChunkGeneration(const std::string &strChunkId,
                                                      uint64_t u64Generation);
    /**
     * @brief 批量分配：一条命令覆盖同一对象的多个块，对象装配时用，摊薄 Raft 往返。
     */
    std::optional<std::map<std::string, uint64_t>> allocChunkGenerations(
        const std::vector<std::string> &vChunkIds);
    // 单块写入结果（三条主写入路径共用）。
    enum class ChunkWriteOutcome {
        kOk,
        kStorageError,        // 本地落盘失败（500）
        kNotDurable,          // 副本持久化不足（503 database_unavailable）
        kGenerationStale,     // 预约代际已被回收、重试用尽（503 chunk_generation_conflict）
        kInsufficientStorage, // 本地或副本容量不足、未达写门槛（507）
        // 装配身份复核拒绝（epoch 不匹配 / 租约失效 / 期限已到 / 会话已不是 ASSEMBLING）：
        // 业务拒绝，不重试——旧装配者已失去所有权，重试只会白白写文件与多数派。
        kAssemblyRejected,
        kUploadRejected
    };
    /**
     * @brief 分配代际、复核、主副本落盘、复制、提交块元数据（带预约复核），遇预约已被回收时
     *        重新分配并整体重试，有上限。
     *
     * 判据已收窄为 max_gc（§5.7）：只有预约那一代确实被 GC 回收才会 stale；普通 alloc 与
     * 并发提交不再使在途预约失效，因此重试只剩真实 GC 竞态。
     */
    struct ChunkWriteRequest {
        std::string m_strObjectId;   // 请求 ID（staging 目录名）与读回退上下文
        uint32_t m_u32Index = 0;     // 对象内块序号（仅用于复制日志/末块标记）
        std::string m_strChunkId;
        const char *m_pData = nullptr;
        uint64_t m_u64Length = 0;
        uint32_t m_u32PgId = 0;
        std::vector<std::string> m_vReplicas;
        // 首次尝试的预约代际（0 = 由本函数现分配）。用于保留"批量提前分配"的
        // 往返摊薄：writeObjectChunks 一次 alloc 全部块后把值填这里，仅当该预约被
        // 并发超越时才重新分配。
        uint64_t m_u64Reservation = 0;
        // 非空表示本次装配写入要同时落 `object/<id>/chunk/<index>` 的
        // 独立 ChunkRef 记录（与块记录同一条 put_chunk 命令/同一个 apply），供 GC
        // 在 ASSEMBLING 期间把已提交的装配块算作引用。-1 索引表示不写。
        std::string m_strChunkRefObjectId;
        int m_nChunkRefIndex = -1;
        // 非空表示走带代次的装配块登记（put_chunk_v3）：命令携带装配身份，apply 复核
        // "仍为 ASSEMBLING 且 epoch 匹配、期限与租约未过"。空表示普通 put_chunk。
        std::string m_strAssemblyProjectId;
        std::string m_strAssemblyUploadId;
        uint64_t m_u64AssemblyEpoch = 0;
        int64_t m_i64AssemblyNowMs = 0;
        // 分片上传路径：块记录与 OPEN 会话的分片进度在同一 put_upload_part_v2 apply
        // WriteBatch 中提交，避免 GC 在两次提交之间误判块为孤儿。
        std::string m_strUploadProjectId;
        std::string m_strUploadId;
        int m_nUploadPartNumber = -1;
    };
    struct ChunkWriteResult {
        ChunkWriteOutcome m_eOutcome = ChunkWriteOutcome::kOk;
        std::string m_strError;      // kStorageError 时的原因
        uint64_t m_u64Generation = 0;  // 生效的预约代际
        // kAssemblyRejected 时的 apply 拒绝码（assembly_epoch_mismatch / upload_expired / …）。
        std::string m_strRejectCode;
    };
    ChunkWriteResult writeChunkWithReservationRetry(const ChunkWriteRequest &request);
    /**
     * @brief 提交一条 put_chunk 并解析结果，区分「预约已被回收」（业务拒绝，可重试）与其它
     *        失败。
     *
     * `strChunkRefObjectId` 非空且 `nChunkRefIndex` 非负时，随命令携带装配块引用。
     */
    enum class PutChunkCommit { kOk, kStale, kFailed, kAssemblyRejected, kUploadRejected };
    /**
     * @brief `pRequest` 非空且携带装配身份时提交 put_chunk_v3，装配块登记带代次。
     * @param pstrRejectCode 在 `kAssemblyRejected` 时写回 apply 的拒绝码。
     */
    PutChunkCommit commitPutChunk(const ChunkRecord &chunk,
                                  const std::string &strChunkRefObjectId = std::string(),
                                  int nChunkRefIndex = -1,
                                  const ChunkWriteRequest *pRequest = nullptr,
                                  std::string *pstrRejectCode = nullptr);
    /**
     * @brief 把 put_chunk 的 apply 结果字符串分类为 kOk、kStale 或 kFailed 的纯函数。
     *
     * 无副作用，提交路径与回归共用同一判据：只接受结构合法且 ok=true；reservation_stale 才
     * 是 `kStale`；其余（坏 JSON、缺 ok、ok 非布尔、未知码）一律 `kFailed`。
     * @param pstrRejectCode 非空时在 `kAssemblyRejected` 分支写回 apply 的拒绝码。
     */
    static PutChunkCommit parsePutChunkResult(const std::string &strResult,
                                              std::string *pstrRejectCode = nullptr);
    /**
     * @brief 把 release_annotation_lease 的 apply 结果串分类为 204 或 503 的纯函数。
     *
     * 提交路径与回归共用。只接受结构合法且带布尔 ok 的结果：ok=true 与
     * ok=false 加 code=lease_conflict 都是幂等 204，后者表示令牌不匹配或记录已不存在；api.md
     * 明确不得据此释放他人租约，也不新增 403。缺 ok、ok 非布尔、坏 JSON、未知失败码与
     * storage_failure 一律按基础设施失败 503。日志只记故障类别，不记令牌与正文。
     */
    enum class ReleaseAnnotationOutcome { kReleased, kLeaseConflictNoop, kFailure };
    static ReleaseAnnotationOutcome parseReleaseAnnotationResult(const std::string &strResult);
    // 测试钩子：暴露读块分类结果，断言"真损坏=corrupt、读不到=unavailable"。
    friend bool readObjectLocalForTest(DistributedEngine &engine, const ObjectRecord &record,
                                      uint64_t u64Offset, uint64_t u64Length,
                                      std::string &strOut);
    friend int readChunkAnywhereClassifiedForTest(DistributedEngine &engine,
                                                  const std::string &strChunkId,
                                                  uint64_t u64Length, std::string &strOut);
    // 测试钩子：暴露纯解析函数，断言"坏结果不当成功"。
    friend int parsePutChunkResultForTest(const std::string &strResult);
    // 测试钩子：替换释放路径取到的 apply 结果串，确定性断言"结果形状本身
    // 决定 204/503"。真实故障注入只能覆盖"提交未完成/落盘失败"（走 propose 返回空），
    // 覆盖不到"结果不可解析/未知失败码"这一类只在跨版本边界出现的形状。
    friend void setLocalWriteResultForTest(DistributedEngine &engine, bool bOk,
                                          const std::string &strError,
                                          const std::string &strCode);
    friend void clearLocalWriteResultForTest(DistributedEngine &engine);
    friend void setRemoteReadForTest(
        DistributedEngine &engine,
        std::function<std::optional<std::string>(const std::string &, const std::string &,
                                                 uint64_t, uint64_t)> fnRead);
    friend void setPlacementNodesForTest(DistributedEngine &engine,
                                         const std::vector<std::string> &vNodes);
    friend void setBeforePartHashHookForTest(DistributedEngine &engine,
                                            std::function<void()> fnHook);
    friend void setPutPartBeforeProgressHookForTest(DistributedEngine &engine,
                                                   std::function<void()> fnHook);
    // 友谊授予该探针的全部实例化（测试用；模板参数使其"成员不存在"成为替换失败，
    // 而不是硬错误）。
    template <typename TEngine>
    friend bool hasCommitIndexMemberForTest(TEngine &engine);
    friend void setReleaseApplyResultForTest(DistributedEngine &engine,
                                             const std::string &strResult);
    friend void clearReleaseApplyResultForTest(DistributedEngine &engine);
    // 测试钩子：暴露释放结果分类，断言"坏/缺字段/未知码不得当成功"。
    friend int parseReleaseAnnotationResultForTest(const std::string &strResult);
    // 测试钩子：捕获 ticker fail-stop（设置回调替代 _Exit）并直接触发
    // fail-stop 路径，确定性断言"记录后退出"。
    friend void setTickerFailStopHookForTest(DistributedEngine &engine,
                                             std::function<void(const std::string &)> fnHook);
    friend void triggerTickerFailStopForTest(DistributedEngine &engine,
                                             const std::string &strDetail);
    // 状态机里该块的当前代际（修复/重建副本时用作文件标记）；无记录返回 0。
    uint64_t chunkGenerationOf(const std::string &strChunkId);
    // 读取本地块（按对象块列表拼接）。
    bool readObjectLocal(const ObjectRecord &record, uint64_t u64Offset, uint64_t u64Length,
                          std::string &strOut,
                          BlobReadMode eReadMode = BlobReadMode::kNormal);
    /**
     * @brief 单块校验缓存。
     *
     * 本地块经已验证句柄按需读切片，校验与读取是同一 open 句柄，因此内存有界且不留「校验后
     * 文件被替换」的窗口；远端回退时整块驻留内存，受单块上界约束。
     */
    struct ObjectReadCache {
        uint64_t m_u64ChunkIndex = ~uint64_t{0};
        std::shared_ptr<VerifiedChunkReader> m_spLocal;
        std::string m_strRemoteData;  // 非空表示本块走远端回退
    };
    /**
     * @brief 带校验缓存的按范围读取。
     *
     * 每个跨到的块先整块校验，失败则回退到健康副本；kNormal 下可隔离本地坏副本并用
     * 远端内容重建，kNoLocalPersistence 下只读返回、不写本地副本。
     */
    bool readObjectCached(const ObjectRecord &record, uint64_t u64Offset, uint64_t u64Length,
                          ObjectReadCache &cache, std::string &strOut,
                          BlobReadMode eReadMode = BlobReadMode::kNormal);
    bool readBlobFromMetadata(const std::string &strProjectId, const std::string &strBlobId,
                              std::string &strData, uint64_t u64MaxBytes = 0,
                              bool *pbTooLarge = nullptr,
                              BlobReadMode eReadMode = BlobReadMode::kNormal);
    UploadState loadUploadState(const std::string &strProjectId,
                                 const std::string &strUploadId) const;
    /**
     * @brief 把上传会话进度经 Raft 复制，使节点切换后新 Leader 仍看到同一会话状态，不会把已
     *        上传分片当作未上传。
     *
     * 不再整份覆盖：本函数发送字段级合并命令 `merge_upload_session`，只更新允许变化的元数据
     * 字段；`state` 与分片进度分别由 begin_assemble、complete_upload、expire_upload 与
     * put_upload_part 专用命令推进。即使调用方传入 EXPIRED 会话的 COMPLETE 快照，也不会把状态
     * 改回 COMPLETE。
     * @return 是否提交成功。
     */
    bool persistUploadState(const UploadState &state);
    /**
     * @brief 判定 ASSEMBLING 会话是否已超过 ASSEMBLING_TTL。
     *
     * 只能在 apply 之外用于 Leader 维护决策；apply 内用命令携带的 now_ms。
     */
    bool assemblingExpired(const UploadState &state) const;
    /**
     * @brief 提交 begin_assemble 条件命令（OPEN 转 ASSEMBLING）。
     * @return apply 结果 JSON；`std::nullopt` 表示未提交（多数派不可用）。
     */
    std::optional<Json> proposeBeginAssemble(const UploadState &state);
    /** @brief 提交 complete_upload 条件命令（ASSEMBLING 转 COMPLETE，并校验对象已提交）。 */
    std::optional<Json> proposeCompleteUpload(const UploadState &state);
    // ---- cv=3 装配所有权（§6.1–§6.3）：只有这些函数提交 claim、renew、complete_v3 与 migrate ----
    // 租约时长与续期节奏只在 Leader 侧取配置值，随命令写入；apply 不读配置。
    int64_t assemblyLeaseDurationMs() const;
    int64_t assemblyRenewIntervalMs() const;
    int64_t assemblyTtlMs() const;
    /**
     * @brief Leader 生成装配实例标识：node_id 加进程启动时刻。
     *
     * 同一节点的旧实例与新实例也不相同；但权威区分仍是 epoch，owner 只用于诊断与日志。
     */
    std::string assemblyOwnerToken() const;
    /** @brief 提交 claim（expected_epoch CAS）；`std::nullopt` 表示未提交。 */
    std::optional<Json> proposeClaimAssembly(const UploadState &state, uint64_t u64ExpectedEpoch,
                                             const std::string &strOwner);
    std::optional<Json> proposeRenewAssembly(const UploadState &state, uint64_t u64Epoch,
                                             const std::string &strOwner);
    std::optional<Json> proposeCompleteAssembly(const UploadState &state, uint64_t u64Epoch,
                                                const std::string &strOwner);
    /**
     * @brief 装配写入的统一复核（put_chunk_v3 与 put_object_v3 的 apply 共用）。
     *
     * 要求功能标记已启用、会话存在且仍为 ASSEMBLING、epoch 匹配，并用命令时间复核总期限与
     * 租约。
     * @return 空串表示通过；否则返回拒绝码（assembly_not_assembling、assembly_epoch_mismatch、
     *         assembly_lease_expired、upload_expired、session_not_found）。
     */
    std::string checkAssemblyWrite(const UploadState &state, uint64_t u64Epoch, int64_t i64NowMs,
                                   std::string &strMessage) const;
    /**
     * @brief 已提交对象是否与会话一致（同项目、大小、摘要、块引用），只用补完成的判据。
     *
     * 读状态机内的对象记录与装配期登记的临时块引用，不读时钟。
     */
    bool uploadObjectMatches(const UploadState &state, std::string &strWhy) const;
    /** @brief 装配块引用记录（`object/<blob>/chunk/<index>`）是否与对象记录逐块一致。 */
    bool assemblyChunkRefsMatch(const ObjectRecord &record, std::string &strWhy) const;
    /** @brief 对象 ID 是否仍有装配期临时块引用，即该 Blob 属于某个装配会话。 */
    bool hasAssemblyChunkRefs(const std::string &strObjectId);
    /**
     * @brief 会话置 EXPIRED 的批量写：会话记录、装配临时引用与分片反向索引同一 WriteBatch。
     *
     * 索引键只在「该 Blob 没有已提交对象」时删除：已提交对象的索引键是活跃引用，删掉会让点查
     * 判定把活块当孤儿回收。
     */
    void appendUploadExpiredWrites(UploadState state, const std::string &strReason,
                                   std::vector<MetaState::RawWrite> &vWrites);
    /**
     * @brief 强制结束会话（不可恢复的校验失败等）。
     *
     * 经 expire_upload 的 force 分支落盘，理由随会话记录保存；理由只用于诊断，不参与状态机
     * 判定。
     */
    bool forceExpireUpload(const std::string &strProjectId, const std::string &strUploadId,
                           const std::string &strReason);
    /** @brief Leader 侧完整装配流程（cv=3）：claim、装配（含续期）、complete_v3。 */
    EngineResult completeUploadAssembling(const std::string &strProjectId,
                                          const std::string &strUploadId,
                                          const UploadState &state);
    // 以给定 epoch 完成一次装配并推进 COMPLETE（claim 之后与维护接管共用）。
    EngineResult finishAssembly(const std::string &strProjectId, const UploadState &state,
                                uint64_t u64Epoch, const std::string &strOwner);
    // 会话状态到达 COMPLETE 且其 blob 对象已提交（幂等返回 200 的判据）。
    bool uploadBlobCommitted(const UploadState &state) const;
    /**
     * @brief completeUpload 的 CAS 冲突复核。
     *
     * COMPLETE 返回 200 幂等；ASSEMBLING 转轮询等待；EXPIRED 返回 410；OPEN 返回 409 重试。
     * 绝不重复装配。
     */
    EngineResult resolveCompleteConflict(const std::string &strProjectId,
                                         const std::string &strUploadId,
                                         const UploadState &state);
    /** @brief 装配进行中时短轮询等待其收尾，即另一并发 complete 持有 ASSEMBLING。 */
    EngineResult waitForAssemblingOutcome(const std::string &strProjectId,
                                          const std::string &strUploadId,
                                          const UploadState &state);
    /**
     * @brief 装配块引用记录：`object/<blob_id>/chunk/<index>` 的 ChunkRef JSON。
     *
     * 装配逐块提交时与块记录同期写入，供 GC 在 ASSEMBLING 期间把装配块算作引用。
     */
    static std::string encodeAssemblyChunkRef(uint32_t u32Index, const std::string &strChunkId,
                                              uint64_t u64Length);
    /**
     * @brief 追加删除该对象前缀下全部装配块引用记录的写操作。
     *
     * 装配完成或 ASSEMBLING 会话过期后调用，使这些临时引用不再阻止块回收。
     *
     * @param bDeleteIndex 为 true 时同时追加删除对应的反向索引键
     *                     `chunkref/<chunk_id>/o/<seg(object_id)>/<index>`。何时该删取决于对象
     *                     记录是否已提交：索引键按（块, 对象, 序号）唯一，装配期写入的索引键
     *                     与 put_object 为该对象写入的索引键同族；对象已提交时删它们会连活跃
     *                     引用一起删掉，点查判定随即误删活块。因此只有「无已提交对象」的过期
     *                     回收场景才传 true。
     */
    void appendAssemblyChunkRefDeletes(const std::string &strObjectId,
                                       std::vector<MetaState::RawWrite> &vWrites,
                                       bool bDeleteIndex) const;
    /**
     * @brief 追加删除该会话全部分片反向索引键的写操作，键为
     *        `chunkref/<sha>/s/<seg(project)>/<seg(upload)>/<number>`。
     *
     * 会话转 COMPLETE 或 EXPIRED 后其分片不再被会话保护，索引必须同批清除，否则点查判定会
     * 永久挡住这些块的回收。
     */
    void appendSessionChunkRefIndexDeletes(const UploadState &state,
                                           std::vector<MetaState::RawWrite> &vWrites) const;
    /**
     * @brief 追加写该会话全部分片反向索引键的写操作；会话仍为 OPEN 或 ASSEMBLING 时其分片是
     *        引用来源。
     *
     * 三条写会话的路径（put_upload、put_upload_part、merge_upload_session）都必须调用，且与
     * 主记录同一 WriteBatch。索引未启用时为空操作。
     */
    void appendSessionChunkRefIndexWrites(const UploadState &state,
                                          std::vector<MetaState::RawWrite> &vWrites) const;
    /**
     * @brief 对象内嵌块引用的反向索引删除，purge_object 与对象记录删除同批。
     *
     * 索引未启用时返回空：标记门控，未启用即无索引键可删。
     */
    std::vector<MetaState::RawWrite> objectChunkRefIndexDeletes(const ObjectRecord &record) const;
    /**
     * @brief 反向索引功能标记是否已启用；apply 内读状态机键，确定性。
     *
     * 派生写规则用 chunkRefIndexWriteEnabled：v1 或 v2 任一启用即维护索引键。
     */
    bool chunkRefIndexEnabled() const;
    bool chunkRefIndexWriteEnabled() const;
    /**
     * @brief 判断某 owner 当前位置是否仍声明该引用（§4.1）。
     *
     * 索引核对阶段的按 owner 反查与 repair_chunk_refs_v2 在 apply 内复核命令携带的预期主引用
     * 必须用同一判据；否则「扫描时有效、apply 时已被 purge」的窗口会写出孤立索引。
     */
    bool ownerStillDeclaresChunkRef(const std::string &strOwnerKind, const std::string &strObjectId,
                                    const std::string &strProjectId, const std::string &strUploadId,
                                    uint32_t u32Index, const std::string &strChunkId,
                                    bool *pbOk) const;
    std::string packUploadState(const UploadState &state) const;
    UploadState unpackUploadState(const std::string &strJson) const;
    bool lastPartBytes(const UploadState &state, uint64_t u64Size, uint64_t u64PartSize,
                        uint64_t &u64Out) const;
    /**
     * @brief 跨节点读块结果分类。
     *
     * 装配读取必须区分「内容真损坏」与「这次读不到（副本不可达、未就绪、IO 错误）」：前者
     * 422 checksum_mismatch，后者是可重试的 503 service_unavailable。有不可达副本可能补救时
     * 不得谎报损坏。
     */
    enum class ChunkReadStatus {
        kOk,          // 取到内容且（整块读时）摘要匹配
        kCorrupt,     // 已取得声明长度内容并证明摘要不匹配（真损坏）
        kUnavailable, // 连接失败/超时/副本缺失/IO 错误等——无可用完整副本，可重试
    };
    /**
     * @brief 跨节点读块：先本地，再按该块所属 PG 的副本列表回退；分片按对象副本组复制，任一
     *        副本可读。
     * @param strOut [out] 仅在 `kOk` 时有效。
     */
    ChunkReadStatus readChunkAnywhereClassified(const std::string &strChunkId,
                                                uint64_t u64Offset, uint64_t u64Length,
                                                std::string &strOut) const;
    /**
     * @brief 流式装配上传对象：逐块落盘、复制与提交，并增量计算整文件 SHA-256，内存有界。
     *
     * 启用 resumable_upload_assembly 后，块提交与对象提交都走带代次的命令（put_chunk_v3 与
     * put_object_v3），装配期间按配置节奏续期租约；续期或 epoch 复核失败即停止本代装配者，由
     * 下一代接管，不通过普通 merge 命令硬退 OPEN。
     */
    EngineResult assembleUploadToObject(const std::string &strProjectId,
                                        const UploadState &state, uint64_t u64Epoch,
                                        const std::string &strOwner);
    /**
     * @brief 装配期间按节奏续期，失败必须停止装配。
     *
     * 拒绝码只来自已知的 apply 结果；提交不可用或结果未知时码为空，不能推断为租约失效。
     */
    bool renewAssemblyIfDue(const std::string &strProjectId, const UploadState &state,
                            uint64_t u64Epoch, const std::string &strOwner,
                            int64_t &i64LastRenewMs, bool bForce = false,
                            std::string *pstrRejectCode = nullptr);
    /**
     * @brief 对象分块：把整段数据切为 256 MiB 块。
     *
     * 仅用于已在小内存中的小对象，如标注 JSONL；大文件上传走 assembleUploadToObject 的流式
     * 路径。
     */
    EngineResult writeObjectChunks(const std::string &strProjectId,
                                   const std::string &strObjectId,
                                   const std::string &strSha256, const std::string &strData);

    EngineResult packageResponse(const std::string &strProjectId,
                                 const std::string &strPackageId) const;
    // 版本记录 JSON（对齐既有 HTTP 契约字段）。
    std::string versionJson(const std::string &strProjectId, const std::string &strVersionJson,
                             uint64_t u64Version) const;

    void storageMetricsLoop();
    std::string applyTopologyCommand(uint64_t u64Index, const std::string &strOp, const Json &js);
    void advancePlacementMigration(int nLimit);
    bool placementBeginAllowed(const Json &jsCommand);
    std::optional<RepairClaimResult> onClaimRepairTaskResumable(
        uint32_t u32PgId, const std::string &strChunkId, uint64_t u64Generation,
        const std::string &strSourceNode, const std::string &strRequesterNodeId) override;
    std::optional<RepairProgressResult> onReportRepairCheckpoint(
        const std::string &strTaskId, bool bSuccess, const std::string &strDetail,
        const std::string &strRequesterNodeId, uint64_t u64CompletedBytes,
        uint64_t u64LeaseEpoch, bool bProgressOnly) override;
    bool executeRepairTransfer(const RepairClaimResult &claim, const ChunkRecord &chunk,
                               const std::string &strLeader);
    Json placementState() const;
    void advancePlacementRetirement(int nLimit);
    /**
     * @brief 自动 Placement（P3）：仅在 Leader 维护线程调用。
     *
     * - budget=0 时直接返回（默认关闭，手动迁移不受影响）。
     * - IDLE/COMPLETE 时采集全体已提交 voter 的容量样本，选目标并经 CV44 begin 进入
     *   PLANNING；PLANNING 时在权威写暂停下完整扫描 committed 块、重新采样并校验投影，
     *   再经 CV44 start/abort 结束规划。所有失败 fail-closed 到 abort，不把未验证的
     *   计划投入 RUNNING。
     */
    void advanceAutoPlacement();
    /**
     * @brief 在同一把 Raft 锁内捕获自动尝试的起始身份。
     *
     * 返回当前 Leader 任期、领导代际、已提交配置索引与 voter 集。要求本节点是 Leader、
     * 无在途配置、无快照安装。conf_index=0 对已播种配置是合法值。
     */
    bool captureAutoPlacementOrigin(uint64_t &u64Term, uint64_t &u64LeaderEpoch,
                                    uint64_t &u64ConfIndex,
                                    std::vector<std::string> &vVoters,
                                    std::string &strReason) const;
    /**
     * @brief 自动 Placement 状态转移的权威 append 前守卫。
     *
     * 必须在 `m_mtxTopologyControl` 内、与成员变更相同的顺序下调用。它把命令里的
     * leader_term/leader_epoch/conf_index 与 Raft 锁内一次采样的实际值核对，并按 op
     * 复核持久化 PLANNING/IDLE 身份（attempt/epoch/plan_seq/目标）。apply 侧不读 Raft。
     */
    bool placementAutoTransitionAllowed(const Json &jsCommand, std::string &strReason) const;
    /**
     * @brief 自动 Placement 的一次容量采集（<=5s 窗口）与目标选择。
     *
     * 生产路径通过 Membership 扩展字段逐个查询已提交 voter，并用单调时钟给每个响应盖
     * 接收时刻；测试缝可替换单节点样本。返回的样本交给纯判定函数；缺样本/身份不符/
     * 过期/无效一律由判定函数 fail-closed。
     */
    bool collectAutoPlacementCapacity(const std::vector<std::string> &vVoters,
                                      std::vector<CapacitySample> &vSamples,
                                      int64_t &i64PhaseStartMs, int64_t &i64PhaseEndMs,
                                      std::string &strReason);
    /**
     * @brief 在 PLANNING 下完整、有界地扫描 committed 块并计算各目标峰值新增字节。
     *
     * worker 会重写目标 PG 的每个副本，因此对每个目标各计一次块长（缺失=新增，已存在
     * =临时覆盖峰值），不把已记录副本当成免费。扫描错误、无法解析、PG 非法、replica
     * 重复、投影溢出或超过安全块数上限都返回 false。删除在扫描期间只会减少投影。
     */
    bool scanAutoPlacementPeak(const std::vector<std::string> &vTargets,
                               std::map<std::string, uint64_t> &mapPeak,
                               uint64_t &u64ScannedChunks, std::string &strReason);
    /** @brief 依据持久化自动状态懒创建/复用独立限速器；手动迁移不经过这里。 */
    RateLimiter *autoPlacementLimiter(const Json &jsState);
    /** @brief 自动尝试结束（COMPLETE/abort/禁用）时释放独立限速器。 */
    void resetAutoPlacementLimiter();
    ReplicaDeleteStatus onRetirePlacementReplica(const std::string &strChunkId, uint64_t u64Generation,
                                                 uint64_t u64PlacementEpoch) override;
    std::optional<uint64_t> changeMembershipLocked(
        const std::vector<std::string> &vVoters,
        const std::vector<std::string> &vLearners, std::string &strError,
        const RaftNode::MembershipReplacementGuard *pReplacement,
        const uint64_t *pExpectedConfIndex = nullptr,
        const RaftNode::MembershipHandoffMeta *pHandoff = nullptr);
    std::mutex m_mtxTopologyControl;
    std::string m_strPlacementRetireCursor;
    EngineResult sampleStorageMetrics();
    std::mutex m_mtxStorageMetrics;
    EngineResult m_resStorageMetrics{200, {{"staging_bytes", nullptr}, {"staging_files", nullptr}}};
    int64_t m_i64StorageMetricsSampleSteadyMs = 0;
    std::thread m_threadStorageMetrics;
    std::mutex m_mtxOrphanScan;
    std::string m_strOrphanScanCursor;
    // 项目概览缓存：包总数与转换状态分开缓存，避免转换任务频繁变更时反复扫包。
    // 包总数 TTL 5min（发布/删除时失效）；转换计数 TTL 15s（状态变更时失效）。
    std::mutex m_mtxProjectSummary;
    std::map<std::string, std::pair<int64_t, int64_t>> m_mapPackageTotal;
    std::map<std::string, std::pair<Json, int64_t>> m_mapConversionCounts;
    void invalidatePackageTotal(const std::string &strProjectId);
    void invalidateConversionCounts(const std::string &strProjectId);

    EngineComponents m_components;
    Config m_config;
    // 启动期激活策略：仅私有构造的测试夹具可置为 kRetainedOnlyFixture；常量成员在构造后不可变。
    const ActivationStartupMode m_eActivationStartupMode = ActivationStartupMode::kDisabled;
    std::unique_ptr<ChunkStore> m_store;
    std::unique_ptr<Placement> m_placement;
    std::unique_ptr<MetaState> m_meta;
    // 节点间 Raft 传输（由 RPC 层注入）；空 = 单节点。
    RaftTransport *m_pRaftTransport = nullptr;
    // 节点间 RPC：客户端传输与服务端监听（多节点时非空）。
    std::unique_ptr<NodeRpcTransport> m_upRpcTransport;
    std::unique_ptr<NodeRpcServer> m_upRpcServer;
    std::unique_ptr<RaftNode> m_raft;
    QcWorkerHeartbeatFence m_qcWorkerHeartbeatFence;
    /**
     * @brief CLUSTER_NODES 与持久化 conf 不一致时只告警一次，避免 Membership 轮询把同一现场
     *        反复写入日志。
     */
    std::atomic<bool> m_bMembershipDriftLogged{false};
    // 测试缝（确定性交错）：单块写入"复核后、提交前"触发一次。生产为空。
    std::function<void()> m_fnTestChunkWriteBeforeCommit;
    // 确定性测试缝：发布首次缓存未命中/读完草稿后交错另一同键请求。生产为空。
    std::function<void(const std::string &)> m_fnTestPublishAfterRead;
    // 确定性交错：版本门控与拓扑锁内、Raft propose 前触发。生产为空。
    std::function<void()> m_fnTestBeforeVersionedPropose;
    friend void setBeforeVersionedProposeHookForTest(DistributedEngine &engine,
                                                     std::function<void()> fnHook);
    // 测试缝：completeUpload 在 begin_assemble 成功之后、装配之前触发一次。
    // 用于确定性复现"装配耗时超过 GC 宽限（此窗口内跑 reclaimOrphans）"与"两次并发
    // complete"的交错。生产为空。
    std::function<void()> m_fnTestCompleteBeforeAssemble;
    // 测试缝：对象提交（put_object / put_object_v3）已提交、complete 之前触发一次。
    // 用于确定性复现"对象提交后、完成前崩溃"这一边界（§6.4）。生产为空。
    std::function<void()> m_fnTestAssemblyAfterObjectCommit;
    // 测试缝：装配已推进 COMPLETE、响应尚未返回时触发一次（复现"完成已 apply 但响应丢失"）。
    std::function<void()> m_fnTestAssemblyAfterComplete;
    // 进程启动时刻（装配者标识的组成部分；诊断用，不参与任何裁决）。
    int64_t m_i64EngineBootMs = 0;
    // 装配维护扫描的内存可推进游标（会话键）：每轮从游标之后继续，到末尾回绕。
    // 只由 Leader 的维护线程（或单线程测试）推进；m_mtxAssemblyScan 保护。
    std::string m_strAssemblyScanCursor;
    mutable std::mutex m_mtxAssemblyScan;
    // 修复/迁移后台带宽限速（§6/§9）：字节/秒，0=不限速。
    std::unique_ptr<RateLimiter> m_upRepairLimiter;
    // 自动 Placement 的独立限速器：由 CV44 start 持久化的生效带宽懒创建。手动迁移仍然
    // 只使用 m_upRepairLimiter；两者互不覆盖。COMPLETE/abort 后释放；换 Leader/重启时
    // 由持久化状态重建，不重置生效带宽语义。
    std::unique_ptr<RateLimiter> m_upAutoPlacementLimiter;
    uint64_t m_u64AutoPlacementLimiterCapBytesPerSec = 0;
    bool m_bAutoPlacementLimiterInitialized = false;
    std::mutex m_mtxAutoPlacementLimiter;
    // Leader 维护循环的自动尝试节流（只影响重试频率，不构成规划状态）。
    int64_t m_i64NextAutoPlacementAttemptMs = 0;
    // ---- 命令版本与滚动升级 ----
    // apply 已因未知命令/版本不匹配停止（fail-stop）。置位后 applyCommitted 短路、
    // ready() 失败、sp_apply_halted=1；绝不自动跳过或清除（无自动恢复路径）。
    std::atomic<bool> m_bApplyHalted{false};
    mutable std::mutex m_mtxApplyHalt;
    std::string m_strApplyHaltedOp;    // 致停命令的 op（空 = 命令无法解析）
    uint64_t m_u64ApplyHaltedIndex = 0;  // 致停命令的 Raft 日志索引（诊断用）
    // peer → 其上报的命令版本（Membership RPC）。缺失的 peer 按基线（最低）处理。
    // 由 m_mtxPeerVersions 保护；单节点时恒为空（无门控）。
    mutable std::mutex m_mtxPeerVersions;
    std::map<std::string, uint64_t> m_mapPeerCommandVersions;
    // ---- 引导命令队列消费 ----
    // 队列消费状态（仅 ticker 线程访问，无锁；链式退避与告警计数）。m_i64AdminQueueBackoffUntilMs
    // 为 steady_clock 毫秒时刻，未到时直接返回；m_nAdminQueueFailStreak 为连续失败次数
    // （成功即清零），退避上限 kAdminQueueMaxBackoffMs。
    int64_t m_i64AdminQueueBackoffUntilMs = 0;
    int m_nAdminQueueFailStreak = 0;
    // 最近一次成功提交的队列项序号（进展判据）与最老待办年龄（诊断）。
    uint64_t m_u64AdminQueueLastDrainedSeq = 0;
    // ---- 队列 blocked 与异常状态 ----
    // 消费严格按序，因此同一时刻最多一条被卡住的条目。ticker 线程写、HTTP 线程（readiness）读，
    // 故用互斥锁保护这一对快照。m_strAdminQueueBlockedDetail 是已脱敏、长度有界的可读诊断，
    // readiness 直接输出，不持有命令原文。
    mutable std::mutex m_mtxAdminQueueBlocked;
    uint64_t m_u64AdminQueueBlockedSeq = 0;
    std::string m_strAdminQueueBlockedDetail;
    // 当前条目的提交尝试次数（诊断字段 attempts）。跨条目/成功即清零；重启从已落盘诊断
    // 恢复旧值——它是"这条命令被自动重试过几次"的证据，不是重试开关。
    uint64_t m_u64AdminQueueAttemptSeq = 0;
    int m_nAdminQueueAttempts = 0;
    /**
     * @brief 测试缝：暂停 ticker 线程的队列消费。
     *
     * 使测试能在无竞态下断言「队列非空即 ready 未就绪」与「pending 安装期间暂停消费」。生产
     * 恒为 false。
     */
    std::atomic<bool> m_bTestPauseAdminQueueDrain{false};
    std::atomic<bool> m_bRunning{false};
    std::thread m_threadTicker;
    std::thread m_threadLineageImport;
    std::mutex m_mtxLineageImport;
    std::condition_variable m_cvLineageImport;
    // 仅 lineageImportLoop 线程读写：generation 维护扫描的轮转游标。
    std::string m_strLineageMaintenanceAfterKey;
    std::string m_strQuotaReconcileAfterKey;
    // 仅 lineageImportLoop 线程读写：CV46 投影维护任务（REBUILD/RETIRE）扫描游标。
    std::string m_strLineageProjectionSweepAfterKey;
    // 仅 lineage review sweep 线程读写：复核队列扫描的轮转游标，避免前三个未决项目
    // 永久占满名额、饿死后续项目。
    std::string m_strLineageReviewSweepAfterKey;
    // 仅 lineage outbox sweep 线程读写：待投影 outbox 扫描的轮转游标（与 review 分离）。
    std::string m_strLineageOutboxSweepAfterKey;
    std::thread m_threadAssemblyRecovery;
    std::atomic<bool> m_bAssemblyRecoveryRunning{false};
    /**
     * @brief 装配在途量：在途装配会话数与「会话声明大小之和」，是内存占用上界口径，不是 RSS。
     *
     * 用原子计数：装配路径每写一块都会更新，互斥锁会成为新的争用点。collectMetrics 与装配
     * RAII 都会发布这两个 gauge。
     */
    std::atomic<int64_t> m_nAssemblyInflight{0};
    std::atomic<uint64_t> m_u64AssemblyBytes{0};
    // 周期 scrub 线程：独立于维护主循环，避免整块 SHA 阻塞 tick。
    std::thread m_threadScrub;
    std::unique_ptr<RateLimiter> m_upScrubLimiter;
    // scrub 内存游标（仅 scrub 线程访问，无锁）：上一页最后校验的 chunk_id，空表示从头。
    // 重启即从头扫描（设计允许：不建全量队列、不持久化游标）。
    // m_mtxScrubCursor 保护游标，使后台 scrub 线程与测试同步驱动不产生数据竞争。
    std::string m_strScrubAfterChunkId;
    mutable std::mutex m_mtxScrubCursor;
    /**
     * @brief 反向索引审计与回填的本地游标（§4.1），只由 Leader 上的维护轮推进。
     *
     * - 当前唯一调用方（main.cpp 的维护线程）是串行的，但游标是新增的可变本地状态，将来可能
     *   由运维入口触发；用互斥锁保证同一时刻只有一轮在推进。两轮各自按旧游标提交会造成重复
     *   补偿，游标读写本身也不是原子的。
     * - 它不是复制的完成证据：角色变化、重启、安装快照或回填代次变化都会整条作废，从头重扫
     *   （见 auditChunkRefs）。
     */
    ChunkRefAuditCursor m_auditCursor;
    mutable std::mutex m_mtxAuditCursor;
    /**
     * @brief 存量墓碑回填的本地游标与核对结论。
     *
     * 游标不进状态机、不随快照迁移：换 Leader 或重启后从头重扫（回填按完整值 CAS，幂等）。
     * 核对结论只用于观测与告警，绝不参与任何 apply 判据。
     */
    std::string m_strChunkGcBackfillCursor;
    /**
     * @brief 核对结论用一把短锁。
     *
     * collectMetrics 每次抓取都要读它，不能与被提交中的整轮回填（可能含一次 Raft 提交）共用
     * 同一把锁。
     */
    mutable std::mutex m_mtxChunkGcBackfillMetrics;
    uint64_t m_u64ChunkGcBackfillRemaining = 0;
    uint64_t m_u64ChunkGcBackfillUnrepresentable = 0;
    bool m_bChunkGcBackfillReconciled = false;
    mutable std::mutex m_mtxChunkGcBackfill;
    // 测试缝（回填交错点）：回填在读出一页之后、提交之前回调一次；完成命令在收齐确认之后、
    // 提交之前回调一次。生产恒为空。
    std::function<void()> m_fnChunkGcBackfillAfterPageReadForTest;
    std::function<bool()> m_fnChunkGcBeforeCompleteCommitForTest;
    // 测试缝（§4.1）：把"单页累计读取字节"预算压到极小，用于验证"单条记录本身就
    // 超过预算"时游标仍能前进（大对象/大会话必须能分段，不得停在同一键上）。0 = 用常量。
    uint64_t m_u64TestChunkRefPageMaxBytes = 0;
    /**
     * @brief 测试缝：把本节点自报的命令版本下调，只允许下调。
     *
     * 用于在单进程单测里构造「集群内存在只会旧版本的成员」这一拓扑；0 表示不覆盖、用真实
     * 能力。多进程 smoke 走编译期门控的 `SP_REPORT_COMMAND_VERSION` 环境变量（failpoint
     * 构建），两者语义一致：只允许下调，命中即 fail-closed。
     */
    uint64_t m_u64TestCommandVersionReport = 0;
    // 测试缝：登录失败结果命令的提交次数。用于钉住"未知用户/口令错误/禁用/
    // 锁定四类失败各提交一次失败结果命令"——状态机条件无操作会让提交与否不可观测。生产
    // 只增计数，无行为影响。
    std::atomic<uint64_t> m_u64TestLoginFailureSubmits{0};
    // 测试缝：捕获 ticker 的 fail-stop 而非真的 _Exit（生产为空）。
    std::function<void(const std::string &)> m_fnTestFailStop;
    // 测试缝：释放路径的 apply 结果覆盖（空 = 走真实 Raft 提交；生产恒为空）。
    std::optional<std::string> m_optTestReleaseApplyResult;
    // 测试缝：覆盖主副本本地写入结果，用于确定性断言"容量分类按错误码、
    // 不按中文错误串"。生产恒为空（走真实 ChunkStore 写入）。
    std::optional<ChunkIoResult> m_optTestLocalWriteResult;
    // 测试缝：putPart 的摘要计算之前触发一次，供"哈希时刻活内存"断言
    // （验证不构造等长副本）。生产恒为空。
    std::function<void()> m_fnTestBeforePartHash;
    std::function<void()> m_fnTestPutPartBeforeProgress;
    // 测试缝：远程读块替代（生产为空 → 走 m_upRpcTransport）。用于确定性
    // 构造"多副本中一个损坏、另一个不可达"的分类现场，不依赖真实多节点。
    std::function<std::optional<std::string>(const std::string &, const std::string &, uint64_t,
                                             uint64_t)>
        m_fnTestRemoteRead;
    /**
     * @brief 测试缝：替换某节点的容量样本（生产为空 → 走真实 Membership 采样）。
     *
     * 只用于单元测试确定性构造 eligible/stale/missing/identity 场景；生产没有任何可由
     * 调用方写入的容量指标端点或 RPC 参数。
     */
    std::function<std::optional<MembershipCapacitySample>(const std::string &)>
        m_fnTestCapacitySample;
    /**
     * @brief 测试缝：扫描开始后把某节点的可用量压低，验证 post-scan 重采样生效。
     *
     * 仅注入构建读取 `SP_TEST_PLACEMENT_INFLATE_DURING_SCAN_NODE` 时置位；生产恒 false。
     */
    bool m_bTestInflateCapacityAfterScan = false;
    std::string m_strTestInflateCapacityNode;
    // 这里不保留提交索引镜像：它只被 commit 的两处写赋值、无任何读取，多线程无同步写入是
    // 冗余脏状态。权威提交索引在 RaftNode 与 MetaState，各自同步维护。
    mutable std::mutex m_mtx;

    // 幂等清扫续扫游标（§5.2.3）：内存态，Leader 侧维护，Leader 变更即自然重置。
    //
    // - 清扫是尽力而为任务：重置的最坏结果就是从头上重扫，等于今天的行为，不值得走 Raft
    //   持久化。
    // - m_strSweepIdempotencyAfterKey 是上一轮最后扫到的键（排他起点），空表示从头；由
    //   m_mtxSweepCursor 保护。
    mutable std::mutex m_mtxSweepCursor;
    std::string m_strSweepIdempotencyAfterKey;
    // 管理记录保留期回收的续扫游标（同上，内存、Leader 侧）：两族各自一条，键序推进，
    // 一轮只扫有界条数。游标在"提交失败"时不推进——下一轮重试同一批，避免静默漏回收。
    std::string m_strSweepAdminOpAfterKey;
    std::string m_strSweepAdminAuditAfterKey;
    // AI 任务过期维护游标（内存、Leader 侧，m_mtxSweepCursor 保护）：
    // - 激活游标沿 ai/activation/ 单页推进；当前项目未扫尽时保留项目与任务游标，
    //   下一轮继续同一项目，避免每个 tick 都从项目任务前缀头重扫。
    std::string m_strAiTaskExpireActivationAfterKey;
    std::string m_strAiTaskExpireActivationKey;
    std::string m_strAiTaskExpireProjectId;
    std::string m_strAiTaskExpireTaskAfterKey;
    // 在途上传：完成上传的合并由后台线程在锁外执行，避免阻塞 Raft 心跳。
    std::vector<std::string> m_vPendingUploads;
};

}  // namespace engine
}  // namespace sp
