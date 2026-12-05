#pragma once

/**
 * @file storage_engine.h
 * @brief 存储引擎接口：网关唯一依赖的门面。
 *
 * Gateway 只依赖本接口；实现为 DistributedEngine（Raft + RocksDB + ChunkStore）。方法返回
 * Json，字段与 HTTP 契约一致。路径、状态码、鉴权头、分页与幂等语义是客户端依赖的契约：
 * 实现可以变，这些不得让 SDK 与 Web UI 感知到差异（兼容层见 `docs/store-design.md` §7）。
 *
 * 约束：
 *   - 按领域拆为五个窄接口（生命周期、对象与上传、数据包与版本、时间标注、在线管理），
 *     StorageEngine 聚合继承，既有调用方无需改动。
 *   - 方法签名、错误码与线程模型保持不变。
 */

#include <cstdint>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/config.h"
#include "common/jsonutil.h"
#include "common/stream.h"

namespace sp {
namespace engine {

/** @brief 引擎操作结果：状态码与 JSON 响应，与 HTTP 契约同构，网关直接映射。 */
struct EngineResult {
    EngineResult() = default;
    EngineResult(int nStatus, Json jsBody)
        : m_nStatus(nStatus), m_jsBody(std::move(jsBody)) {}

    int m_nStatus = 200;
    Json m_jsBody = Json::object();
    // 非 JSON 正文（如 blob 读取的原始字节）。有值时网关直接写出该字节串，不再序列化
    // m_jsBody。
    //
    // - 二进制内容不能塞进响应头：含 CRLF 会撕裂报文。
    // - HEAD 请求也要带上完整正文：Content-Length 必须反映资源真实长度，否则 SDK 会把
    //   HEAD 的 0 当作期望长度，下载校验必然失败。
    std::optional<std::string> m_optBody;
    // 分块流式正文（blob 读取）：按块从引擎取字节，整段内容不入内存。
    // 与 m_optBody 互斥；网关据此设置逐块写出器（大小已知时同时给 u64Length）。
    std::shared_ptr<ChunkedBody> m_spChunked;
    std::optional<uint64_t> m_optChunkedLength;
    // HEAD：与 GET 相同响应头但不下发正文。
    bool m_bHeadOnly = false;
    // 附加响应头（ETag/Content-Range/Accept-Ranges 等）。用列表而非单值：
    // blob 响应需同时带多个头。
    std::vector<std::pair<std::string, std::string>> m_vHeaders;
};

// 检索参数（与既有 API 一致）。
struct PackageQuery {
    std::optional<std::string> m_optDevice;
    std::optional<std::string> m_optTask;
    std::optional<std::string> m_optFrom;
    std::optional<std::string> m_optTo;
    std::map<std::string, std::string> m_mapTags;
    int m_nLimit = 50;
    std::optional<std::string> m_optCursor;
    // 仅首页、无过滤条件时允许请求项目级包总数（列表分页本身只返回当前页）。
    bool m_bIncludeTotal = false;
};

// ---- 生命周期与运维 ----
class IEngineLifecycle {
public:
    virtual ~IEngineLifecycle() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;
    virtual bool ready(std::string &strDetail) = 0;
    // 本节点是否仍是集群投票成员（单节点或未装配 Raft 时为 true）。
    //
    // API 层据此把写请求映射为终态 503 node_not_member：被移除的节点既非 Leader 也无已知
    // Leader，认证阶段的引擎读（webSession 的新鲜度检查）会先失败成可重试的
    // service_unavailable，客户端于是把终态当瞬时故障反复退避。终态判定必须早于那条读
    // 路径。
    virtual bool isClusterVoter() const { return true; }
    virtual std::string backendName() const = 0;

    // 令牌鉴权（接入层前置；项目令牌 → 项目/写权限/指纹）。
    virtual EngineResult authenticate(const std::string &strToken, bool bRequireWrite) = 0;

