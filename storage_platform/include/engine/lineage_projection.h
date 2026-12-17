#pragma once

/**
 * @file lineage_projection.h
 * @brief 血缘代级读取投影的 paging/mirror 存储核心。
 *
 * ## 边界
 *
 * - 只构造 `MetaState::RawWrite` 写集；不落盘、不做旧写入派发。调用方必须把写集并入
 *   同一条已复制批次；不新增 CF、不改快照格式号。
 * - 不读时钟、文件、网络或配置；所有代号、页边界与可见性标签都由命令载荷固化。
 * - 不做生产切换或物理 GC 策略。首迁移/切换只写固定选择器；从非零旧 active 切换时同批
 *   安装一条有界退役记录，本模块只在独立退役 builder 中删除该精确 retired generation 的
 *   投影键。canonical/CV24/job 键不删除。
 * - 版本化 legacy-rebuild fence 由后续调用方在同一批中提供；本模块不写 fence。
 *
 * ## 可见性模型（与已批准等价性对齐）
 *
 * canonical 实体/边可同时包含多个历史索引代的行。本模块用一个**固定 canonical 可见
 * 代号标签**判定哪些 canonical 行属于当前可见图：
 *
 * - 行正文 `generation` 缺失按 1；存在时必须是正整数。
 * - 行 `generation == canonical_visible_generation` 才是可见行。
 * - 其他行（旧/隐藏代）不得进入投影：分页与活写镜像都会为这些键产生投影删除。
 * - 物理 canonical 删除同样产生投影删除。
 *
 * 选择器/作业把 `canonical_visible_generation` 与
 * `active_projection_generation` / `building_projection_generation` **分开持久化**。
 * 旧可见性用 `active_projection_generation == 0` 表示“仍读 canonical”；切换只改变
 * active/building 投影代号，**不改变** canonical 标签，因此旧图可见性不会因 flip 丢失。
 *
 * repeat rebuild 使用独立构造器：选择器必须精确等于冻结的
 * `{canonical tag, expected active, building=0}`，目标投影代号必须严格更大。非零旧 active
 * 的 finish 在同一批安装一条独立退役记录；存在待清理退役记录时拒绝新重建/再次切换。
 * 退役删除只扫描本项目该代的精确投影前缀，并可在有界 CAS 页中推进、在 EOF 同批清除。
 *
 * ## 分页
 *
 * 每个有界页从持久游标之后按字典序扫描**全部** canonical 实体/边键（用于游标与 EOF），
 * 但只把可见行按原始字节复制到目标代投影键；隐藏行写投影删除。页写集包含投影行与推进
 * 后的作业记录，并对 job/source-target/page 身份做 CAS。分页要求选择器已把目标代登记为
 * building，且 canonical 标签与作业一致。
 *
 * 活写镜像在同一批中按同一标签把 canonical put/delete 映射到可见/隐藏投影代。因此游标
 * 之前的新插入与 EOF 后的变更由镜像覆盖，不需要 frozen-base 重做日志；该不变量成立的前提
 * 是扫描期间活写镜像已启用。
 *
 * 失败（损坏行、读取错误、CAS 不匹配、选择器/作业未绑定）一律返回空写集，游标不前进。
 */

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "engine/metastate.h"

namespace sp::engine::lineage_projection {

/** @brief 投影行根命名空间；与 CV24 `lineage/building/` 分开。 */
inline constexpr char kLineageProjectionNamespace[] = "lineage/projection/";
/** @brief 作业记录命名空间。 */
inline constexpr char kLineageProjectionJobNamespace[] = "lineage/projection_job/";
/** @brief 退役投影记录命名空间；与 selector/job/canonical/CV24 building 分开。 */
inline constexpr char kLineageProjectionRetireNamespace[] = "lineage/projection_retire/";
inline constexpr std::uint64_t kLineageProjectionSchemaVersion = 1;
/** @brief canonical 行缺失 generation 时的默认代号。 */
inline constexpr std::uint64_t kLineageProjectionDefaultRowGeneration = 1;
inline constexpr std::size_t kLineageProjectionDefaultPageRows = 512;
inline constexpr std::uint64_t kLineageProjectionDefaultPageBytes = 4ULL << 20;
inline constexpr std::size_t kLineageProjectionMaxPageRows = 4096;
inline constexpr std::uint64_t kLineageProjectionMaxPageBytes = 8ULL << 20;

enum class LineageProjectionStatus {
    kOk = 0,
    kStored,
    kReplayed,
    kAbsent,
    kInvalidRequest,
    kFeatureInactive,
    kCasConflict,
    kMalformedRecord,
    kReadError,
    kWriteConflict,
};

enum class ProjectionRowFamily {
    kEntity = 0,
    kEdge = 1,
};

/** @brief 字典序分页游标；after key 为排他起点，空表示族起点。 */
struct ProjectionCursor {
    ProjectionRowFamily m_eFamily = ProjectionRowFamily::kEntity;
    std::string m_strAfterCanonicalKey;

