/**
 * 标注、QC 与抽检的契约类型。
 *
 * - 标注事件坐标为整数微秒，区间为 [start_us, end_us)；瞬时事件两端相等。
 * - v1 与 v2 的差异用可空字段表达：从 v1 文件读出的字段为 null，不做写回。
 */

/** 标注准备状态机；READY 之前不能进入编辑。 */
export interface AnnotationPreparation {
  state:
    | "UNPREPARED"
    | "QUEUED"
    | "RUNNING"
    | "READY"
    | "FAILED";
  task_id?: string | null;
  progress?: number;
  error?: string | null;
  preview_package_id?: string | null;
  preview_version?: number | null;
  index_blob_id?: string | null;
}

/** 单个包的标注能力与准备状态；能力以 `enabled` 为准，不能按请求是否成功推断。 */
export interface AnnotationStatus {
  enabled: boolean;
  package_id: string;
  version: number;
  reason?: string | null;
  source_version?: number;
  latest_version?: number;
  can_edit?: boolean;
  dataset_root?: string;
  preparation?: AnnotationPreparation;
}

/** 事件类型：区间或瞬时点。 */
export type AnnotationEventKind = "interval" | "point";

/** 事件 attrs（§4.2 v2）：臂归属与关键物体；未知键或非法值服务端返回 422 invalid_annotation。 */
export type AnnotationArm = "left" | "right" | "both";

/** 事件的附加标注；两个字段都可缺省。 */
export interface AnnotationEventAttrs {
  arm?: AnnotationArm;
  object_id?: string;
}

/**
 * 标注事件（§4.2）。
 *
 * - 区间为 [start_us, end_us)，瞬时事件 `start_us === end_us`，单位微秒。
 * - v2 起增加 `record: "event"`（服务端序列化时固定写入）与可选 attrs。
 */
export interface AnnotationEvent {
  event_id: string;
  kind: AnnotationEventKind;
  // 标签可缺省：片段标签（clip label）就是事件自己的 `note`。缺省时提交会被服务端
  // 以 `label_not_promoted` 拒绝，直到客户端把 note 提升为项目标签并回绑本事件。
  // 存在时仍必须是 32 位小写十六进制。
  label_id?: string;
  // 读取已发布 JSONL 时服务端附带固化名称；草稿事件可缺省。
  label_name?: string;
  start_us: number;
  end_us: number;
  note?: string;
  attrs?: AnnotationEventAttrs;
}

/** 结果四值（方案 §6.3/§11.1）；服务端接受 null 以兼容旧客户端，工作台界面设为必填。 */
export type AnnotationOutcome = "success" | "partial_success" | "failure" | "ambiguous";

/**
 * 失败原因受控词表（方案 §6.3，11 项固定）。
 *
 * - 与 episode 记录校验同源于 src/annotation/model.ts（纯逻辑模块，无运行时依赖）。
 */
export type AnnotationFailureReason =
  | "missed_grasp" | "slip" | "wrong_object" | "wrong_place" | "collision"
  | "occlusion" | "out_of_reach" | "planning_error" | "operator_error"
  | "hardware_error" | "unknown";

/** 一条失败记录；`at_us` 为失败时刻（微秒），可缺省。 */
export interface AnnotationFailure {
  reason: AnnotationFailureReason | string;
  at_us?: number | null;
}

/**
 * episode 记录（方案 §11.1）：JSONL v2 的首行，任何 episode 都有，包括空集。
 *
 * - 从 v1 文件读出时各字段为 null，属于上转换，不回写文件。
 */
export interface AnnotationEpisodeRecord {
  instruction?: {
    text?: string | null;
    lang?: string | null;
    source?: "annotator" | "dataset" | "station_sidecar" | null;
  } | null;
  outcome?: AnnotationOutcome | null;
  failures?: AnnotationFailure[] | null;
  ontology_version?: string | null;
}

export interface AnnotationLabel {
  label_id?: string | null;
  name: string;
  color: string;
  active: boolean;
}

export interface AnnotationLabelSet {
  revision: number;
  labels: AnnotationLabel[];
}