    virtual EngineResult collectMetrics() = 0;
    virtual int recoverExpiredLeases(int nLimit) = 0;
    virtual int purgeDeletedVersions(int nLimit) = 0;
    virtual int reclaimOrphans(int nLimit) = 0;
    // 过期限流记录回收：删除窗口早已过期的 login-attempt 记录（经 Raft）。返回删除条数。
    virtual int sweepLoginAttempts(int nLimit) = 0;
    // 过期幂等记录回收（api.md 幂等约定）：删除超过 IDEMPOTENCY_TTL_SECONDS 的记录（经 Raft）。
    virtual int sweepIdempotency(int nLimit) = 0;
    // 回收已过期/已撤销的 Web 会话（§8）：避免状态机与快照被死会话永久撑大。
    virtual int sweepWebSessions(int nLimit) = 0;
    // 管理记录保留期回收（§5.9.4 遗留），两者都在 Leader 门控、有界批、经 Raft 提交。
    //
    // - adminop/ 去重记录：只按 Raft 日志压缩边界回收（记录 apply_index + 安全余量 <=
    //   快照 lastIncludedIndex），不按时间过期，时间不参与判定。
    // - admin_audit/ 审计：按显式 ADMIN_AUDIT_RETENTION_DAYS 回收，<= 0 表示不回收。
    virtual int reclaimAdminOpRecords(int nLimit) = 0;
    virtual int pruneAdminAuditRecords(int nLimit) = 0;
    // 修复巡检（§6.3）：本节点应持有但本地缺失的块，从健康副本拉回；
    // 返回修复的块数。单节点后端为无操作。
    virtual int repairMissingReplicas(int nLimit) = 0;
    // 反向索引审计与回填：Leader 门控、有界批量，抽样重建期望索引键集并与实际对比。
    //
    // - 缺失立即补写（经 Raft）；多余只告警并保留。
    // - 标记启用后首轮完成全量对账并置"回填完成"。
    // - 返回本轮补写的索引条数；未启用索引时为无操作返回 0。
    virtual int auditChunkRefs(int nLimit) = 0;
    // 快照维护：按阈值生成快照并压缩日志；落后节点由复制循环
    // 经 InstallSnapshot 追赶。返回是否生成了新快照。
    virtual bool maybeSnapshot() = 0;
    virtual void recoverAssembling(int nLimit) = 0;
    virtual void expireStaleUploads(int nLimit) = 0;
    virtual void cleanupTemporaryDirs(int nLimit) = 0;
};

// ---- 对象/上传/Blob ----
class IObjectStore {
public:
    virtual ~IObjectStore() = default;

    // ---- 上传会话 ----
    // strFilename 是展示用原始文件名：可为空，不参与幂等指纹，不参与内容寻址。会话记录
    // 持久化它供 GET /v1/uploads 列表回显；服务端不据此拼本地路径。
    virtual EngineResult createUpload(const std::string &strProjectId, uint64_t u64Size,
                                      const std::string &strSha256, const std::string &strFilename,
                                      const std::string &strUploadedById,
                                      const std::string &strUploadedByName,
                                      const std::string &strIdempotencyKey) = 0;
    virtual EngineResult getUpload(const std::string &strProjectId,
                                   const std::string &strUploadId) = 0;
    // 项目内上传会话列表（只读，读本节点已提交状态机）：按创建时间倒序、游标分页。
    // strState 为空表示不过滤；否则只接受 OPEN/ASSEMBLING/COMPLETE/EXPIRED。
    virtual EngineResult listUploads(const std::string &strProjectId, int nLimit,
                                     const std::string &strCursor,
                                     const std::string &strState) = 0;
    virtual EngineResult putPart(const std::string &strProjectId, const std::string &strUploadId,
                                 int nPartNumber, const char *pData, uint64_t u64Length,
                                 const std::string &strDeclaredSha256) = 0;
    // 流式接入入口：网关只提供顺序读取回调，不持有整片请求正文。引擎负责在自己的
    // 存储边界内完成校验、持久化与复制；回调返回 0 表示正文结束。
    virtual EngineResult putPartStream(const std::string &strProjectId,
                                       const std::string &strUploadId, int nPartNumber,
                                       uint64_t u64Length,
                                       const std::function<size_t(char *, size_t)> &fnRead,
                                       const std::string &strDeclaredSha256) = 0;
    virtual EngineResult completeUpload(const std::string &strProjectId,
                                        const std::string &strUploadId) = 0;
    // 删除上传记录：只允许未并入数据包的 Blob（已归属的返回 409 blob_owned）。
    virtual EngineResult deleteUpload(const std::string &strProjectId,
                                      const std::string &strUploadId) = 0;

    // ---- Blob ----
    virtual EngineResult readBlob(const std::string &strProjectId, const std::string &strBlobId,
                                  const std::string &strRangeHeader,
                                  const std::string &strIfNoneMatch,
                                  const std::string &strIfRange, bool bHead) = 0;
};

// ---- 数据包、版本与转换任务 ----
class IPackageStore {
public:
    virtual ~IPackageStore() = default;

    // ---- 数据包与版本 ----
    virtual EngineResult createPackage(const std::string &strProjectId,
                                       const std::string &strIdempotencyKey) = 0;
    virtual EngineResult createVersion(const std::string &strProjectId,
                                       const std::string &strPackageId,
                                       const std::string &strIdempotencyKey,
                                       int nExpectedParentVersion,
                                       const std::optional<Json> &optSource,
                                       const std::string &strNote) = 0;
    virtual EngineResult setManifest(const std::string &strProjectId,
                                     const std::string &strPackageId, int nVersion,
                                     const Json &jsManifest) = 0;
    virtual EngineResult publishVersion(const std::string &strProjectId,
                                        const std::string &strPackageId, int nVersion,
                                        const std::string &strManifestDigest,
                                        const std::string &strIdempotencyKey) = 0;
    // 线上反馈 FULL raw 的复制预留/旧包接管；默认 501，DistributedEngine 覆盖。
    virtual EngineResult reserveFeedbackRaw(const std::string &strProjectId,
                                            const Json &jsRequest,
                                            const std::string &strIdempotencyKey) {
        (void)strProjectId;
        (void)jsRequest;
        (void)strIdempotencyKey;
        return {501, {{"error", {{"code", "not_implemented"},
                                 {"message", "反馈预留未实现"}}}}};
    }
    virtual EngineResult getVersion(const std::string &strProjectId,
                                    const std::string &strPackageId, int nVersion) = 0;
    virtual EngineResult listVersions(const std::string &strProjectId,
                                      const std::string &strPackageId, int nLimit,
                                      const std::string &strCursor, bool bCanWrite) = 0;
    virtual EngineResult deleteVersion(const std::string &strProjectId,
                                       const std::string &strPackageId, int nVersion) = 0;