    bool operator==(const ProjectionCursor &) const = default;
};

/** @brief 分页作业身份；canonical 标签与目标投影代号必须分开。 */
struct ProjectionJobIdentity {
    std::string m_strJobId;
    std::string m_strProjectId;
    std::uint64_t m_u64TargetProjectionGeneration = 0;
    std::uint64_t m_u64CanonicalVisibleGeneration = 0;

    bool operator==(const ProjectionJobIdentity &) const = default;
};

/** @brief 固定选择器状态；0 投影代号表示该方向没有投影 id。 */
struct LineageProjectionSelector {
    std::uint64_t m_u64CanonicalVisibleGeneration = 0;
    /** 0：可见图仍读 canonical 键；非 0：可见投影代。 */
    std::uint64_t m_u64ActiveProjectionGeneration = 0;
    /** 非 0：正在构建的投影代。 */
    std::uint64_t m_u64BuildingProjectionGeneration = 0;

    bool operator==(const LineageProjectionSelector &) const = default;
};

struct LineageProjectionSelectorRead {
    LineageProjectionStatus m_eStatus = LineageProjectionStatus::kInvalidRequest;
    LineageProjectionSelector m_selector;
    std::string m_strMessage;
};

/** @brief 读取固定选择器；项目/快照非法或记录损坏均失败关闭。 */
LineageProjectionSelectorRead readLineageProjectionSelector(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId);

/** @brief 全模块共用的写集/页结果；失败时 `m_vWrites` 为空。 */
struct LineageProjectionWriteResult {
    LineageProjectionStatus m_eStatus = LineageProjectionStatus::kInvalidRequest;
    std::vector<MetaState::RawWrite> m_vWrites;
    std::string m_strMessage;
    /** 分页结果：下一页游标。 */
    ProjectionCursor m_cursor;
    bool m_bComplete = false;
    std::uint64_t m_u64NextPageSeq = 0;
    /** 本页扫描的 canonical 行数；puts/deletes 是本页实际写的投影键数。 */
    std::size_t m_nRows = 0;
    std::size_t m_nPuts = 0;
    std::size_t m_nDeletes = 0;
};

/** @brief 一页扫描请求。首页游标必须为 {entity,""}。 */
struct ProjectionPageRequest {
    ProjectionJobIdentity m_identity;
    std::uint64_t m_u64ExpectedPageSeq = 0;
    ProjectionCursor m_cursor;
    std::size_t m_nMaxRows = kLineageProjectionDefaultPageRows;
    std::uint64_t m_u64MaxBytes = kLineageProjectionDefaultPageBytes;
};

/**
 * @brief 构造一页 canonical → 目标代投影的写集。
 *
 * 先读取固定选择器并核对 canonical 标签与 building 目标代，再读取/校验作业记录。
 * 同一 Raft 条目重放（作业已推进到本页之后，且记录的本页起始游标/页边界一致）返回
 * `kReplayed` 与空写集。隐藏/旧 canonical 行产生投影删除，可见行原字节复制。
 */
LineageProjectionWriteResult buildLineageProjectionPage(
    const MetaStateReadSnapshot &snapshot, const ProjectionPageRequest &request);

/** @brief 一条 canonical 原子结果；delete 不携带正文。 */
struct LineageCanonicalRowChange {
    std::string m_strCanonicalKey;
    std::string m_strValue;
    bool m_bDelete = false;
};

/** @brief 活写镜像请求；canonical 标签与可见/隐藏投影代号分开。 */
struct LineageProjectionMirrorRequest {
    std::string m_strProjectId;
    std::uint64_t m_u64CanonicalVisibleGeneration = 0;
    /** 0：可见方向仍读 canonical，无投影写。 */
    std::uint64_t m_u64VisibleProjectionGeneration = 0;
    /** 0：没有 building 投影代。 */
    std::uint64_t m_u64HiddenProjectionGeneration = 0;
    bool m_bFeatureActive = false;
    std::vector<LineageCanonicalRowChange> m_vChanges;
};

/**
 * @brief 按 canonical 标签镜像 put/delete。
 *
 * - 可见行 put：投影值逐字节等于 canonical 值，写入所有目标投影代。
 * - 隐藏/旧 tag put：投影删除（visible→hidden），不复制正文。
 * - canonical delete：所有目标投影代删除。
 * - 功能未启用返回 `kFeatureInactive` 且不产生写入；冲突结果返回空写集。
 */
LineageProjectionWriteResult buildLineageProjectionMirrorWrites(
    const LineageProjectionMirrorRequest &request);

/** @brief 首迁移：固定 canonical 标签，旧可见图仍读 canonical，目标代登记为 building。 */
struct LineageProjectionMigrationRequest {
    std::string m_strProjectId;
    std::uint64_t m_u64CanonicalVisibleGeneration = 0;
    std::uint64_t m_u64TargetProjectionGeneration = 0;
};

LineageProjectionWriteResult buildLineageProjectionFirstMigrationSelector(
    const MetaStateReadSnapshot &snapshot, const LineageProjectionMigrationRequest &request);

/**
 * @brief 从已 active 投影代启动一次重建（repeat rebuild）。
 *
 * 选择器必须精确等于 {canonical tag, expected active, building=0}；请求冻结期望 active
 * 与 canonical tag，目标投影 id 必须严格大于 expected active。集成层应把单调 Raft apply
 * index 作为 target。成功只把目标登记为 building，canonical tag 不变；首个迁移仍走上面的
 * 首迁移构造器。存在未清理的退役记录时拒绝启动新重建。
 */
struct LineageProjectionRebuildRequest {
    std::string m_strProjectId;
    std::uint64_t m_u64CanonicalVisibleGeneration = 0;
    std::uint64_t m_u64ExpectedActiveProjectionGeneration = 0;
    std::uint64_t m_u64TargetProjectionGeneration = 0;
};

LineageProjectionWriteResult buildLineageProjectionRebuildSelector(
    const MetaStateReadSnapshot &snapshot, const LineageProjectionRebuildRequest &request);

/** @brief finish：仅在作业 EOF 后把选择器 active 切到目标投影代并保留 canonical 标签。 */
struct LineageProjectionFinishRequest {
    std::string m_strProjectId;
    std::string m_strJobId;
    std::uint64_t m_u64TargetProjectionGeneration = 0;
    std::uint64_t m_u64ExpectedPageSeq = 0;
};

/**
 * @brief 构造 finish 选择器写集。
 *
 * 从非零旧 active 切换时，同一批还会安装一条固定退役记录，记录精确的 retired generation
 * 与空初始游标；canonical tag 保持不变。已有待清理退役记录、非单调目标或作业未 EOF 时
 * 失败关闭。首迁移（old active=0）保持只写选择器。
 */
LineageProjectionWriteResult buildLineageProjectionFinishSelector(
    const MetaStateReadSnapshot &snapshot, const LineageProjectionFinishRequest &request);

/** @brief 有界退役请求；expectedAfterKey 是排他续扫游标。 */
struct LineageProjectionRetireRequest {
    std::string m_strProjectId;
    std::uint64_t m_u64RetiredGeneration = 0;
    std::string m_strExpectedAfterKey;
    std::size_t m_nMaxKeys = kLineageProjectionDefaultPageRows;
};

/** @brief 退役一页结果；失败时写集为空。 */
struct LineageProjectionRetireResult {
    LineageProjectionStatus m_eStatus = LineageProjectionStatus::kInvalidRequest;
    std::vector<MetaState::RawWrite> m_vWrites;
    std::string m_strMessage;
    /** 下一页排他游标；EOF/已清理时保持请求值。 */
    std::string m_strNextAfterKey;
    bool m_bComplete = false;
    std::size_t m_nDeletedThisBatch = 0;
    std::uint64_t m_u64DeletedTotal = 0;
};

/**
 * @brief 有界 CAS 退役删除。
 *
 * 只扫描/删除本项目该 retired generation 的精确投影前缀，绝不触碰 canonical、CV24
 * `lineage/building/`、selector 或 job 命名空间。记录必须来自 finish 安装的精确退役代，
 * 且该代必须小于当前 active、不得等于 active/building，且选择器 building 必须为空。
 * 同一页重放返回 no-write；EOF 的最后一批会同时删除退役记录，之后重复调用为 no-write。
 * 损坏状态/页/游标失败关闭。
 */
LineageProjectionRetireResult buildLineageProjectionRetireWrites(
    const MetaStateReadSnapshot &snapshot, const LineageProjectionRetireRequest &request);

}  // namespace sp::engine::lineage_projection
