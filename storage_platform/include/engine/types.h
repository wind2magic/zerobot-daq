#pragma once

/**
 * @file types.h
 * @brief 分布式存储引擎的基础类型与状态枚举。
 *
 * 术语见 `docs/store-design.md` §1。这些类型只在引擎内部各层之间传递，不暴露给 HTTP 层：
 * 接入层只用既有的 Json / RequestContext 契约（§7 兼容层）。
 *
 * 约束：
 *   - 状态名字符串同时写进 metastate JSON 与快照正文，改名会让已落盘记录解析失败。
 *   - 解析只做全大写精确匹配，未命中返回 `std::nullopt`，不回落默认值。
 */

#include <cstdint>
#include <optional>
#include <string>
#include "common/jsonutil.h"
#include <vector>

namespace sp {
namespace engine {

/** @brief 分块大小：固定 256 MiB 的数据单元（store-design §1）；尾块按实际长度保存。 */
inline constexpr uint64_t kChunkSize = 256ULL << 20;

/** @brief Placement Group 数量（store-architecture §6）；PG 集合固定，不随节点增删变化。 */
inline constexpr uint32_t kPlacementGroupCount = 4096;

/** @brief 每个 PG 的固定副本数（store-architecture §2）。 */
inline constexpr int kReplicaCount = 3;

/** @brief 写确认门槛：至少 2 个副本持久化后才返回成功（store-architecture §2）。 */
inline constexpr int kMinDurableReplicas = 2;

/**
 * @brief 对象状态机（store-design §3）：CREATING -> COMMITTED -> DELETING -> DELETED。
 *
 * apply 只写 COMMITTED 与 DELETED 墓碑；`kAborted` 只有枚举定义，上传超时走上传会话的
 * EXPIRED，不由本枚举驱动（§3/§11）。
 */
enum class ObjectState { kCreating, kCommitted, kDeleting, kDeleted, kAborted };

/**
 * @brief 块状态机（store-design §3）：STAGING -> DURABLE -> COMMITTED -> REPAIRING。
 *
 * 校验失败进入 CORRUPT。
 */
enum class ChunkState { kStaging, kDurable, kCommitted, kRepairing, kCorrupt };

/** @brief 任务状态机（store-design §3），用于修复与迁移任务。 */
enum class TaskState { kPending, kRunning, kSucceeded, kFailed, kCancelled };

/** @brief 对象状态的稳定字符串名；持久化与 RPC 传输都用它，枚举外的值返回 `UNKNOWN`。 */
std::string objectStateName(ObjectState eState);
/** @brief 块状态的稳定字符串名；枚举外的值返回 `UNKNOWN`。 */
std::string chunkStateName(ChunkState eState);
/** @brief 任务状态的稳定字符串名；枚举外的值返回 `UNKNOWN`。 */
std::string taskStateName(TaskState eState);

/**
 * @brief 解析对象状态名。
 * @return 未命中返回 `std::nullopt`；不抛异常，来自磁盘或网络的值必须校验。
 */
std::optional<ObjectState> parseObjectState(const std::string &strName);
/** @brief 解析块状态名；规则同 parseObjectState。 */
std::optional<ChunkState> parseChunkState(const std::string &strName);
/** @brief 解析任务状态名；规则同 parseObjectState。 */
std::optional<TaskState> parseTaskState(const std::string &strName);

/** @brief 对象内一个块的引用（store-design §2 ChunkRef）。 */
struct ChunkRef {
    uint32_t m_u32Index = 0;       // 对象内块序号，从 0 开始
    std::string m_strChunkId;      // 内容 ID（sha256 派生），同内容可复用
    uint64_t m_u64Length = 0;      // 实际长度（尾块小于 kChunkSize）
};

/** @brief 块的元数据与副本状态（store-design §2 ChunkRecord）。 */
struct ChunkRecord {
    std::string m_strChunkId;
    uint64_t m_u64Length = 0;
    std::string m_strSha256;
    uint32_t m_u32PgId = 0;
    int m_nDesiredReplicas = kReplicaCount;
    std::vector<std::string> m_vReplicaNodes;  // 已持久化的节点 ID
    uint64_t m_u64Generation = 0;              // 副本集合的代数，修复时递增
    // 写文件时实际使用的预约代际，由 Leader 写入路径填写，随 put_chunk 命令携带。
    //
    // - apply 提交记录前复核：状态机下界若已推进到该预约之上，说明文件可能已被迟到的 GC
    //   删除，必须拒绝提交，否则对象会变可见却读不到块。
    // - 0 表示不携带，用于历史记录、构造与测试直接写入。
    uint64_t m_u64Reservation = 0;
    ChunkState m_eState = ChunkState::kStaging;
    // 记录创建时间，由 Leader 在命令中携带，apply 不读时钟。
    //
    // - 孤儿块 GC 用它做「新近写入不回收」的宽限：块在装配窗口内短暂无引用，且非副本节点
    //   本地没有文件可按文件年龄判断。
    // - 0 表示未知，即升级前写入的记录。
    int64_t m_i64CreatedAtMs = 0;
    uint64_t m_u64PlacementEpoch = 0;
};

/** @brief 对象记录（store-design §2 ObjectRecord）。 */
struct ObjectRecord {
    std::string m_strObjectId;
    std::string m_strTenant;       // 项目 ID
    uint64_t m_u64Size = 0;
    uint32_t m_u32ChunkCount = 0;
    uint64_t m_u64Version = 0;
    ObjectState m_eState = ObjectState::kCreating;
    int64_t i64CreatedAtMs = 0;
    uint64_t m_u64CommitIndex = 0;  // Raft 提交索引，用于线性一致读
    std::string m_strSha256;
    std::vector<ChunkRef> m_vChunks;
};

/** @brief 节点成员记录（store-design §2 NodeRecord）。 */
struct NodeRecord {
    std::string m_strNodeId;
    std::string m_strEndpoint;     // host:port，节点 RPC
    std::string m_strState;        // ACTIVE / LEAVING / SUSPECT
    bool m_bVoter = true;
};

/** @brief 修复与迁移任务记录（store-design §2 `task/<task_id>`）。 */
struct TaskRecord {
    std::string m_strTaskId;
    std::string m_strKind;         // repair / migration
    uint32_t m_u32PgId = 0;
    std::string m_strChunkId;      // repair 指定块时使用
    uint64_t m_u64Generation = 0;
    TaskState m_eState = TaskState::kPending;
    std::string m_strOwnerNode;    // 任务租约持有者
    // 修复任务的源副本节点、重试计数与有界失败原因。
    //
    // 旧记录缺这些字段时按默认值解码：快照与历史日志必须仍可重放。
    std::string m_strSourceNode;
    int m_nAttempts = 0;
    std::string m_strLastError;
    int64_t i64LeaseExpiresMs = 0;
    int64_t i64UpdatedAtMs = 0;
};

/**
 * @brief 用户记录（`docs/ui-username-password-auth-design.md` §3.1 的 distributed 版）。
 *
 * 密码哈希是 Argon2id PHC 字符串。
 */
struct WebUserRecord {
    std::string m_strUserId;
    std::string m_strUsername;            // 展示值
    std::string m_strUsernameNormalized;  // 唯一性依据
    std::string m_strPasswordHash;
    std::string m_strDisplayName;
    bool m_bDisabled = false;
    // 管理员角色：首版用布尔角色，存量用户默认为 false。
    //
    // 只经 Raft 命令推进（create_web_user 携带或引导队列），本地直写不改变它。
    bool m_bAdmin = false;
    int m_nFailedAttempts = 0;
    int64_t i64LockedUntilMs = 0;
    int64_t i64CreatedAtMs = 0;
};

/** @brief 用户项目授权，存储键 `user/project/<user_id>/<project_id>`。 */
struct WebUserProjectRecord {
    std::string m_strUserId;
    std::string m_strProjectId;
    bool m_bCanWrite = false;
    Json m_jsPermissions;  // null = legacy read/write grant
};

/**
 * @brief Web 会话，存储键 `web-session/<摘要>`。
 *
 * 只保存摘要，明文不落盘。
 */
struct WebSessionRecord {
    std::string m_strDigest;
    std::string m_strUserId;
    std::string m_strProjectId;  // 空表示未选择
    std::string m_strKind;       // browser / program
    std::string m_strScope;
    std::string m_strCsrfDigest;
    int64_t i64CreatedAtMs = 0;
    int64_t i64LastSeenAtMs = 0;
    int64_t i64AbsoluteExpiresMs = 0;
    bool m_bRevoked = false;
    // 凭据顺序索引：会话创建命令在 apply 时的 Raft 日志索引。
    //
    // - 由 apply 填写，不信任命令自报字段：签发方无法预知顺序索引，只有 apply 知道。
    // - 0 表示存量凭据，即激活 feature/credential_order_v1 之前创建的记录没有该字段；
    //   激活后按索引 0 参与撤销判定，目标用户已有旧墙钟水位时被拒绝（保守迁移，见
    //   distributed_engine.cpp 的 sessionCredentialRevoked）。
    // - 时间字段（创建时间与到期）只承担展示、TTL 与审计，不再定义撤销的因果顺序。
    uint64_t m_u64CreatedIndex = 0;
};

/** @brief 登录限流窗口，按维度与主体计数。 */
struct LoginAttemptRecord {
    std::string m_strDimension;  // ip / username
    std::string m_strSubject;
    int64_t i64WindowStartMs = 0;
    int m_nCount = 0;
};

// 时间标注记录：布局见 docs/lerobot-annotation-design.md §4.4 的 distributed 版；
// 记录存 meta CF，值为 JSON。

/** @brief 标注工作区，以 (project_id, package_id) 唯一。 */
struct AnnotationWorkspaceRecord {
    std::string m_strProjectId;
    std::string m_strPackageId;
    uint64_t m_u64SourceVersion = 0;   // 首次准备时固定的源版本
    std::string m_strRawDigest;        // 冻结 raw 映射指纹
    std::string m_strPrepState;        // UNPREPARED/QUEUED/RUNNING/READY/FAILED
    std::string m_strTaskId;           // 预览转换任务
    uint64_t m_u64PrepRevision = 0;    // 每次转换尝试递增
    std::string m_strPreviewPackageId; // 校验通过后写入
    uint64_t m_u64PreviewVersion = 0;
    std::string m_strIndexBlobId;
    int m_nProgress = 0;
    std::string m_strError;
    int64_t i64UpdatedAtMs = 0;
};

/** @brief 项目标签预设的一项（§4.1）。 */
struct AnnotationLabel {
    std::string m_strLabelId;
    std::string m_strName;
    std::string m_strColor;  // #RRGGBB
    bool m_bActive = true;
};

/** @brief 项目的标签集，revision 在项目内单调递增。 */
struct AnnotationLabelSetRecord {
    std::string m_strProjectId;
    uint64_t m_u64Revision = 0;
    std::vector<AnnotationLabel> m_vLabels;
};

/**
 * @brief 单集的标注状态、草稿与租约（§4.2）。
 *
 * 草稿与租约是工作区元数据，不进不可变 Manifest。
 */
struct AnnotationEpisodeRecord {
    std::string m_strProjectId;
    std::string m_strPackageId;
    uint64_t m_u64EpisodeIndex = 0;
    uint64_t m_u64PublishedVersion = 0;  // 最近一次提交的源包版本，未提交为 0
    uint64_t m_u64DraftRevision = 0;
    std::string m_strDraftJson;          // 草稿事件 JSON 数组
    // 草稿级 AI 来源侧记录（JSON 数组；空表示该草稿无 AI 来源）。服务端生成，客户端
    // 不能通过普通 draft PUT 伪造；与草稿同一记录、同一 WriteBatch，随草稿修订号演进。
    std::string m_strAiSourcesJson;
    std::string m_strEpisodeJson;        // 草稿的 episode 记录（JSON 对象文本；空表示未提供）
    int64_t i64DraftSavedAtMs = 0;
    std::string m_strLeaseUserId;
    std::string m_strLeasePurpose = "annotation";
    std::string m_strLeaseTokenDigest;   // 领取令牌的 SHA-256 摘要
    int64_t i64LeaseExpiresMs = 0;
    // 本次提交（或最近一次提交）的标注者；审核记录取「上一次提交者」时用它。
    std::string m_strAnnotatorId;
    // 该集已分配的审核记录最大序号，0 表示尚无；apply 内加 1 保证单调（§4.4）。
    uint64_t m_u64ReviewSeq = 0;
};

/**
 * @brief 审核记录（`docs/lerobot-annotation-design.md` §4.4）。
 *
 * 追加后不可修改；正文按 §5 的字段集原样保存（review_id / decision / rule_ids /
 * adjust_basis / reason / qc_ref / 双摘要等）。
 */
struct AnnotationReviewRecord {
    std::string m_strProjectId;
    std::string m_strPackageId;
    uint64_t m_u64EpisodeIndex = 0;
    uint64_t m_u64ReviewSeq = 0;
    Json m_jsBody = Json::object();
};

}  // namespace engine
}  // namespace sp