    // ---- 检索 ----
    virtual EngineResult listPackages(const std::string &strProjectId,
                                      const PackageQuery &query) = 0;
    // 项目概览：可见包总数 + 按状态统计的转换任务数。实现可自行缓存；
    // 默认返回 not_implemented，测试替身无需实现。
    virtual EngineResult projectSummary(const std::string &strProjectId) {
        (void)strProjectId;
        return {501, {{"error", {{"code", "not_implemented"},
                                 {"message", "项目概览未实现"}}}}};
    }

    // ---- 转换任务 ----
    virtual EngineResult createConversion(const std::string &strProjectId,
                                          const std::string &strIdempotencyKey,
                                          const std::string &strSourcePackageId,
                                          int nSourceVersion, const std::string &strConverter,
                                          const Json &jsParameters) = 0;
    virtual EngineResult listConversions(const std::string &strProjectId,
                                         const std::string &strStateFilter,
                                         const std::string &strPackageFilter, int nLimit,
                                         const std::string &strCursor) = 0;
    virtual EngineResult getConversion(const std::string &strProjectId,
                                       const std::string &strTaskId) = 0;
    virtual EngineResult cancelConversion(const std::string &strProjectId,
                                          const std::string &strTaskId) = 0;
    virtual EngineResult claimConversion(const std::string &strProjectId,
                                         const std::string &strWorkerId) = 0;
    /**
     * @brief 能力感知领取：在旧领取语义上增加 Worker 能力声明。
     * @param jsCapabilities Worker 声明的 `converters/modes/report_schema_versions/
     *        qc_rule_versions/extractor_versions`；null 或缺省表示未声明能力的旧 Worker。
     * @return 与旧领取一致（200 领取结果 / 204 无任务 / 409 冲突）；任务带能力要求而
     *         声明不覆盖时按"无任务"处理，任务保持 QUEUED、不消耗 attempts。
     * @note 默认实现忽略能力声明并退回旧领取，未实现能力的后端与测试替身无需改动；
     *       真正的能力过滤与 apply 复核由分布式引擎完成。
     */
    virtual EngineResult claimConversion(const std::string &strProjectId,
                                         const std::string &strWorkerId,
                                         const Json &jsCapabilities) {
        (void)jsCapabilities;
        return claimConversion(strProjectId, strWorkerId);
    }
    virtual EngineResult heartbeatConversion(const std::string &strProjectId,
                                             const std::string &strTaskId,
                                             const std::string &strWorkerId, int nProgress) = 0;
    virtual EngineResult completeConversion(const std::string &strProjectId,
                                            const std::string &strTaskId,
                                            const std::string &strWorkerId,
                                            const std::string &strResultPackageId,
                                            int nResultVersion,
                                            const std::string &strConverterVersion) = 0;
    virtual EngineResult failConversion(const std::string &strProjectId,
                                        const std::string &strTaskId,
                                        const std::string &strWorkerId,
                                        const std::string &strError) = 0;
};

/**
 * @brief 主动学习反馈只读检查接口（docs/active-learning-feedback-intake-contract.md）。
 *
 * 边界：
 *   - 只读；不登记反馈、不生成 evidence_id、不写 revision、不新增 Raft 命令。
 *   - 项目由网关的认证上下文给出；调用方不得用请求参数覆盖项目。
 *   - 本切片只回答“固定已发布版本中的固定文件当前能否只读读取并检查”，不把
 *     audit_only/pending/unverified 解释成可规划或权威。
 *
 * 默认实现代表“该后端不支持检查”：能力查询两项均为 false，检查返回 409
 * invalid_state/feedback_inspection_disabled。分布式引擎覆盖默认实现。
 */
class IActiveLearningStore {
public:
    virtual ~IActiveLearningStore() = default;

