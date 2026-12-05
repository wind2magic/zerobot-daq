#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "engine/metastate.h"

/**
 * @file workflow.h
 * @brief 质检工作流的状态记录、配置校验与准入判定。
 *
 * 约束：
 *   - 状态记录以 JSON 存于 meta CF，键由 prefix/key 生成；每次状态推进同时写历史副本。
 *   - 开关关闭（`kFeature` 的 `enabled` 不是 true）时，本模块的判断全部放行，行为回到
 *     旧流程。
 *   - 校验与裁决函数不读写 MetaState、不读时钟、不以异常作为正常分支；请求侧与 apply
 *     侧调用同一组函数，两处结论必须一致。
 */
namespace sp::engine::workflow {
/** @brief 工作流开关键；`enabled` 为 false 或缺省时新流程不生效。 */
inline constexpr char kFeature[] = "feature/quality_workflow_v1";
/**
 * @brief 质检配置记录键。
 *
 * 记录是提交时解析出的规则、模板与机器人版本的唯一来源；启用时写入缺省值（与旧硬编码
 * 逐字一致，行为不变），此后由管理员经 config-update 演进。记录同时承载训练证据上限
 * （字节）与清除保留期（天）。
 */
inline constexpr char kConfig[] = "quality/config/v1";
/** @brief 缺省质检配置；六个版本字段与旧硬编码逐字一致。 */
Json defaultConfig();
/** @brief 读取原始配置记录；记录缺失时返回空对象，交由 loadConfig 拒绝。 */
Json config(MetaState &meta);
/**
 * @brief 把业务错误码映射为 HTTP 状态码。
 * @param strCode 业务错误码，如 `forbidden`、`snapshot_purged`。
 * @return 已列出的码按下表映射，其余一律 409；`snapshot_purged` 为 410，已清除清单是
 *         终态，客户端重试无意义。
 */
int httpErrorStatus(const std::string &strCode);
/** @brief 项目级状态键前缀 `quality/episode/<project>/`，项目 ID 经 encodeSegment 转义。 */
std::string prefix(const std::string &strProjectId);
/** @brief 单集状态键 `quality/episode/<project>/<package>/<episode>`。 */
std::string key(const std::string &strProjectId, const std::string &strPackageId, uint64_t u64Episode);
/**
 * @brief 项目质量配置键前缀 `quality/project-config/<seg(project)>/`。
 *
 * 与 `quality/episode/` 在第 9 字节分叉，前缀扫描互不命中；单份配置另加一段
 * `<seg(config_id)>`，按项目列举即按配置 ID 字典序。
 */
std::string projectConfigPrefix(const std::string &strProjectId);
/** @brief 单份项目质量配置键 `quality/project-config/<seg(project)>/<seg(config_id)>`。 */
std::string projectConfigKey(const std::string &strProjectId, const std::string &strConfigId);
/**
 * @brief 项目质量激活记录键 `quality/activation/<seg(project)>`。
 *
 * 每个项目至多一条：记录当前模式、启用的配置引用与 CAS 修订号。
 */
std::string activationKey(const std::string &strProjectId);
/**
 * @brief 规范化配置摘要：canonical JSON（键升序、紧凑）的 SHA-256 小写十六进制。
 * @note 请求侧与 apply 侧共用同一函数；字段顺序不同但内容相同的配置得到同一摘要。
 */
std::string projectConfigDigest(const Json &jsConfig);
/** @brief 配置 ID：摘要前 32 位小写十六进制（不可变配置的存储键）。 */
std::string projectConfigId(const Json &jsConfig);
/**
 * @brief 项目质量配置规范化正文的 UTF-8 字节上限（128 KiB）。
 *
 * - 创建与旧全局配置合并时校验；超限拒绝写入，避免跨语言摘要与任务正文无界增长。
 * - 存量配置可能超过上限：读取侧不据此拒绝启用，冻结时由 appendSubmission 明确失败。
 */
inline constexpr uint64_t kProjectConfigMaxCanonicalBytes = 131072;
/** @brief 新版质检模式：提交冻结不可变项目配置，任务声明所需 Worker 能力。 */
inline constexpr char kQualityModeAnnotatedMultimodalV1[] = "annotated_multimodal_v1";
/** @brief 新版提交的首次检查代次；显式更换配置复检时递增。 */
inline constexpr uint64_t kQualityFirstGeneration = 1;
/** @brief 项目暂停新版提交时的业务错误码（HTTP 409）。 */
inline constexpr char kQualitySubmissionPaused[] = "quality_submission_paused";
/**
 * @brief 提交时解析出的项目质量配置快照。
 *
 * 新版模式下 Leader 把配置身份写入提交命令；apply 只用命令携带的值复核激活记录，
 * 不重新解析配置正文。激活记录不存在或从未启用的项目走旧模式，字段保持空值。
 */
struct SubmissionQuality {
    /** @brief true 表示本次提交进入新版模式。 */
    bool m_bNewMode = false;
    /** @brief true 表示项目启用过新版模式但当前已暂停新提交。 */
    bool m_bPaused = false;
    /** @brief 非空表示配置不可用，本次提交应拒绝；内容面向用户展示。 */
    std::string m_strError;
    /** @brief 冻结的模式标识，新模式下恒为 kQualityModeAnnotatedMultimodalV1。 */
    std::string m_strMode;
    /** @brief 冻结的配置 ID（不可变配置的存储键）。 */
    std::string m_strConfigId;
    /** @brief 冻结的配置摘要（规范化 JSON 的 SHA-256）。 */
    std::string m_strConfigDigest;
    /** @brief 冻结的报告格式版本；首版为 "2"。 */
    std::string m_strReportSchemaVersion;
    /** @brief 冻结的规则版本，写入任务能力要求。 */
    std::string m_strRulesVersion;
    /** @brief 冻结的提取器版本，写入任务能力要求。 */
    std::string m_strExtractorVersion;
};
/**
 * @brief 读取项目激活记录并解析新版提交需要的冻结配置。
 * @param strProjectId 项目 ID。
 * @return 三种结果：
 *         - 激活记录不存在或从未启用：m_bNewMode=false，按旧模式提交；
 *         - 已启用但配置不可用：m_strError 非空，本次提交拒绝；
 *         - 已暂停且曾启用：m_bPaused=true，本次提交返回 409 quality_submission_paused。
 * @note 只读状态机，不读时钟、文件或本机配置；同一状态在各副本上得到同一结论。
 */
SubmissionQuality submissionQuality(MetaState &meta, const std::string &strProjectId);
/**
 * @brief 读一个状态记录。
 * @return 键不存在时返回空对象；JSON 不合法时抛异常，调用方按损坏数据处理。
 */
Json read(MetaState &meta, const std::string &strKey);
/** @brief 工作流是否启用；`kFeature` 记录缺失时返回 false。 */
bool enabled(MetaState &meta);
/** @brief 追加一条 meta CF 写；由调用方随同一条命令一起提交，不在此落库。 */
void put(std::vector<MetaState::RawWrite> &vWrites, const std::string &strKey, const Json &jsValue);
/**
 * @brief 提交前的准入判定。
 * @param jsCmd 提交命令；要求 `cv >= 7`。
 * @return 空串表示允许提交；否则是面向用户的拒绝原因（本轮质检未完成、待质检人员处理、
 *         退回问题未逐项回应等）。工作流未启用时直接允许。
 * @note 配置不可用时返回配置错误，阻止新任务进入，不用缺省值顶替。
 */
std::string submitError(MetaState &meta, const Json &jsCmd);
/**
 * @brief 生成提交后的状态记录与质检任务写集合。
 * @param u64Version 本次提交的标注版本，写入状态记录。
 * @param vWrites    [out] 追加写入，调用方负责随命令提交。
 * @param jsResponse [out] 填 `workflow` 字段，回给客户端本轮状态。
 * @return 空串表示写集合已生成；非空是新版命令的拒绝原因（激活配置已变化、配置正文超过
 *         128 KiB 上限），此时调用方不得落盘已累积的写集合。
 * @note 轮次号在旧记录基础上加 1，旧记录先归档到 `quality/round/...`；任务 ID 由
 *       `submission_id + "/qc/1"` 的 SHA-256 前 32 位十六进制构成，重放得到同一任务 ID。
 * @note 新版命令（`quality_mode=annotated_multimodal_v1`）额外冻结配置 ID、摘要、报告格式
 *       版本与 generation，把配置正文写入 `parameters.quality_config`，并在任务
 *       `required_capabilities.config_contract_versions` 声明契约版本；旧命令形状与写入不变。
 */
std::string appendSubmission(MetaState &meta, const Json &jsCmd, uint64_t u64Version,
                             std::vector<MetaState::RawWrite> &vWrites, Json &jsResponse);
/**
 * @brief 把质检任务状态推进到对应的状态记录。
 * @note 只处理带 `workflow_round` 且集号为单个的任务；`task_id` 或轮次不匹配、记录处于
 *       `migration_hold` 时不动。状态发生变化才递增 `revision` 并写一条活动记录，心跳只
 *       更新进度，不使已打开的审核表单失效。
 *
 * @param bClearStaleFailure 新一轮成功落盘时清掉上一代的 `error`/`error_code`/
 *       `quality_issue_set_not_retryable`。缺省 false：旧日志重放必须得到与当初相同的
 *       记录，不能因为新代码上线就改写历史流转。调用方按命令版本冻结值传入。
 * @return true 表示这是一次迟到/错任务结果（未改写流转），供 Leader 计一次迟到指标。
 */
bool appendTaskState(MetaState &meta, const Json &jsTask,
                     std::vector<MetaState::RawWrite> &vWrites,
                     bool bClearStaleFailure = false);
/**
 * @brief 记录一次通过核验的质检报告结论与覆盖/训练阻断指标（§12.2）。
 *
 * 只在任务完成成功落盘后调用一次，避免同一报告在不同节点或重试中重复计数：
 * - `PASS`/`REVIEW`/`REJECT` 各计一次 `sp_quality_report_*_total`；
 * - `qc_ref.coverage` 中任一 `execution=insufficient` 计一次
 *   `sp_quality_coverage_insufficient_total`；
 * - `qc_ref.training_blockers` 非空计一次 `sp_quality_training_blocked_total`。
 *
 * @note 这些计数器是运维观测，不是质量结论；PASS 比例受数据集与规则覆盖影响，
 *       不能单独当作质量提升指标。
 */
void recordQualityReportOutcome(const Json &jsQualityResult);
/**
 * @brief 记录一次检查报告核验失败（任务因此进入 QC_FAILED）。
 *
 * 增计数 `sp_quality_report_qc_failed_total`；每个完成回报只调用一次。
 */
void recordQualityQcFailed();
/**
 * @brief 训练数据入库前的准入判定。
 *
 * 判定只依据流转记录中的状态机事实，前端提交的 `eligible` 布尔值不具有豁免效力。
 *
 * @return `{eligible, reasons, blockers}`：
 *         - `reasons` 非空时 `eligible` 为 false，逐条说明缺什么（未质检合格、证据未针对
 *           当前标注、缺纯遥操作证据、缺训练信息字段等）。
 *         - `blockers` 是训练阻断事实，元素为 `{code, category, message}`：schema=2 报告的
 *           `training_blockers` 原码透传，`limitations[].training_impact=blocks`、审核或
 *           报告过期也在这里阻断。阻断不因前端字段或已接受限制而解除。
 */
Json admission(const Json &jsFlow);
/** @brief 该包该版本是否已被训练证据固定（`training/pin/<package>/<version>` 存在）。 */
bool versionPinned(MetaState &meta, const std::string &strPackageId, uint64_t u64Version);
/**
 * @brief 版本是否被当前项目的活动质检流转引用（证据与源数据保护）。
 *
 * 扫描 `quality/episode/<project>/` 下的当前流转；历史轮次副本（`quality/round/`）不参与，
 * 已结束或被替代的轮次不阻断清理。
 *
 * 活动状态：`QC_QUEUED`、`QC_RUNNING`、`QC_FAILED`、`AWAITING_REVIEW`、
 * `NEEDS_CONFIRMATION`、`APPROVED`、`RETURNED`、`QUARANTINED`。命中条件（任一）：
 * - 流转 `qc_ref` 指向该包该版本（质检结果版本，证据/候选附件所在）；
 * - 流转自身冻结的 `annotation_version` 等于该版本（被检派生版本）；
 * - `qc_ref.source_package_id/source_version` 指向该包该版本（被检源版本）。
 *
 * @param strHolder [out] 命中时写 `package/episode/state`，供删除失败信息定位。
 * @return true 表示版本被活动流转引用，不能删除。
 * @note 记录 JSON 损坏或为空时跳过，不据此拒绝；不读时钟、不抛异常。
 */
bool versionReferencedByActiveQualityFlow(MetaState &meta, const std::string &strProjectId,
                                          const std::string &strPackageId, uint64_t u64Version,
                                          std::string &strHolder);

/**
 * @brief schema=2 报告与任务冻结值的比较依据（§7.1）。
 *
 * 每个字段是期望值，不是报告正文：
 * - 空串表示本任务不可得该值，校验退化为“报告字段存在且非空”。
 * - 非空时按规范文本严格比较；整数取十进制文本，避免 `1` 与 `"1"` 被当作不同值。
 * - `m_bQualityMode` 为 false 时 schema=2 报告一律拒收：没有冻结配置的任务无法核验。
 */
struct MmReportExpectation {
    /** @brief 任务是否冻结了新版质检模式（任务 JSON 带 `quality_mode`）。 */
    bool m_bQualityMode = false;
    /** @brief 任务冻结的报告格式版本；非 "2" 时拒收 schema=2 报告。 */
    std::string m_strSchemaVersion;
    std::string m_strProjectId;
    std::string m_strPackageId;
    std::string m_strEpisodeIndex;
    std::string m_strSubmissionId;
    std::string m_strRound;
    std::string m_strGeneration;
    std::string m_strAttempt;
    std::string m_strTaskId;
    std::string m_strMode;
    std::string m_strConfigId;
    std::string m_strConfigDigest;
    std::string m_strRawVersion;
    std::string m_strRawDigest;
    std::string m_strDerivedVersion;
    std::string m_strDerivedDigest;
    std::string m_strAnnotationVersion;
    std::string m_strAnnotationDigest;
    /** @brief 任务 `required_capabilities.qc_rule_versions`；空集合不约束。 */
    std::set<std::string> m_setRuleVersions;
    /** @brief 任务 `required_capabilities.extractor_versions`；空集合不约束。 */
    std::set<std::string> m_setExtractorVersions;
    /** @brief 任务 `required_capabilities.config_contract_versions`；空集合不约束。 */
    std::set<std::string> m_setContractVersions;
    /**
     * @brief 冻结配置要求的逐流覆盖：`stream` → 规则码。
     *
     * 仅契约 1 项目使用（`m_bConfigCoverage=true`）：相机按 `layout.cameras[]` 的
     * `required=true` 逐路要求 `cameras/<role>`/MM-C01，已声明臂/夹爪侧要求
     * `arm|gripper/<side>`/MM-J01|MM-G01。契约 0 或不带冻结正文时为空，按旧最小要求校验。
     */
    std::map<std::string, std::string> m_mapRequiredCoverage;
    /** @brief 是否按冻结配置逐路/逐规则校验覆盖。 */
    bool m_bConfigCoverage = false;
};
/**
 * @brief 校验 schema=2 质检报告的结构、自洽性与任务一致性（§7.1/§7.2/§7.3）。
 *
 * 覆盖的内容：
 * - `mode`、`identity`、`inputs`、`configuration` 与任务冻结值逐项比较。
 * - `execution.status` 必须是 `completed`，`failed` 不产出正式结论。
 * - `coverage` 非空、逐项取值合法，且含相机、左右臂、左右夹爪与 MM-T01/T02 覆盖项。
 * - `decision` 只接受 PASS/REVIEW/REJECT；REJECT 必须有正式问题，PASS 不得有复核项。
 * - `issues` 每项含非空 `rule`/`severity`/`reason`；`evidence_index` 每项有可解析引用。
 *
 * @param jsReport 报告正文；只读。
 * @param expect   任务与大版本已核验的期望值。
 * @return 空串表示通过；否则是面向用户的拒绝原因，调用方按报告核验失败处理。
 * @note 证据引用能否在本版本清单中解析由 validateMmReportEvidence 另行核验；
 *       本函数不读 MetaState、不读时钟、不抛异常。
 */
std::string validateMmReport(const Json &jsReport, const MmReportExpectation &expect);
/**
 * @brief 质检版本清单中一个条目的可核验属性（证据契约 §1）。
 *
 * `m_strSha256` 与 `m_u64Size` 取 Blob 对象元数据：持久化的旧清单条目只带 `blob_id`，
 * 大小与摘要在读取时由对象补齐。
 */
struct QcManifestEntry {
    std::string m_strPath;
    std::string m_strBlobId;
    /** @brief 对象记录的摘要；空表示对象不可得，不能作为证据锚点。 */
    std::string m_strSha256;
    uint64_t m_u64Size = 0;
    /** @brief 对象是否已 COMMITTED；未提交的对象不能对外提供证据。 */
    bool m_bCommitted = false;
};
/** @brief 按 Blob 读取证据文件；返回 false 表示不可读或超过调用方的字节上限。 */
using MmEvidenceBlobReader = std::function<bool(const std::string &, std::string &)>;
/**
 * @brief 证据附件校验失败类别，用于运维指标归因。
 *
 * - `kReadFailed`：正文不可读、超过 4MiB 或摘要不符（证据与候选索引共用）。
 * - `kInvalid`：证据条目的结构、必填字段或清单引用不符。
 * - `kCandidatesInvalid`：候选索引/分块的形状与计数校验失败。
 */
enum class MmEvidenceFailure {
    kNone,
    kReadFailed,
    kInvalid,
    kCandidatesInvalid,
};
/**
 * @brief `evidence_index` / `candidates_ref` 的校验上下文（证据契约 §1–§4）。
 */
struct MmEvidenceExpectation {
    /** @brief 清单条目，按包内相对路径索引。 */
    std::map<std::string, QcManifestEntry> m_mapEntries;
    /** @brief 清单登记的全部 blob_id（旧形态条目使用）。 */
    std::set<std::string> m_setManifestBlobIds;
    /** @brief 上述 blob 中已 COMMITTED 的部分（旧形态条目使用）。 */
    std::set<std::string> m_setCommittedBlobIds;
    /** @brief 目标集号（identity 的规范文本）；空串不比较。 */
    std::string m_strEpisodeIndex;
    /** @brief 报告 configuration.config_digest；空串不比较。 */
    std::string m_strConfigDigest;
    /** @brief 报告 configuration.extractor_version；空串不比较。 */
    std::string m_strExtractorVersion;
    /** @brief 已提交事件 ID；`m_bEventSetKnown` 为 false 时只要求非空。 */
    std::set<std::string> m_setEventIds;
    /** @brief 已提交事件集是否可得。 */
    bool m_bEventSetKnown = false;
};
/**
 * @brief 校验 `evidence_index` 与 `candidates_ref` 的引用闭包（§7.4、证据契约 §2/§4）。
 *
 * 旧形态条目（只有 `blob_id`）沿用既有 Blob 清单与提交状态校验；新形态条目（带 `path`）
 * 还要求路径是清单精确条目、大小与摘要一致、正文摘要复核通过，并带齐证据字段。
 * `candidates_ref` 存在时核验索引与分块的数量、路径与摘要。
 *
 * @param fnReadBlob 读取证据文件；调用方负责 4MiB 上限，失败即拒绝。
 * @param pFailure   [out] 可选；失败类别，供调用方累计运维指标。通过时置 `kNone`。
 * @return 空串表示通过；否则是拒绝原因。
 * @note 函数本身不读 MetaState、不读时钟；文件读取全部经回调。失败时按类别递增
 *       `sp_quality_evidence_read_failed_total` / `sp_quality_evidence_invalid_total` /
 *       `sp_quality_candidates_invalid_total`（同一事件只记一个名字）。
 */
std::string validateMmReportEvidence(const Json &jsReport,
                                     const MmEvidenceExpectation &expect,
                                     const MmEvidenceBlobReader &fnReadBlob,
                                     MmEvidenceFailure *pFailure = nullptr);
/**
 * @brief 问题的审核 ID。
 *
 * 公式（逐字固定，不得为窗口数组等新形状改动）：`sha256Hex(report_sha + "/" + rule +
 * "|" + event_id + "|" + stream + "|" + window_us + "/" + ordinal).substr(0, 24)`。
 *
 * - 同一函数服务于核验、Leader 冻结事实、分页与审核，四处必须同源；任一处自造公式都会
 *   让 ID 与流转内 `must_handle_ids` 对不上，审核把有效请求判成 qc_stale 或用到错的事实。
 * - 序号（报告内位置）参与哈希，重复定位项仍唯一；跨报告摘要不同，不会误关联。
 * - 已知限制：`window_us` 是数组，标量文本化为空串，因此窗口不进入哈希；两条仅窗口不同
 *   的问题由尾部序号区分。存量 ID 依赖该行为，改动会让已冻结的审核记录失效。
 *
 * @param strReportSha 报告正文 SHA-256；空串时返回空（调用方按不可判定处理）。
 * @param jsIssue      报告中的问题对象；非对象按全部定位段为空处理。
 * @param u64Ordinal   该问题在报告 `issues[]` 中的位置。
 * @return 24 位小写十六进制 ID。
 */
std::string issueIdFor(const std::string &strReportSha, const Json &jsIssue,
                       uint64_t u64Ordinal);

/**
 * @brief 合并投影的复算结论。
 */
struct MmMergedCoverage {
    /** @brief 合并组数（`merged_count > 1` 的期望投影数）。 */
    uint64_t m_u64GroupCount = 0;
    /** @brief 进入合并组的原始明细条数。 */
    uint64_t m_u64MergedMemberCount = 0;
    /** @brief 内联投影条数（不相交的审核项数量）。 */
    uint64_t m_u64ProjectionCount = 0;
    /** @brief 非空表示投影与明细不满足唯一覆盖或字段事实不一致。 */
    std::string m_strError;
};
/**
 * @brief 校验合并报告的投影是否合法：与明细的唯一覆盖 + 事实一致。
 *
 * 复算 Worker 的确定性分组（`worker/qc/issue_merge.py`），不信任报告自报的窗口与计数。
 *
 * - 分组键：`rule/stream/event_id/severity/category/hard_reject/must_handle/
 *   training_impact/acceptable_limitation`；缺失与显式 false 分属不同组。
 * - 组内按 `(start, end, 原始位置)` 排序，用 running max end 判连通（间隔 ≤1s），
 *   因此同组相交、嵌套、链式相邻窗口都会并入同一投影，不会被误拒。
 * - 期望投影占该组最早成员的位置，窗口为 `[最小 start, 最大 end]`，`merged_count`
 *   为成员数，`reason` 为 `"<首成员 reason>（共 N 处）"`，`evidence_ids` 为按明细顺序
 *   的稳定并集；其余字段沿用首成员。内联列表必须与期望投影逐位相等（位置与内容），
 *   重排会让审核 ID 指向别的问题。
 * - 明细数只受附件预算约束；`merged_count` 是审核项规模口径，与明细条数不同口径。
 *
 * @param jsReport   合并报告正文；`issues_merged` 必须为 true 且内联非空。
 * @param jsDetails  已核验的 `issues_ref` 明细（按分片顺序拼接）。
 * @return 结论；`m_strError` 非空即拒收。
 * @note 纯函数、O(N log N)：一次排序加一次线性分组，不做任意配对。
 */
MmMergedCoverage validateMergedIssueProjection(const Json &jsReport, const Json &jsDetails);

/**
 * @brief 问题集合的流转投影（§7.4）：摘要 + 需人工处理子集。
 *
 * 完整问题只留在报告 Blob；流转/Raft 只保存这些字段。
 */
struct MmIssueDigest {
    /** @brief `{count, must_handle_count, by_rule, id_digest}`。 */
    Json m_jsSummary = Json::object();
    /** @brief 需人工处理的问题对象，最多 200 条；超出时 `m_bTruncated=true`。 */
    Json m_jsMustHandleIssues = Json::array();
    /** @brief 全部需人工处理问题的 ID（上限 5000，超出则 `m_strError` 非空）。 */
    Json m_jsMustHandleIds = Json::array();
    /** @brief 是否因超过 200 条而未保存全部对象。 */
    bool m_bTruncated = false;
    /** @brief 需人工处理问题超过 5000 条：不能重试，需换配置/合并区间/人工拆分。 */
    bool m_bExceedsReviewLimit = false;
    /** @brief 需人工处理问题总数（超限时用于错误信息）。 */
    uint64_t m_u64MustHandleCount = 0;
    /** @brief 非空表示问题列表不可用（非数组或超过审核上限）。 */
    std::string m_strError;
};
/**
 * @brief 需人工处理问题数超过审核上限（5000）的报告错误。
 *
 * 与普通报告无效不同：该错误要求流转进入 `NEEDS_CONFIRMATION`，禁止重试原输入。
 */
class QcReviewLimitError : public std::runtime_error {
public:
    /**
     * @brief 构造超限错误。
     * @param u64MustHandleCount 需人工处理的问题数。
     */
    explicit QcReviewLimitError(uint64_t u64MustHandleCount)
        : std::runtime_error("需人工处理的问题超过审核上限（" +
                             std::to_string(u64MustHandleCount) + " > 5000）"),
          m_u64MustHandleCount(u64MustHandleCount) {}
    /** @brief 触发上限的需处理问题数。 */
    uint64_t m_u64MustHandleCount = 0;
};
/**
 * @brief 把完整问题列表归纳为流转投影（§7.4）。
 *
 * - `must_handle` 缺省视为需处理；只有显式 false 的问题不进入需处理子集。
 * - 需处理对象最多保存 200 条，ID 全量保存；超过 5000 条返回错误而不是截断。
 * - `id_digest` 为排序后 issue_id 列表规范 JSON 的 SHA-256，同集合稳定。
 *
 * @return 摘要与子集；`m_strError` 非空时其余字段不可用。
 */
MmIssueDigest summarizeMmIssues(const Json &jsIssues);
/**
 * @brief 人工语义确认的校验依据（证据契约 §5）。
 */
struct EventConfirmationExpectation {
    /** @brief 已提交事件 ID。 */
    std::set<std::string> m_setEventIds;
    /** @brief 事件集是否可得；false 时只做结构校验，不做覆盖校验。 */
    bool m_bEventSetKnown = false;
    /** @brief 是否要求逐条覆盖（ACCEPT）；false 时只校验已提供项。 */
    bool m_bRequireCoverage = false;
    /** @brief 当前报告 `evidence_index` 中的 evidence_id。 */
    std::set<std::string> m_setEvidenceIds;
    /** @brief 证据集是否可得；false 时 evidence_ids 只做结构校验。 */
    bool m_bEvidenceSetKnown = false;
    /**
     * @brief 是否执行新语义（ACCEPT 只能确认、否定/存疑走对应动作）。
     *
     * 旧解释版本（v1）的命令按旧语义重放：只校验结构与覆盖，不强制新规则。
     */
    bool m_bStrictAcceptSemantics = true;
};
/**
 * @brief 校验审核请求的 `event_confirmations` 与 `empty_event_basis`。
 *
 * - 每项含 `event_id`、三个状态枚举、`evidence_ids`（字符串数组，元素在当前报告证据索引内）
 *   与非空 `reason`。
 * - 要求覆盖时：确认项必须在已提交事件集上一一对应，不允许多、漏、重复。
 * - 已提交事件集为空且要求覆盖时：确认项必须为空，`empty_event_basis` 必须非空且 ≤4096 字节。
 *
 * @return 空串表示通过；否则是面向用户的拒绝原因。
 * @note 不读 MetaState、不读时钟、不抛异常；事件集与证据集由调用方先解析。
 */
std::string validateEventConfirmations(const Json &jsInput,
                                       const EventConfirmationExpectation &expect);
/**
 * @brief 标注定义摘要：冻结配置 `labels[]` 的规范 JSON 的 SHA-256。
 *
 * 只取影响人工语义确认的定义字段：`label_id`、`name`、`event_kind`、`start_definition`、
 * `end_definition`、`arm_requirement`、`allowed_arms`；按 `label_id` 升序排列后取
 * 规范化 JSON，键顺序与标签输入顺序不影响结果。
 *
 * @param jsLabels 冻结配置的 `labels` 数组；缺失或非数组按空数组处理。
 * @return 小写十六进制摘要；同一组定义在任何节点得到同一值。
 */
std::string labelDefinitionsDigest(const Json &jsLabels);
/**
 * @brief 取 schema=2 报告需要在 `qc_ref` 中留存的字段。
 *
 * 只做投影，不重新解释内容：`coverage`、`training_blockers`、`limitations` 原样保留，
 * 结论与问题集合仍由 `decision`/`issues` 承载。schema=1 报告不得调用。
 */
Json mmReportQcRef(const Json &jsReport);
/**
 * @brief 校验索引与单集报告的格式版本配对。
 *
 * 两者必须同为 1 或同为 2：混合会让同一包的核验路径不一致。
 *
 * @return 空串表示版本一致且受支持；否则是拒绝原因。
 * @note 缺省按 1 处理，与旧报告读取路径一致。
 */
std::string validateQcSchemaPair(const Json &jsIndex, const Json &jsReport);

/**
 * @brief `issues_ref` 分块加载结果。
 */
struct MmIssuesChunks {
    bool m_bOk = false;
    std::string m_strError;
    /** @brief 按分片顺序拼接的完整问题列表；不重排、不去重、不修改问题对象。 */
    Json m_jsIssues = Json::array();
    /** @brief 已核验的 `issues_ref` 原文，供 qc_ref 记录定位信息。 */
    Json m_jsRef = Json::object();
};
/**
 * @brief 加载 `issues_ref` 指向的问题分块（分块契约 §2/§3）。
 *
 * - 报告必须带 `issues_ref`，且内联 `issues` 必须是空数组（两者互斥）。
 * - 索引/分片必须是清单精确条目、安全相对路径；sha256/size 与清单一致，正文按调用方的
 *   4MiB 上限读取并复核摘要。
 * - 索引要求 schema_version=1、episode_index 等于目标集、count 与 parts 计数一致；
 *   分片必须与索引同目录，`Σpart.count = index.count = ref.count`，且每片正文条数等于
 *   声明的 count。
 * - 索引与分片声明大小合计 ≤16MiB；全部读取后按分片顺序拼接问题。
 *
 * @param fnReadBlob 读取索引/分片；调用方负责单文件 4MiB 上限，失败即拒绝。
 * @return `m_bOk` 为 false 时 `m_strError` 是拒绝原因；不回退为内联或截断读取。
 * @note 不读 MetaState、不读时钟；文件读取全部经回调。
 */
MmIssuesChunks loadChunkedIssues(const Json &jsReport, const MmEvidenceExpectation &expect,
                                 const MmEvidenceBlobReader &fnReadBlob);

/**
 * @brief 问题分页游标的解码结论。
 */
enum class IssuesCursorStatus {
    kOk,       /**< 结构合法且报告摘要与当前报告一致。 */
    kInvalid,  /**< 不是本接口签发的游标（调用方按 400 处理）。 */
    kStale     /**< 游标属于其他报告（调用方按 409 qc_stale 处理）。 */
};
/** @brief 问题分页游标：报告摘要 + 起始偏移。 */
struct IssuesCursor {
    IssuesCursorStatus m_eStatus = IssuesCursorStatus::kInvalid;
    uint64_t m_u64Offset = 0;
};
/**
 * @brief 一页问题及其分页边界。
 *
 * `m_bOk` 为 false 时 `m_strError` 是面向用户的拒绝原因（偏移越界、报告问题集合非法）。
 */
struct MmIssuesPage {
    bool m_bOk = false;
    std::string m_strError;
    Json m_jsItems = Json::array();
    uint64_t m_u64Total = 0;
    /** @brief true 表示本页之后仍有问题，调用方应给出下一页游标。 */
    bool m_bMore = false;
};
/**
 * @brief 按报告 `issues[]` 原顺序切出一页。
 *
 * @param jsReport  报告正文；只读。
 * @param u64Offset 起始下标；大于总数即非法，不静默返回空页。
 * @param u64Limit  每页条数；必须为正，上限由调用方约束。
 * @param fnOriginalIndex 可选；入参是本页条目在 `issues[]` 里的位置，返回该条在核验
 *        数组里的原始序号，缺省即位置自身。带过滤的分页必须传它，否则同一问题在过滤前后
 *        得到不同 `issue_id`，审核提交时与流转内 `must_handle_ids` 对不上，被判成
 *        `qc_stale`。过滤后的位置不是稳定序号，调用方只能在过滤前记录原始序号再映射，
 *        不能把过滤后偏移当序号用。
 * @return 页内容、总数与是否还有下一页；不重排、不去重、不修改原问题。
 * @note 偏移等于总数是合法边界：返回空页且 `m_bMore=false`。`issue_id` 由 `issueIdFor`
 *       生成，与核验、Leader 冻结事实同源；报告自带 `issue_id` 会被此处的值覆盖。
 *       摘要取 `jsReport.report_sha256`，调用方必须以已核验的正文摘要填它，不能沿用
 *       报告正文里自带的同名字段。
 */
MmIssuesPage mmIssuesPage(const Json &jsReport, uint64_t u64Offset, uint64_t u64Limit,
                          const std::function<size_t(size_t)> &fnOriginalIndex = nullptr);
/**
 * @brief 编码问题分页游标：base64url(JSON{report_sha256, offset})。
 *
 * 游标对客户端不透明；绑定报告摘要使跨报告重放无法续读。
 */
std::string encodeIssuesCursor(const std::string &strReportSha256, uint64_t u64Offset);
/**
 * @brief 解码问题分页游标并与当前报告摘要比对。
 *
 * @param strCursor       客户端回传的不透明游标；空串视为格式非法。
 * @param strReportSha256 当前报告摘要；为空时无法绑定，一律判 stale。
 * @return 结构非法为 kInvalid，摘要不符为 kStale，其余为 kOk 并带偏移。
 * @note 不读 MetaState、不抛异常。
 */
IssuesCursor decodeIssuesCursor(const std::string &strCursor,
                                const std::string &strReportSha256);

/**
 * @brief 配置补丁校验失败的位置与原因。
 *
 * `m_strField` 为空表示整份配置的问题。
 */
struct ConfigError {
    std::string m_strField;
    std::string m_strMessage;
};
/**
 * @brief 校验用户提交的配置补丁。
 *
 * 只接受声明过的九个字段，未知字段直接拒绝；`qc_config_version` 必须在 Worker 已实现的
 * 版本集合内，字节上限与保留期只接受整数，且保留期不得溢出毫秒换算。
 */
std::optional<ConfigError> validateConfigPatch(const Json &jsPatch);
/**
 * @brief 校验合并后的完整配置。
 *
 * 允许服务端写入 `updated_at` / `updated_by`；未知扩展键保留但不使用，不因扩展键阻断读取。
 * 单文件证据上限不得大于总上限。
 */
std::optional<ConfigError> validateConfig(const Json &jsConfig);
/**
 * @brief 校验不可变项目质量配置的结构。
 *
 * - 带 `config_contract_version` 的配置按契约 v1 严格校验（docs/ai-annotation-qc-config-contract.md）：
 *   逐层白名单、枚举、唯一性、索引递增、确认依据与跨字段引用全部在此裁决。
 * - 没有该字段的存量配置按契约 0 走原有结构校验，保持旧配置可启用。
 * - 两版都拒绝配置字符串里的 C0 控制字符（U+0000–U+001F）。
 * - 规范化正文的 128 KiB 上限由 validateProjectConfigSize 在创建/合并边界单独裁决：
 *   存量配置可能超限，读取侧不据此拒绝启用。
 * @return 出错字段与原因；通过返回 nullopt。
 */
std::optional<ConfigError> validateProjectConfig(const Json &jsConfig);
/**
 * @brief 校验项目质量配置规范化正文不超过 128 KiB（UTF-8 字节）。
 *
 * 创建与旧全局配置合并的结果共用；超限返回带字段 `config` 的错误，消息说明上限。
 */
std::optional<ConfigError> validateProjectConfigSize(const Json &jsConfig);
/**
 * @brief 把补丁合并到当前配置并校验合并结果。
 * @param jsBase   当前配置；为空对象时按 defaultConfig 构造。
 * @param jsMerged [out] 仅在返回空时被赋值。
 */
std::optional<ConfigError> mergeConfig(const Json &jsBase, const Json &jsPatch, Json &jsMerged);
/**
 * @brief 读取并校验生效配置。
 * @param jsConfig [out] 校验通过的配置。
 * @param strError [out] 面向用户的错误原因，含出错字段名。
 * @return 配置缺失或校验失败返回 false；此时应阻止新的质检任务，不用缺省值顶替。
 */
bool loadConfig(MetaState &meta, Json &jsConfig, std::string &strError);
/**
 * @brief 识别旧 config-update 中“字段存在但类型错误、旧代码会抛异常”的窄场景。
 * @param strField [out] 命中的字段名。
 * @return 只覆盖 `qc_config_version` 与四个版本字符串字段，不看其它字段。
 */
bool hasLegacyInvalidConfigField(const Json &jsInput, std::string &strField);

/**
 * @brief 清单停用时撤回时间的裁决结果。
 *
 * `m_bRestartedRetention` 为 true 表示原停用时间缺失或非法，按当前时间补录并重新起算保留期。
 */
struct WithdrawTime {
    bool m_bOk = false;
    std::string m_strError;
    int64_t m_i64WithdrawnAtMs = 0;
    bool m_bRestartedRetention = false;
};
/**
 * @brief 计算清单的撤回时间。
 * @param i64NowMs 命令时间（毫秒 epoch）；必须为正。
 * @return 只有状态 FROZEN 的清单可停用：交付状态为 ACTIVE 或缺失时取 `i64NowMs`；
 *         已 WITHDRAWN 且时间有效时沿用原值，时间缺失或非法时按 `i64NowMs` 补录并置
 *         `m_bRestartedRetention`；其余交付状态返回错误。
 */
WithdrawTime resolveWithdrawTime(const Json &jsSnapshot, int64_t i64NowMs);
/**
 * @brief purge 保留期裁决结果。
 */
struct RetentionDecision {
    bool m_bAllowed = false;
    std::string m_strError;
};
/**
 * @brief 判断已停用的冻结清单是否已过保留期。
 * @param i64RetentionDays 保留期（天），负值或溢出毫秒换算即拒绝。
 * @return 只有状态 FROZEN 且交付状态 WITHDRAWN 的清单才可能通过；停用时间缺失、当前时间
 *         早于停用时间、未满保留期均返回 false 并给出原因。
 */
RetentionDecision checkPurgeRetention(const Json &jsSnapshot, int64_t i64NowMs,
                                      int64_t i64RetentionDays);
/**
 * @brief 清单身份记录键 `training/snapshot-id/<project>/<id>`。
 *
 * 记录随 meta CF 快照一起复制。
 */
std::string snapshotIdentityKey(const std::string &strProjectId, const std::string &strSnapshotId);
}  // namespace sp::engine::workflow