/**
 * 当前有效租约的可读视图（§4.2/§7）。
 *
 * - 只给领取者的显示名与到期时间，不含令牌与草稿；无有效租约时服务端返回 `{}`。
 */
export interface AnnotationLeaseView {
  display_name?: string;
  expires_at?: string;
}

/** 服务端保存的草稿来源，只能通过服务端解析已校验 AI 候选生成。 */
export interface AnnotationAiSource {
  readonly event_id: string;
  readonly task_id: string;
  readonly window_id: string;
  readonly suggestion_id: string;
  readonly result_digest: string;
  readonly state?: "ATTACHED" | "REMOVED";
  readonly review_required?: boolean;
  readonly reason?: string;
}

/**
 * 单集在某版本下的标注视图。
 *
 * - `events` 是草稿或已发布事件；`lease` 缺省表示当前无人持有。
 */
export interface AnnotationEpisodeView {
  package_id: string;
  version: number;
  episode_index: number;
  published_version: number;
  lease?: AnnotationLeaseView;
  // v2：episode 记录（§11.1）。由 v1 文件读出时各字段为 null。
  episode?: AnnotationEpisodeRecord | null;
  events: AnnotationEvent[];
  ai_sources?: readonly AnnotationAiSource[];
}

/** 领取租约的结果：令牌、到期时间、草稿修订号与当前草稿事件。 */
export interface AnnotationClaim {
  lease_token: string;
  expires_at: string;
  // §8.1：服务端以本响应最终 expires_at 与服务器此刻计算的剩余租约毫秒（非负整数）。
  // 旧服务端可能没有该字段；存在但非法属协议错误（见 annotation/model.ts:parseLeaseRemaining）。
  lease_remaining_ms?: number;
  draft_revision: number;
  episode_published_version: number;
  // v2：episode 记录（§11.1）；有草稿时取草稿里的记录。
  episode?: AnnotationEpisodeRecord | null;
  draft: AnnotationEvent[];
  ai_sources?: readonly AnnotationAiSource[];
}

/** 续租结果：新的到期时间与剩余租约。 */
export interface AnnotationRenewResult {
  expires_at: string;
  // §8.1：返回 apply 生效期限对应的剩余毫秒，不用可能陈旧的预填值代替。
  lease_remaining_ms?: number;
}

export interface AnnotationDraftResult {
  draft_revision: number;
  saved_at: string;
  events?: AnnotationEvent[];
  ai_sources?: readonly AnnotationAiSource[];
  review_required_event_ids?: readonly string[];
}

export interface AnnotationAiImportResult {
  draft_revision: number;
  events: AnnotationEvent[];
  ai_sources: readonly AnnotationAiSource[];
  imported_ids: readonly string[];
}

/** 服务端保存的草稿来源，只能通过服务端解析已校验 AI 候选生成。 */
export interface AnnotationAiSource {
  readonly event_id: string;
  readonly task_id: string;
  readonly window_id: string;
  readonly suggestion_id: string;
  readonly result_digest: string;
  readonly state?: "ATTACHED" | "REMOVED";
  readonly review_required?: boolean;
  readonly reason?: string;
}

/**
 * 导入固定候选 ID 的结果（POST …/ai-import）。
 *
 * 客户端只提交候选 ID，不拼事件或来源；事件与来源由服务端解析后合并进草稿。
 */
export interface AnnotationAiImportResult {
  draft_revision: number;
  events: AnnotationEvent[];
  ai_sources: readonly AnnotationAiSource[];
  imported_ids: readonly string[];
}

export interface AnnotationSubmitResult {
  workflow?: import("../workflow").QualityFlow;
  package_id: string;
  version: number;
  manifest_digest: string;
  submission_id: string;
  published_at: string;
}