    /** @brief GET /v1/active-learning/capability；enabled/feedback_inspection_enabled 默认 false。 */
    virtual EngineResult activeLearningCapability(const std::string &strProjectId) {
        (void)strProjectId;
        EngineResult result{
            200,
            {{"enabled", false},
             {"feedback_inspection_enabled", false},
             {"inspection_policy", "read_only_raw_artifact_v1"},
             {"limits", {{"max_artifact_bytes", 8388608}, {"max_json_depth", 64},
                         {"max_groups", 64}, {"max_metrics_per_group", 32},
                         {"max_refs_per_field", 32}, {"max_string_bytes", 4096}}}}};
        result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
        return result;
    }

    /**
     * @brief GET /v1/active-learning/feedback/inspect。
     * @param strProjectId     认证上下文项目。
     * @param strPackageId     32 位小写十六进制包 ID。
     * @param nVersion         已固定版本号（正整数，不解析 latest）。
     * @param strManifestDigest 64 位小写十六进制，必须等于服务端该版本 Manifest 摘要。
     * @param strPath          相对 Manifest 路径，按原始值精确匹配。
     * @param strSha256        64 位小写十六进制，必须同时等于 Manifest 条目摘要与实际字节摘要。
     */
    virtual EngineResult inspectActiveLearningFeedback(const std::string &strProjectId,
                                                       const std::string &strPackageId,
                                                       int nVersion,
                                                       const std::string &strManifestDigest,
                                                       const std::string &strPath,
                                                       const std::string &strSha256) {
        (void)strProjectId;
        (void)strPackageId;
        (void)nVersion;
        (void)strManifestDigest;
        (void)strPath;
        (void)strSha256;
        EngineResult result{
            409, {{"error", {{"code", "invalid_state"},
                             {"message", "反馈检查能力未启用"},
                             {"details", {{"reason", "feedback_inspection_disabled"}}}}}}};
        result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
        return result;
    }

    /**
     * @brief 主动学习人工工作流统一入口（docs/active-learning-workflow-contract.md）。
     *
     * 会话鉴权、CSRF（Cookie 会话在接入层）、项目边界、data.manage/data.read 初判、
     * Idempotency-Key 格式与请求形状由网关完成；实现仍须在 apply 内复核当前项目权限、
     * 预期版本、固定证据引用与同源工作占用，业务冲突不得写半条记录。
     *
     * @param strProjectId      认证上下文项目；调用方不得用正文或查询参数覆盖。
     * @param strUserId         会话用户：写操作的操作者；读操作用于草稿/管理可见性判定。
     * @param strSessionDigest  会话令牌的 SHA-256 摘要；明文不进入引擎。
     * @param strOperation      固定枚举，由网关按路由映射，不接受客户端自选：
     *                          feedback-register、feedback-list、inventory-freeze、
     *                          inventory-list、plan-create、plan-list、plan-get、
     *                          plan-revise、plan-confirm、plan-cancel、plan-record、
     *                          plan-export。
     * @param jsInput           规范化输入：
     *                          - 写操作：已校验的请求体对象；plan 类路由另含路径
     *                            `plan_id`，请求体不得自带 plan_id/项目/操作者/状态。
     *                          - 列表：`limit`（1–200，缺省 50）与可选 `cursor`。
     *                          - 详情/导出：路径 `plan_id`，可选/必填正整数 `revision`。
     * @param strIdempotencyKey 写操作必填（接入层已校验 1–128 可打印 ASCII，并绑定
     *                          项目、操作者与请求指纹）；读操作为空串。
     * @return 与 HTTP 契约同构：200/201 成功；400/422 字段或固定证据无效；403 权限不足；
     *         404 不存在；409 状态/预期版本/幂等冲突；503 记录或组件能力未就绪。
     *
     * 默认实现代表"该后端不支持完整工作流"：一律 503，能力查询仍由
     * activeLearningCapability 回答。分布式引擎覆盖默认实现。
     */
    virtual EngineResult activeLearningRequest(const std::string &strProjectId,
                                               const std::string &strUserId,
                                               const std::string &strSessionDigest,
                                               const std::string &strOperation,
                                               const Json &jsInput,
                                               const std::string &strIdempotencyKey) {
        (void)strProjectId;
        (void)strUserId;
        (void)strSessionDigest;
        (void)strOperation;
        (void)jsInput;
        (void)strIdempotencyKey;
        EngineResult result{
            503,
            {{"error", {{"code", "service_unavailable"},
                        {"message", "主动学习工作流未启用"},
                        {"details", {{"reason", "active_learning_workflow_unavailable"}}}}}}};
        result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
        return result;
    }

    /**
     * @brief 采集任务与执行单唯一入口（docs/collection-task-management-design.md §7）。
     *
     * 与 activeLearningRequest 相互独立：不读取主动学习计划，也不改写其占用。读操作
     * （capability/list/get/revision-list/closure-export/handover-get/return-get）走
     * ReadIndex 新鲜读；写操作
     * （create/confirm/assign/register/refresh/dispose/close/reopen/issue/return-import/
     * revise/activate/discard-revision/order-revise/cancel-request/cancel-confirm）要求
     * 项目 `data.manage` 与 Idempotency-Key。未迁移任务继续经 cv=17
     * `collection_task_v1`；修订写入、执行单生命周期与迁移后任务的常规写入经 cv=18
     * `collection_task_v2`。capability 返回 `handover_enabled`、`revisions_enabled`
     * 与 `order_lifecycle_enabled`，供 Web 判断可用的写入入口。
     *
     * 参数顺序与 activeLearningRequest 不同：幂等键在输入之前，网关已按本契约调用。
     * 路径任务 ID 由网关放在 jsInput 的 `collection_task_id`；创建时由引擎生成。
     *
     * 默认实现代表"该后端不支持采集任务管理"：一律 503，能力查询仍返回 enabled=false。
     */
    virtual EngineResult collectionTaskRequest(const std::string &strProjectId,
                                               const std::string &strUserId,
                                               const std::string &strSessionDigest,
                                               const std::string &strOperation,
                                               const std::string &strIdempotencyKey,
                                               const Json &jsInput) {
        (void)strProjectId;
        (void)strUserId;
        (void)strSessionDigest;
        (void)strIdempotencyKey;
        (void)jsInput;
        if (strOperation == "capability") {
            EngineResult result{200,
                                {{"enabled", false},
                                 {"handover_enabled", false},
                                 {"revisions_enabled", false},
                                 {"order_lifecycle_enabled", false},
                                 {"plan_source_enabled", false},
                                 {"plan_feedback_enabled", false},
                                 {"attribution_enabled", false},
                                 {"attribution_resolve_enabled", false},
                                 {"attribution_receipt_resolve_enabled", false}}};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
        EngineResult result{
            503,
            {{"error", {{"code", "service_unavailable"},
                        {"message", "采集任务管理未启用"},
                        {"details", {{"reason", "collection_tasks_unavailable"}}}}}}};
        result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
        return result;
    }
};

/**
 * @brief 时间标注接口（docs/lerobot-annotation-design.md §5）。
 *
 * - 两条后端实现必须给出完全相同的字段、状态码与错误码（§7 兼容层）；事件、标签与 JSONL
 *   的校验和序列化共用 common/annotation.h，不各写一份。
 * - 会话身份由网关解析后传入 strUserId；为空表示旧项目令牌，不允许领取与提交。
 */
class IAnnotationStore {
public:
    virtual ~IAnnotationStore() = default;