/** 提交时携带的 review 上下文（§5），仅用于 ADJUST / RELABEL；服务端填写的字段不可提供。 */
export type AnnotationReviewDecision = "ADJUST" | "RELABEL";
export type AnnotationAdjustBasis = "visual" | "evidence" | "other";
export interface AnnotationQcRef {
  package_id: string;
  version: number;
  annotation_digest: string;
  qc_rule_version?: string;
}
export interface AnnotationReviewContext {
  decision: AnnotationReviewDecision;
  rule_ids?: string[];
  adjust_basis?: AnnotationAdjustBasis;
  reason?: string;
  qc_ref?: AnnotationQcRef;
}

/** 不修改事件的审核决策（§5，POST …/reviews）。 */
export type AnnotationReviewDecisionRequest = {
  decision: "ACCEPT" | "REJECT_DATA" | "ESCALATE";
  rule_ids?: string[];
  adjust_basis?: AnnotationAdjustBasis;
  reason?: string;
  qc_ref?: AnnotationQcRef;
};
export interface AnnotationReviewResult {
  review_id: string;
  review_seq: number;
  recorded_at: string;
}

/** 审核记录（§11.5）；GET …/reviews 与 QC 快照共用这一形状。 */
export interface AnnotationReviewRecord {
  schema_version?: number;
  review_id: string;
  review_seq: number;
  episode_index: number;
  reviewer_id?: string;
  annotator_id?: string;
  created_at?: string;
  decision: string;
  rule_ids?: string[];
  adjust_basis?: AnnotationAdjustBasis | null;
  reason?: string | null;
  qc_ref?: AnnotationQcRef | null;
  old_annotation_digest?: string | null;
  new_annotation_digest?: string | null;
  submission_id?: string | null;
}

export interface AnnotationReviewPage {
  items: AnnotationReviewRecord[];
  next_cursor?: string | null;
}

/** 按 episode 列出的标注状态（§5）；审核队列的数据来源。 */
export interface AnnotationEpisodeStatus {
  episode_index: number;
  // 该 episode 记录上的发布版本：最近一次提交产生的源包版本，0 表示从未提交。
  // 与 GET …/episodes/{e} 读历史版本时的 `published_version`（版本相关）语义不同，
  // 故沿用 claim/submit 的同名 `episode_published_version`，避免同名两义（api.md）。
  episode_published_version: number;
  has_draft: boolean;
  draft_revision: number;
  draft_saved_at: string | null;
  annotator_id?: string;
  review_seq: number;
  lease: AnnotationLeaseView;
}

export interface AnnotationEpisodeStatusPage {
  items: AnnotationEpisodeStatus[];
  next_cursor?: string | null;
}

/** QC 结果（§11.2/§11.3）：QC 派生包内的索引与单 episode 报告。 */
export interface QcIssueView {
  rule: string;
  severity: string;
  reason: string;
  event_id?: string;
  event_type?: string;
  s_event?: number;
  jump_to_us?: number;
  window_us?: number[];
  arm?: string;
}

export interface QcEventView {
  event_id?: string;
  event_type?: string;
  arm?: string;
  s_event?: number;
  classes_available?: string[];
  start_error_ms?: number | null;
  end_error_ms?: number | null;
  temporal_iou?: number | null;
  evidence?: { start_us: number | null; end_us: number | null;
               markers?: Record<string, number> };
}

/** 一项检查覆盖（schema=2 报告 §7.1）；未执行的项必须显式出现，不能靠缺项表示。 */
export interface QcCoverageItem {
  stream: string;
  rule: string;
  execution: "completed" | "not_applicable" | "insufficient" | "not_run" | "error" | string;
  result: "clear" | "finding" | "unknown" | string;
  valid_start_us?: number | null;
  valid_end_us?: number | null;
  gaps_us?: number[][] | null;
  sample_count?: number | null;
  reason?: string | null;
}

/** schema=2 报告的运行身份；旧报告没有该对象。 */
export interface QcRunIdentity {
  project_id?: string;
  package_id?: string;
  episode_index?: number;
  submission_id?: string;
  round?: number;
  generation?: number;
  attempt?: number;
  task_id?: string;
}