    // GET /packages/{p}/versions/{v}/annotation
    virtual EngineResult annotationCapability(const std::string &strProjectId,
                                              const std::string &strPackageId, int nVersion,
                                              bool bCanWrite) = 0;
    // GET /packages/{p}/versions/{v}/annotation/preview
    // 轻量预览索引摘要：不含每集 frame_timestamps_us，避免浏览器整包下载。
    virtual EngineResult annotationPreviewSummary(const std::string &strProjectId,
                                                  const std::string &strPackageId, int nVersion) = 0;
    // GET /packages/{p}/versions/{v}/annotation/episodes/{e}/preview
    // 单集完整预览元数据（含帧时间戳）；服务端仍整读索引，但网络只传当前集。
    virtual EngineResult annotationPreviewEpisode(const std::string &strProjectId,
                                                  const std::string &strPackageId, int nVersion,
                                                  uint64_t u64EpisodeIndex) = 0;
    // POST /packages/{p}/versions/{v}/annotation/prepare（幂等）
    virtual EngineResult annotationPrepare(const std::string &strProjectId,
                                           const std::string &strPackageId, int nVersion,
                                           const std::string &strIdempotencyKey) = 0;
    // GET /annotation-labels
    virtual EngineResult annotationGetLabels(const std::string &strProjectId) = 0;
    // PUT /annotation-labels（CAS：expected_revision）
    virtual EngineResult annotationPutLabels(const std::string &strProjectId,
                                             uint64_t u64ExpectedRevision,
                                             const Json &jsLabels) = 0;
    // GET /packages/{p}/versions/{v}/annotation/episodes/{e}
    virtual EngineResult annotationGetEpisode(const std::string &strProjectId,
                                              const std::string &strPackageId, int nVersion,
                                              uint64_t u64EpisodeIndex) = 0;
    // POST /packages/{p}/annotation/episodes/{e}/claim
    virtual EngineResult annotationClaim(const std::string &strProjectId,
                                         const std::string &strPackageId,
                                         uint64_t u64EpisodeIndex, const std::string &strUserId) = 0;
    // POST /packages/{p}/annotation/episodes/{e}/claim/renew
    virtual EngineResult annotationRenew(const std::string &strProjectId,
                                         const std::string &strPackageId,
                                         uint64_t u64EpisodeIndex,
                                         const std::string &strLeaseToken) = 0;
    // DELETE /packages/{p}/annotation/episodes/{e}/claim
    virtual EngineResult annotationRelease(const std::string &strProjectId,
                                           const std::string &strPackageId,
                                           uint64_t u64EpisodeIndex,
                                           const std::string &strLeaseToken) = 0;
    // PUT /packages/{p}/annotation/episodes/{e}/draft
    // jsEpisode 可选（§11.1）：对象表示写入该 episode 记录，缺省/空对象表示保持现有记录。
    virtual EngineResult annotationSaveDraft(const std::string &strProjectId,
                                             const std::string &strPackageId,
                                             uint64_t u64EpisodeIndex,
                                             const std::string &strLeaseToken,
                                             uint64_t u64ExpectedRevision,
                                             const Json &jsEvents,
                                             const Json &jsEpisode = Json::object()) = 0;
    // POST /packages/{p}/annotation/episodes/{e}/submit（幂等）
    //
    // - jsReview 可选（§5）：只接受 ADJUST/RELABEL 与 rule_ids/adjust_basis/reason/qc_ref。
    // - reviewer_id、annotator_id、双摘要、submission_id 与各时间戳由服务端填写。
    // - strUserId 是会话用户，写入 episode 的 annotator_id。
    virtual EngineResult annotationSubmit(const std::string &strProjectId,
                                          const std::string &strPackageId,
                                          uint64_t u64EpisodeIndex,
                                          const std::string &strLeaseToken,
                                          uint64_t u64DraftRevision,
                                          uint64_t u64BaseEpisodePublishedVersion,
                                          const std::string &strIdempotencyKey,
                                          const Json &jsReview = Json::object(),
                                          const std::string &strUserId = std::string(),
                                          const Json &jsActor = Json::object()) = 0;
    // POST /packages/{p}/annotation/episodes/{e}/reviews（§5）：不修改事件的审核决策。
    virtual EngineResult annotationPutReview(const std::string &strProjectId,
                                             const std::string &strPackageId,
                                             uint64_t u64EpisodeIndex,
                                             const std::string &strLeaseToken,
                                             const Json &jsReview, const std::string &strUserId,
                                             const std::string &strIdempotencyKey) = 0;
    // GET /packages/{p}/annotation/episodes（§5）：按 episode_index 升序列出该数据包下
    // 全部 episode 的标注状态（发布版本/草稿/领取者/审核序号），供审核队列一次性读取；
    // 从未领取过的 episode 也出现在列表里（published_version=0），不返回领取令牌。
    virtual EngineResult annotationListEpisodes(const std::string &strProjectId,
                                                const std::string &strPackageId, int nLimit,
                                                const std::string &strCursor) = 0;
    // GET /packages/{p}/annotation/episodes/{e}/reviews（§5）：按 review_seq 升序分页。
    virtual EngineResult annotationListReviews(const std::string &strProjectId,
                                               const std::string &strPackageId,
                                               uint64_t u64EpisodeIndex, int nLimit,
                                               const std::string &strCursor) = 0;
    // GET/HEAD /annotation-previews/{preview}/{v}/episodes/{e}/cameras/{key}
    virtual EngineResult annotationReadPreview(const std::string &strProjectId,
                                               const std::string &strPreviewPackageId, int nVersion,
                                               uint64_t u64EpisodeIndex,
                                               const std::string &strCameraKey,
                                               const std::string &strRangeHeader,
                                               const std::string &strIfNoneMatch,
                                               const std::string &strIfRange, bool bHead) = 0;
};

// ---- 在线管理、账号与会话 ----
class IAdminStore {
public:
    virtual ~IAdminStore() = default;

    // ---- 用户账号与会话（docs/ui-username-password-auth-design.md §5.2）----
    // 密码哈希校验在服务节点完成；Raft 只复制哈希与会话元数据，密码明文不进入命令 JSON。
    // Leader 不可用时返回 503 service_unavailable。
    //
    // - strClient 取 browser 或 program；strClientIp 用于登录限流。
    // - 除 webLogin 外，strSessionDigest 均为会话令牌的 SHA-256 摘要（64 hex）：网关先做
    //   摘要，明文不进入引擎，也不进入 RequestContext。
    virtual EngineResult webLogin(const std::string &strUsername, const std::string &strPassword,
                                  const std::string &strClient,
                                  const std::string &strClientIp) = 0;
    // 按摘要解析会话；返回 user_id/username/display_name/project_id/can_write/
    // csrf_digest/scope/expires_at/session_kind 等字段。非空 strProjectId 只改变本次
    // 授权视图（浏览器会话），不持久化切换项目；无授权统一返回 404。
    virtual EngineResult webSession(const std::string &strSessionDigest,
                                    const std::string &strProjectId = "") = 0;
    virtual EngineResult webSelectProject(const std::string &strSessionDigest,
                                          const std::string &strProjectId) = 0;
    virtual EngineResult webRenewCsrf(const std::string &strSessionDigest,
                                      const std::string &strCsrfDigest) = 0;
    virtual EngineResult webLogout(const std::string &strSessionDigest) = 0;

    // ---- 在线管理入口 ----
    // 网关经这些方法提交管理命令。
    //
    // - 操作者与会话摘要由受信入口（网关）从已解析的管理员会话构造；strAdminOpId 由网关
    //   按（作用域, 幂等键）确定性派生。
    // - 来源恒为 online：引擎内部 makeOnlineAdminEnvelope 固定，调用方无法指定
    //   offline_queue。
    // - 时间戳由引擎在受信入口取本机时钟填入，apply 不读时钟。
    // - 命令经 Raft 提交，apply 内完成权限复核、adminop/ 去重与 admin_audit/ 审计。
    // - 明文（令牌、口令）不进入命令：口令在引擎侧哈希（确定性盐），令牌只复制 SHA-256
    //   摘要。
    // - 成功状态码：GET/PATCH 200，创建类 201，吊销/禁用/撤销 200。错误码见各处注释。
    virtual EngineResult adminListProjects(int nLimit, const std::string &strCursor) = 0;
    virtual EngineResult adminCreateProject(const std::string &strOperatorUserId,
                                            const std::string &strSessionDigest,
                                            const std::string &strAdminOpId,
                                            const std::string &strProjectName,
                                            const std::string &strProjectId = "") = 0;
    virtual EngineResult adminListTokens(const std::string &strProjectId, int nLimit,
                                         const std::string &strCursor) = 0;
    virtual EngineResult adminIssueToken(const std::string &strOperatorUserId,
                                         const std::string &strSessionDigest,
                                         const std::string &strAdminOpId,
                                         const std::string &strProjectId, bool bCanWrite,
                                         const std::string &strTokenPlaintext) = 0;
    virtual EngineResult adminRevokeToken(const std::string &strOperatorUserId,
                                          const std::string &strSessionDigest,
                                          const std::string &strAdminOpId,
                                          const std::string &strDigest) = 0;
    virtual EngineResult adminRevokeAllTokens(const std::string &strOperatorUserId,
                                              const std::string &strSessionDigest,
                                              const std::string &strAdminOpId,
                                              const std::string &strProjectId) = 0;
    virtual EngineResult workflowRequest(const std::string &, const std::string &,
                                          const std::string &, const std::string &,
                                          const Json &, const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    /** @brief 血缘能力读取；未实现的后端返回 501，网关据 capability 展示不可用。 */
    virtual EngineResult lineageCapability(const std::string &) {
        return {501, {{"error", {{"code", "not_supported"},
                                 {"message", "血缘能力未实现"}}}}};
    }
    /** @brief 解析器注册表（全表有界，不分页）。 */
    virtual EngineResult lineageListParsers() {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    /** @brief 创建导入任务；请求体为 import_create，幂等键由网关校验。 */
    virtual EngineResult lineageCreateImport(const std::string &, const std::string &,
                                             const std::string &, const Json &,
                                             const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageListImports(const std::string &, const std::string &, int,
                                            const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageGetImport(const std::string &, const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageListImportItems(const std::string &, const std::string &,
                                                const std::string &, int, const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageImportAction(const std::string &, const std::string &,
                                             const std::string &, const Json &,
                                             const std::string &, const std::string &,
                                             const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    /** @brief trace/impact；direction 由路由固定，请求体为 query_create。 */
    virtual EngineResult lineageQuery(const std::string &, const std::string &, const Json &,
                                      const std::string &, const std::string & = std::string(),
                                      const std::string & = std::string()) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageGetQuery(const std::string &, const std::string &, int,
                                         const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageExportQuery(const std::string &, const std::string &,
                                            const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineagePurgeQuery(const std::string &, const std::string &,
                                           const Json &, const std::string &,
                                           const std::string &, const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageGetEvidence(const std::string &, const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageListConflicts(const std::string &, const std::string &, int,
                                              const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageGetConflict(const std::string &, const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageResolveConflict(const std::string &, const std::string &,
                                                const Json &, const std::string &,
                                                const std::string &, const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageCreateBackfill(const std::string &, const Json &,
                                               const std::string &, const std::string &,
                                               const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageGetBackfill(const std::string &, const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    /** @brief 管理端功能开关；写入需持久幂等，网关在 apply 内落幂等记录。 */
    virtual EngineResult lineageSetFeature(const std::string &, const std::string &,
                                           const Json &, const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageCreateRebuild(const std::string &, const Json &,
                                              const std::string &, const std::string &,
                                              const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult lineageGetRebuild(const std::string &, const std::string &) {
        return {501, {{"error", {{"code", "not_supported"}}}}};
    }
    virtual EngineResult adminListUsers(int nLimit, const std::string &strCursor) = 0;
    virtual EngineResult adminCreateUser(const std::string &strOperatorUserId,
                                         const std::string &strSessionDigest,
                                         const std::string &strAdminOpId,
                                         const std::string &strUsername,
                                         const std::string &strPassword,
                                         const std::string &strDisplayName, bool bAdmin) = 0;
    virtual EngineResult adminSetUserDisabled(const std::string &strOperatorUserId,
                                              const std::string &strSessionDigest,
                                              const std::string &strAdminOpId,
                                              const std::string &strUserId, bool bDisabled) = 0;
    virtual EngineResult adminSetUserProject(const std::string &strOperatorUserId,
                                             const std::string &strSessionDigest,
                                             const std::string &strAdminOpId,
                                             const std::string &strUserId,
                                             const std::string &strProjectId, bool bCanWrite) = 0;
    virtual EngineResult adminRevokeUserProject(const std::string &strOperatorUserId,
                                                const std::string &strSessionDigest,
                                                const std::string &strAdminOpId,
                                                const std::string &strUserId,
                                                const std::string &strProjectId) = 0;
    virtual EngineResult adminRevokeUserSessions(const std::string &strOperatorUserId,
                                                 const std::string &strSessionDigest,
                                                 const std::string &strAdminOpId,
                                                 const std::string &strUserId) = 0;
    // 复制功能标记（§4「已决」+ §5.3）：两个启用动作都只有这一个经 Raft 的入口。
    //
    // - apply 内先复核当前管理员会话与去重，再与审计同一 WriteBatch 写标记；提交受 §5.8
    //   的多数派命令版本门控保护（safe_blob_gc cv=3、chunkref cv=2）。
    // - adminFeatureFlags 是只读查询（管理员会话），响应只含标记状态，不含任何凭据。
    // - 只提供"启用"：撤销会让已写入 cv=3 的集群失去新判据，属回滚流程（§3.1 第 5 条）。
    virtual EngineResult adminFeatureFlags() = 0;
    virtual EngineResult adminEnableSafeBlobGc(const std::string &strOperatorUserId,
                                               const std::string &strSessionDigest,
                                               const std::string &strAdminOpId) = 0;
    virtual EngineResult adminEnableChunkRefIndex(const std::string &strOperatorUserId,
                                                  const std::string &strSessionDigest,
                                                  const std::string &strAdminOpId) = 0;
    // 第三个复制功能标记 conversion_cancel_resolution（§3.1 第 1/3 条 / §9）。
    //
    // - 与上面两个入口同构：apply 内复核当前管理员会话、按 admin_op_id 去重，再把标记与
    //   admin_audit/ 放同一 WriteBatch。
    // - 提交受 §5.8 多数派命令版本门控保护；本体是 cv=3 的复制边界命令（与无信封的
    //   enable_conversion_cancel_resolution 同一份规格）。
    virtual EngineResult adminEnableConversionCancelResolution(const std::string &strOperatorUserId,
                                                               const std::string &strSessionDigest,
                                                               const std::string &strAdminOpId) = 0;
    // §9 第 8 条 admin_result_v1 复制边界。
    //
    // - apply 内复核当前管理员会话、按 admin_op_id 去重，再与审计同一 WriteBatch 写标记；
    //   提交受 §5.8 多数派命令版本门控保护（本体是 cv=3 字面登记的命令）。
    // - 启用响应必须带历史缺口标记：边界之前的确定性失败与审计无法补造，不能声称旧失败
    //   键已享有首结果保证。
    virtual EngineResult adminEnableAdminResultV1(const std::string &strOperatorUserId,
                                                  const std::string &strSessionDigest,
                                                  const std::string &strAdminOpId) = 0;
    // §6.3 resumable_upload_assembly 复制边界。
    //
    // - apply 内复核当前管理员会话、按 admin_op_id 去重，再把标记与审计放同一 WriteBatch；
    //   提交受 §5.8 多数派命令版本门控保护。
    // - 边界之后装配所有权（epoch / 租约 / 总期限）只由专用装配命令推进，无代次的旧装配
    //   命令被拒绝。
    virtual EngineResult adminEnableResumableUploadAssembly(const std::string &strOperatorUserId,
                                                            const std::string &strSessionDigest,
                                                            const std::string &strAdminOpId) = 0;
    // §7.1 credential_order_v1 复制边界（撤销按 Raft 顺序裁决）。
    //
    // - apply 内复核当前管理员会话、按 admin_op_id 去重，再把标记与审计放同一 WriteBatch；
    //   提交受 §5.8 多数派命令门控保护（本体是 cv=3 字面登记的命令）。
    // - 只有"启用"这一种原语：撤销标记会让已按顺序语义写入的集群失去判据，属回滚流程
    //   （§3.1 第 5 条），也禁止旧版原地降级。
    virtual EngineResult adminEnableCredentialOrderV1(const std::string &strOperatorUserId,
                                                      const std::string &strSessionDigest,
                                                      const std::string &strAdminOpId) = 0;
};

/** @brief 聚合接口：网关与测试桩只依赖它，既有写法保持不变。 */
class StorageEngine : public IEngineLifecycle,
                      public IObjectStore,
                      public IPackageStore,
                      public IActiveLearningStore,
                      public IAnnotationStore,
                      public IAdminStore {
public:
    ~StorageEngine() override = default;
};

}  // namespace engine
}  // namespace sp