export interface QcEpisodeReport {
  schema_version: number;
  episode_index: number;
  annotation_digest: string;
  decision: "PASS" | "REVIEW" | "REJECT";
  priority: string;
  scores: Record<string, number>;
  events: QcEventView[];
  issues: QcIssueView[];
  // Worker 写在报告 JSON 里的内部元数据（下划线键），服务端原样保存。
  // `_reasons` 是判定原因原文：B1 之前生成的 REJECT 报告可能只有它、issues 为空；
  // `_hints` 是提示级原因，不参与判定。二者都不进报告 schema（§7.3 / QC-03）。
  _reasons?: string[];
  _hints?: string[];
  // schema=2 增量（§7.1）；schema=1 报告没有这些字段。
  mode?: string;
  identity?: QcRunIdentity;
  configuration?: { config_id?: string; config_digest?: string;
                    qc_rule_version?: string; extractor_version?: string };
  execution?: { status?: string; worker_version?: string; converter_version?: string };
  coverage?: QcCoverageItem[];
  limitations?: { code: string; detail: string }[];
  training_blockers?: string[];
}

/** 抽检与置信区间报表（方案 §10.2，C-3）；对应 QC 包内 `qc/sampling.json`。 */
export interface SamplingLayerStat {
  pool: number;
  pass: number;
  reject: number;
  review: number;
  coldstart: number;
  selected: number;
  audited: number;
}

export interface SamplingEpisodeRow {
  episode_index: number;
  decision: string;
  score: number | null;
  s_event: number | null;
  priority?: string | null;
  task?: string | null;
  robot?: string | null;
  operator?: string | null;
  coldstart: boolean;
  selected_for_audit: boolean;
  blind: boolean;
  reviewed_decision?: string | null;
}

export interface SamplingReport {
  schema_version: number;
  stage: string;
  ratios: { pass: number; reject: number; blind: number };
  pools: { pass: number; reject: number; review: number };
  audited: { pass: number; reject: number };
  errors: { pass: number; reject: number };
  miss_rate_upper_95: number | null;
  false_kill_rate_upper_95: number | null;
  acceptance: { target_upper: number; miss_rate_ok: boolean | null;
                false_kill_rate_ok: boolean | null };
  selected: { pass: number[]; reject: number[] };
  blind: number[];
  adjust_basis: Record<string, number>;
  layers: Record<string, SamplingLayerStat>;
  episodes: SamplingEpisodeRow[];
}

export interface QcIndex {
  schema_version: number;
  source: { package_id?: string; version?: number };
  qc_rule_version?: string;
  robot_profile_version?: string;
  episodes: {
    episode_index: number;
    decision: string;
    score: number;
    annotation_digest: string;
    outcome?: string | null;
    priority: string;
  }[];
}

/** 预览索引（`previews/index.json`，§3.2）；仅在准备状态 READY 后存在。 */
export interface AnnotationPreviewEpisode {
  episode_index: number;
  frame_count: number;
  duration_us: number;
  frame_timestamps_us: number[];
  cameras: Record<string, string>;
  // 相机名 → 该路可播放时长（µs）。缺帧/末帧早于 episode 终点时小于
  // duration_us；前端超出范围后保持末帧（§3.2）。旧索引可缺省。
  camera_durations_us?: Record<string, number>;
  fps?: number | null;
  task_index?: number | null;
  task?: string | null;
  tasks?: string[];
}

export interface AnnotationPreviewIndex {
  schema_version: number;
  cameras?: string[];
  fps?: number;
  tasks?: string[];
  task_pending?: boolean;
  episodes: AnnotationPreviewEpisode[];
}

/** 轻量摘要：不含每集 `frame_timestamps_us`，避免浏览器整包下载索引。 */
export interface AnnotationPreviewSummary {
  schema_version: number;
  package_id: string;
  version: number;
  source_version: number;
  cameras?: string[];
  fps?: number;
  tasks?: string[];
  task_pending?: boolean;
  episodes: Omit<AnnotationPreviewEpisode, "frame_timestamps_us">[];
}

export interface AnnotationPreviewEpisodeResult {
  package_id: string;
  version: number;
  source_version: number;
  episode: AnnotationPreviewEpisode;
}

// 稳定序列化：键排序后输出，保证同一业务输入得到同一字节串。
