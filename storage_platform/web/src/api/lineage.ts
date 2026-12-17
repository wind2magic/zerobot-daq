/**
 * 数据血缘（lineage v1）HTTP 客户端。
 *
 * 契约来源：docs/data-lineage-design.md §11、§13.3、§15.2、§17.6 与
 * docs/contracts/lineage-v1.schema.json 的同名 $defs。本文件只做协议翻译：
 * - 类型与服务端字段一一对应，不在这里复制业务裁决（状态机、权限、limit 范围由服务端定）。
 * - 所有写请求带 `Idempotency-Key`（血缘写操作与 trace/impact POST 的硬要求）。
 *   缺省键由「方法 + 路径 + 请求体」派生：同一意图重试自动复用同一键，
 *   输入变化自然落到新键；不使用 `crypto.randomUUID()`（内网明文 HTTP 下不可用）。
 * - 每个请求固定本页项目与登录用户（X-Project-ID / X-User-ID）；非安全方法带 CSRF。
 * - 错误按 §11.2 的 code 分类，不按 message 判分支；`details` 同时摊平顶层内层，
 *   调用方读 `requested_registration_seq` 等字段不必关心封套层数。
 * - 导出发起带认证/项目头的受控请求，拿到字节后由调用方下载：裸 `<a href>` 无法携带
 *   `X-Project-ID`，401/403/410 只会得到浏览器错误页；这里按 §11.2 的 code 报错，并
 *   透传 Content-Type/Content-Disposition，不以响应字节摘要替代 report_sha256。
 * - 项目绑定：服务端血缘路由是 `AuthMode::kSession`，**只在 Cookie/程序会话里读
 *   `X-Project-ID` 的是 kLegacyOrSession 路由**；本客户端仍逐请求发项目头（写请求必须
 *   与之一致），但不宣称它是项目隔离手段——项目边界由服务端会话裁决。
 */

import { SpApiError } from "./models";
import { composeRequestSignal, kRequestTimeoutMs } from "./requestSignal";

// ---------------------------------------------------------------------------
// 标识与枚举
// ---------------------------------------------------------------------------

/** 平台不透明 ID：32 位小写十六进制（$defs/id）。 */
export type LineageId = string;
/** SHA-256 摘要：64 位小写十六进制（$defs/sha256）。 */
export type LineageSha256 = string;
/** 外部业务身份：1–256 字符，允许 `/` 等分段（$defs/business_id）。 */
export type LineageBusinessId = string;

/** 查询方向：由路由固定，请求体不带方向。 */
export type LineageDirection = "TRACE" | "IMPACT";

/** 用途过滤（query_create.purposes）。 */
export type LineagePurpose =
  | "source"
  | "snapshot"
  | "declared"
  | "train"
  | "val"
  | "test"
  | "deployment"
  | "runtime";

/** 关系类型（relation_type）。 */
export type LineageRelationType =
  | "stored_as"
  | "converted_to"
  | "derived_from"
  | "materialized_in"
  | "annotated_as"
  | "checked_by"
  | "reviewed_by"
  | "snapshot_contains"
  | "snapshot_uses_evidence"
  | "declared_input_of_run"
  | "consumed_by_run"
  | "consumed_for_train"
  | "used_for_val"
  | "used_for_test"
  | "excluded_from_run"
  | "produced_checkpoint"
  | "evaluated_checkpoint"
  | "proposed_as_candidate"
  | "approved_as_candidate"
  | "declared_release_source"
  | "adapted_to_release"
  | "requires_runtime"
  | "targeted_by_deployment"
  | "operated_service"
  | "loaded_by_service"
  | "used_by_episode"
  | "initialized_from"
  | "resumed_from";

/** 影响分类（classification）。 */
export type LineageClassification =
  | "CONFIRMED_EPISODE_USE"
  | "CONFIRMED_LOAD"
  | "CONFIRMED_TRAIN_USE"
  | "DECLARED_SOURCE"
  | "ENVIRONMENT"
  | "EVALUATION_ONLY"
  | "EXCLUDED"
  | "PLANNED_TARGET"
  | "RUN_USAGE_ONLY"
  | "SNAPSHOT_ONLY"
  | "SOURCE";

/** 训练依据（impact.training_basis）。 */
export type LineageTrainingBasis =
  | "UNKNOWN"
  | "DECLARED"
  | "RUN_USAGE_ONLY"
  | "CONFIRMED"
  | "EVALUATION_ONLY"
  | "EXCLUDED"
  | "NOT_APPLICABLE";

/** 运行依据（impact.runtime_basis）。 */
export type LineageRuntimeBasis =
  | "UNKNOWN"
  | "TARGET_ONLY"
  | "LOAD_REPORTED"
  | "EPISODE_USE_REPORTED"
  | "NOT_APPLICABLE";

/** 关系输入角色（input_role）。 */
export type LineageInputRole =
  | "ADMISSION"
  | "OBSERVATION"
  | "ACTION_TARGET"
  | "INSTRUCTION"
  | "ANNOTATION_TARGET"
  | "UNKNOWN";

/** 关系 scope（scope）。 */
export type LineageScope = "RECORD" | "RUN" | "CHECKPOINT";

/** 节点主体定义状态（node.state）。 */
export type LineageNodeState = "KNOWN" | "PENDING_REFERENCE" | "CONFLICT";

/** 任务状态（task_state）。 */
export type LineageTaskState =
  | "QUEUED"
  | "RUNNING"
  | "SUCCEEDED"
  | "PARTIAL"
  | "FAILED"
  | "CANCELED";

/** 逐项接收状态（item_status）。 */
export type LineageItemStatus =
  | "accepted"
  | "already_received"
  | "pending_reference"
  | "invalid"
  | "conflict"
  | "unsupported"
  | "canceled";

/** 逐项原因码（item_reason）。 */
export type LineageItemReason =
  | "FILE_MISSING"
  | "HASH_MISMATCH"
  | "INVALID_PAYLOAD"
  | "UNSUPPORTED_PARSER"
  | "FORBIDDEN_RECORD_TYPE"
  | "REFERENCE_MISSING"
  | "IMMUTABLE_CONFLICT"
  | "PARALLEL_CORRECTION"
  | "INVALID_CORRECTION"
  | "NATIVE_SOURCE_DELETED"
  | "TASK_CANCELED";

/** 遍历截断原因（truncation_reason）。 */
export type LineageTruncationReason =
  | "DEPTH_LIMIT"
  | "NODE_LIMIT"
  | "EDGE_LIMIT"
  | "SCAN_LIMIT"
  | "TIME_LIMIT"
  | "BYTE_LIMIT";

/** 补登记状态（capability.backfill_state）。 */
export type LineageBackfillState = "NOT_STARTED" | "RUNNING" | "COMPLETE" | "PARTIAL";

/** 导出格式：服务端只接受这两个固定值。 */
export type LineageExportFormat = "json" | "csv";

// ---------------------------------------------------------------------------
// 实体引用（entity_ref）
// ---------------------------------------------------------------------------

/** 具名实体：episode/run/snapshot/review/evaluation/candidate/release/runtime/deployment/service。 */
export interface LineageNamedRef {
  kind:
    | "episode"
    | "run"
    | "snapshot"
    | "review"
    | "evaluation"
    | "candidate"
    | "release"
    | "runtime"
    | "deployment"
    | "service";
  id: LineageBusinessId;
  digest?: LineageSha256;
}

/** 已发布数据包固定版本。 */
export interface LineagePackageRef {
  kind: "package";
  id: LineageId;
  version: number;
  digest?: LineageSha256;
}

/** 派生 episode 固定版本与集号。 */
export interface LineageDerivedRef {
  kind: "derived_episode";
  id: LineageId;
  version: number;
  episode_index: number;
  digest?: LineageSha256;
}

/** 标注/质检固定身份；摘要必填（§17.2）。 */
export interface LineageAnnotationRef {
  kind: "annotation" | "qc";
  id: LineageId;
  version: number;
  episode_index: number;
  digest: LineageSha256;
}

/** 训练检查点：run/attempt/step + 清单摘要。 */
export interface LineageCheckpointRef {
  kind: "checkpoint";
  run_id: LineageBusinessId;
  attempt_id: LineageBusinessId;
  step: number;
  digest: LineageSha256;
}

/** 严格实体引用：不接受昵称或 latest。 */
export type LineageEntityRef =
  | LineageNamedRef
  | LineagePackageRef
  | LineageDerivedRef
  | LineageAnnotationRef
  | LineageCheckpointRef;

// ---------------------------------------------------------------------------
// 能力与限制
// ---------------------------------------------------------------------------

/** capability.limits（服务端固定常量）。 */
export interface LineageLimits {
  max_depth_default: number;
  max_depth: number;
  max_nodes_default: number;
  max_nodes: number;
  max_edges_default: number;
  max_edges: number;
  max_scan_edges: number;
  query_timeout_ms: number;
  max_report_bytes: number;
  max_index_bytes: number;
  max_records_per_import: number;
}

/** GET /v1/lineage/capability。 */
export interface LineageCapability {
  enabled: boolean;
  command_version: 11;
  /**
   * 全局 lineage feature 的原子 outbox 激活标记。旧服务端可省略；该值不是每个项目的
   * 独立开关，项目能力读取只是回显全局标记。
   */
  atomic_outbox?: boolean;
  automatic_registration: boolean;
  external_import: boolean;
  supported_kinds: string[];
  limits: LineageLimits;
  registration_seq: number;
  index_watermark: number;
  backfill_state: LineageBackfillState;
}

// ---------------------------------------------------------------------------
// 查询请求 / 报告 / 页面
// ---------------------------------------------------------------------------

/** query_create。 */
export interface LineageQueryCreate {
  root: LineageEntityRef;
  purposes?: LineagePurpose[];
  max_depth?: number;
  max_nodes?: number;
  max_edges?: number;
  limit?: number;
  as_of_registration_seq?: number;
}

/** node。 */
export interface LineageNode {
  node_id: LineageId;
  ref: LineageEntityRef;
  state: LineageNodeState;
}

/** edge。 */
export interface LineageEdge {
  relation_id: LineageId;
  type: LineageRelationType;
  from_node_id: LineageId;
  to_node_id: LineageId;
  evidence_ids: LineageId[];
  fact_sha256: LineageSha256;
  scope: LineageScope;
  input_roles: LineageInputRole[];
  valid_from_seq: number;
  valid_to_seq: number | null;
}

/** query_gap。 */
export interface LineageQueryGap {
  node_id: LineageId | null;
  evidence_id: LineageId | null;
  code: string;
  message: string;
}

/** impact。 */
export interface LineageImpact {
  entity: LineageEntityRef;
  classification: LineageClassification;
  training_basis: LineageTrainingBasis;
  runtime_basis: LineageRuntimeBasis;
  is_inherited: boolean;
  input_roles: LineageInputRole[];
  path: LineageId[];
  evidence_ids: LineageId[];
  gap_codes: string[];
}

/** coverage。 */
export interface LineageCoverage {
  scope: "REGISTERED_EVIDENCE";
  native_backfill_state: LineageBackfillState;
  usage: "complete" | "partial" | "unknown" | "not_applicable";
  /** 已知训练成员数；0 是真实计数，不代表"没有消费记录"。 */
  known_training_members: number;
  /** 已确认训练成员数；null = 尚未收到使用回传（未知，不是 0）。 */
  confirmed_training_members: number | null;
  /** 其余未知成员数；null = 未知。 */
  unconfirmed_training_members: number | null;
  reasons: string[];
}

/** query_counts：服务端完整已枚举计数。 */
export interface LineageQueryCounts {
  nodes: number;
  edges: number;
  gaps: number;
  impacts: number;
}

/** availability_item：当前文件可读性（报告之外重新核查）。 */
export interface LineageAvailabilityItem {
  evidence_id: LineageId;
  state: "available" | "deleted" | "missing" | "unreadable";
  reason: string | null;
}

/** availability_overlay。 */
export interface LineageAvailabilityOverlay {
  checked_at: string;
  items: LineageAvailabilityItem[];
}

interface LineageQueryMeta {
  query_id: LineageId;
  project_id: LineageId;
  direction: LineageDirection;
  root: LineageEntityRef;
  purposes: LineagePurpose[];
  as_of_registration_seq: number;
  observed_at: string;
  coverage: LineageCoverage;
  counts: LineageQueryCounts;
  truncated: boolean;
  truncation_reasons: LineageTruncationReason[];
}

/** query_report：持久报告（导出 JSON 内嵌）。 */
export interface LineageQueryReport extends LineageQueryMeta {
  schema_version: 1;
  nodes: LineageNode[];
  edges: LineageEdge[];
  gaps: LineageQueryGap[];
  impacts: LineageImpact[];
}

/** query_page：固定报告的一页（分页按 nodes/edges/gaps/impacts 顺序展平）。 */
export interface LineageQueryPage extends LineageQueryMeta {
  nodes: LineageNode[];
  edges: LineageEdge[];
  gaps: LineageQueryGap[];
  impacts: LineageImpact[];
  revision: number;
  report_sha256: LineageSha256;
  next_cursor: string | null;
  has_next_page: boolean;
  availability_overlay: LineageAvailabilityOverlay;
}

/** query_export：JSON 导出体。 */
export interface LineageQueryExport {
  report: LineageQueryReport;
  report_sha256: LineageSha256;
  availability_overlay: LineageAvailabilityOverlay;
}

/** query_tombstone：报告清理后的墓碑。 */
export interface LineageQueryTombstone {
  query_id: LineageId;
  revision: number;
  purged_at: string;
  reason: string;
}

// ---------------------------------------------------------------------------
// 导入任务
// ---------------------------------------------------------------------------

/** 固定来源版本（source_ref）。 */
export interface LineageSourceRef {
  package_id: LineageId;
  version: number;
  manifest_digest: LineageSha256;
}

/** import_create。 */
export interface LineageImportCreate {
  source_ref: LineageSourceRef;
  index_path: string;
  index_sha256: LineageSha256;
  transfer_manifest_path: string;
  transfer_manifest_sha256: LineageSha256;
  transfer_id: LineageBusinessId;
}

/** task_action（cancel/retry/purge）。 */
export interface LineageTaskAction {
  expected_revision: number;
  reason: string;
}

/** item_counts：首次与当前分别上报。 */
export type LineageItemCounts = Record<LineageItemStatus, number>;

/** import_task。 */
export interface LineageImportTask {
  import_id: LineageId;
  project_id: LineageId;
  revision: number;
  state: LineageTaskState;
  source_ref: LineageSourceRef;
  transfer_id: LineageBusinessId;
  processed: number;
  total: number;
  initial_counts: LineageItemCounts;
  current_counts: LineageItemCounts;
  attempt: number;
  max_attempts: 3;
  cancel_requested: boolean;
  last_error_code: string | null;
  created_at: string;
  started_at: string | null;
  completed_at: string | null;
}

/** import_item：首次 status 与当前 status 分开。 */
export interface LineageImportItem {
  import_id: LineageId;
  index_ordinal: number;
  record_type: string;
  record_id: LineageBusinessId;
  initial_status: LineageItemStatus;
  status: LineageItemStatus;
  reason_code: LineageItemReason | null;
  record_sha256: LineageSha256 | null;
  evidence_id: LineageId | null;
  registration_seq: number | null;
  revision: number;
}

interface LineageListMeta {
  next_cursor: string | null;
  watermark: number;
  observed_at: string;
  truncated: boolean;
}

/** import_list。 */
export interface LineageImportList extends LineageListMeta {
  items: LineageImportTask[];
}

/** item_list。 */
export interface LineageItemList extends LineageListMeta {
  items: LineageImportItem[];
}

// ---------------------------------------------------------------------------
// 证据
// ---------------------------------------------------------------------------

/** source_locator：源材料在包内的定位。 */
export interface LineageSourceLocator {
  path: string;
  sha256: LineageSha256;
  locator:
    | { kind: "json_pointer"; value: string }
    | { kind: "jsonl_line"; value: number };
}

/** producer。 */
export interface LineageProducer {
  component: string;
  version: string;
}

/** native_source_ref：平台内部固定副本。 */
export type LineageNativeSourceRef =
  | { kind: "SNAPSHOT_EXPORT"; snapshot_id: LineageBusinessId; sha256: LineageSha256 }
  | {
      kind: "WORKFLOW_HISTORY";
      package_id: LineageId;
      episode_index: number;
      review_id: LineageBusinessId;
      review_seq: number;
      sha256: LineageSha256;
    }
  | {
      kind: "PACKAGE_MANIFEST";
      package_id: LineageId;
      version: number;
      manifest_digest: LineageSha256;
      sha256: LineageSha256;
    };

/** evidence_history：接收/复核/取代/冲突/处理历史。 */
export interface LineageEvidenceHistory {
  registration_seq: number;
  event: "RECEIVED" | "RECONCILED" | "SUPERSEDED" | "CONFLICT" | "RESOLVED";
  at: string;
  actor_id: LineageBusinessId;
  reason: string | null;
}

/** GET /v1/lineage/evidence/{id}。 */
export interface LineageEvidenceRecord {
  evidence_id: LineageId;
  source_ref: LineageSourceRef | null;
  source: LineageSourceLocator;
  producer: LineageProducer;
  record_id: LineageBusinessId;
  record_type: string;
  record_sha256: LineageSha256;
  first_received_at: string;
  last_received_at: string;
  integrity: "passed" | "failed" | "unavailable";
  consistency: "consistent" | "pending_reference" | "conflict" | "invalid";
  availability: LineageAvailabilityItem;
  history: LineageEvidenceHistory[];
  native_ref: LineageNativeSourceRef | null;
}

// ---------------------------------------------------------------------------
// 矛盾
// ---------------------------------------------------------------------------

/** conflict_resolution。 */
export interface LineageConflictResolution {
  expected_revision: number;
  decision: "SELECT_DECLARATION" | "REJECT_ALL";
  selected_record_sha256: LineageSha256 | null;
  reason: string;
}

/** resolution_record：已记录的人工决定。 */
export interface LineageResolutionRecord {
  revision: number;
  decision: "SELECT_DECLARATION" | "REJECT_ALL";
  selected_record_sha256: LineageSha256 | null;
  reason: string;
  actor_id: LineageId;
  recorded_at: string;
  registration_seq: number;
}

/** conflict_variant：冲突双方（或以上）各自依据。 */
export interface LineageConflictVariant {
  record_sha256: LineageSha256;
  evidence_id: LineageId;
  record_id: LineageBusinessId;
  producer: LineageProducer;
}

/** conflict_record。 */
export interface LineageConflictRecord {
  conflict_id: LineageId;
  project_id: LineageId;
  revision: number;
  subject: LineageEntityRef;
  state: "OPEN" | "RESOLVED";
  reason_code: "IMMUTABLE_CONFLICT" | "PARALLEL_CORRECTION";
  variants: LineageConflictVariant[];
  history: LineageResolutionRecord[];
  created_at: string;
}

/** conflict_list。 */
export interface LineageConflictList extends LineageListMeta {
  items: LineageConflictRecord[];
}

// ---------------------------------------------------------------------------
// 运维任务与能力开关
// ---------------------------------------------------------------------------

/** maintenance_task（补登记 / 索引重建）。 */
export interface LineageMaintenanceTask {
  maintenance_id: LineageId;
  project_id: LineageId;
  kind: "BACKFILL" | "REBUILD";
  state: LineageTaskState;
  revision: number;
  scan_watermark: number;
  covered_watermark: number;
  processed: number;
  gap_count: number;
  created_at: string;
  completed_at: string | null;
  error_code: string | null;
}

/** feature_record：能力开关当前状态。 */
export interface LineageFeatureRecord {
  revision: number;
  enabled: boolean;
  /** 全局原子 outbox 激活标记；旧服务端响应可省略。 */
  atomic_outbox?: boolean;
  updated_at: string;
  updated_by: LineageId;
}

// ---------------------------------------------------------------------------
// 错误映射（§11.2）
// ---------------------------------------------------------------------------

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

/**
 * 把错误响应体转成 `SpApiError`。
 *
 * - 只按 `error.code` 分类，message 仅用于显示（§11.2：不按 message 判分支）。
 * - `details` 同时保留顶层封套与内层字段：`{details:{current_revision}}` 与
 *   `{current_revision}` 两种形态都能用 `err.details.current_revision` 读到。
 *
 * @param status HTTP 状态码；0 表示网络失败。
 * @param body 已解析的响应体；非对象按无错误体处理。
 * @param fallbackMessage 没有 error.message 时的兜底文案。
 * @returns 带 status/code/message/details 的 SpApiError。
 */
export function mapLineageError(status: number, body: unknown, fallbackMessage?: string): SpApiError {
  const bodyObj = isRecord(body) ? body : {};
  const errorObj = isRecord(bodyObj.error) ? bodyObj.error : {};
  const code = typeof errorObj.code === "string" && errorObj.code ? errorObj.code : "http_error";
  const message =
    typeof errorObj.message === "string" && errorObj.message
      ? errorObj.message
      : fallbackMessage ?? `HTTP ${status}`;
  const requestId = typeof errorObj.request_id === "string" ? errorObj.request_id : undefined;
  const inner = isRecord(bodyObj.details) ? bodyObj.details : {};
  const rest: Record<string, unknown> = {};
  for (const [strKey, value] of Object.entries(bodyObj)) {
    if (strKey !== "error") rest[strKey] = value;
  }
  const details: Record<string, unknown> = { ...inner, ...rest };
  return new SpApiError({
    status,
    code,
    message,
    requestId,
    details: Object.keys(details).length > 0 ? details : undefined,
  });
}

/** 可操作的错误说明：标题式原因 + 下一步。 */
export interface LineageErrorInfo {
  status: number;
  code: string;
  message: string;
  /** 面向操作者的下一步/边界说明；不承诺自动恢复。 */
  hint: string;
  /** 是否属于可重试的瞬时失败（只用于界面提示，不自动重放）。 */
  retryable: boolean;
}

/**
 * 按错误码给出界面文案（§11.2 表）。
 *
 * - 未知 code 不猜测原因：保留 code 与 message，提示“未识别”。
 * - 水位越界读取 details 的 requested/current，便于直接改输入。
 *
 * @param e 任意异常。
 * @returns 统一结构；非 SpApiError 视为网络/未知失败。
 */
export function describeLineageError(e: unknown): LineageErrorInfo {
  if (!(e instanceof SpApiError)) {
    return {
      status: 0,
      code: "network_error",
      message: e instanceof Error ? e.message : String(e),
      hint: "请求未完成：请检查网络或服务端可达性后重试。",
      retryable: true,
    };
  }
  const details = e.details ?? {};
  const numDetail = (strKey: string): number | null => {
    const value = details[strKey];
    return typeof value === "number" && Number.isSafeInteger(value) ? value : null;
  };
  const hintByCode: Record<string, string> = {
    lineage_disabled:
      "血缘能力已关闭：不能新建任务或新查询，历史任务、证据与报告仍可读；取消与报告清理仍可用。",
    lineage_revision_conflict: "记录已被更新：已保留当前输入，请刷新 revision 后重新提交。",
    lineage_invalid_state: "当前状态不接受该动作：请刷新任务/矛盾详情后再决定。",
    lineage_source_conflict: "来源版本摘要与平台已发布版本不一致：请核对固定版本与 Manifest 摘要。",
    lineage_watermark_out_of_range: "请求水位高于当前已提交水位：请改用不大于当前水位的历史水位。",
    lineage_index_not_ready: "索引尚未覆盖该登记水位：稍后重试，或改用已覆盖水位。",
    lineage_query_purged: "该报告已按人工清理释放：旧报告不能重查为最新结果，请另发新查询。",
    lineage_capacity_exceeded: "请求或报告超过配额硬上限：请缩小批量/索引，或清理旧报告后重试。",
    lineage_queue_full: "项目任务或报告配额已满：等待在途任务结束，或先清理旧报告。",
    lineage_invalid_index: "根索引损坏或含循环引用：请修正索引后重新导入。",
    lineage_invalid_manifest: "交接清单损坏或与索引不一致：请重新生成清单与校验和。",
    lineage_transfer_conflict: "同一 transfer 身份已用于不同内容：请使用新的 transfer_id。",
    idempotency_conflict: "幂等键已用于不同内容：请重新提交一次以生成新意图。",
    cluster_version_too_old: "集群成员命令版本不足：需要所有成员升级到支持血缘的版本。",
    invalid_request: "请求字段或游标不合法：请检查输入后重试。",
    not_found: "对象不存在或当前项目不可见：请核对 ID 与项目。",
    forbidden: "当前账号没有该操作所需权限（读取需 data.read，管理需 data.manage）。",
    unauthorized: "会话已失效：请重新登录后继续。",
    version_deleted: "引用的固定版本已删除：不能基于已删除内容继续登记。",
    node_not_member: "本节点已被移出集群成员：写请求不会成功，请联系运维。",
  };
  let hint =
    hintByCode[e.code] ??
    "未识别的服务端错误：请保留错误码与请求编号联系运维，不自动重试写请求。";
  if (e.code === "lineage_watermark_out_of_range") {
    const nRequested = numDetail("requested_registration_seq");
    const nCurrent = numDetail("current_registration_seq");
    if (nRequested !== null && nCurrent !== null) {
      hint = `请求水位 ${nRequested} 高于当前已提交水位 ${nCurrent}：请改用不大于 ${nCurrent} 的历史水位。`;
    }
  }
  const bRetryable = e.status === 0 || e.status === 429 || e.status === 503;
  return { status: e.status, code: e.code, message: e.message, hint, retryable: bRetryable };
}

/**
 * 判定错误码（不读 message）。
 *
 * @param e 任意异常。
 * @param strCode 目标业务码。
 * @returns true 表示 SpApiError 且 code 相同。
 */
function hasLineageCode(e: unknown, strCode: string): boolean {
  return e instanceof SpApiError && e.code === strCode;
}

/** 能力关闭（409 lineage_disabled）。 */
export function isLineageDisabled(e: unknown): boolean {
  return hasLineageCode(e, "lineage_disabled");
}

/** CAS revision 过期（409 lineage_revision_conflict）。 */
export function isLineageRevisionConflict(e: unknown): boolean {
  return hasLineageCode(e, "lineage_revision_conflict");
}

/** 任务/矛盾动作在当前状态非法（409 lineage_invalid_state）。 */
export function isLineageInvalidState(e: unknown): boolean {
  return hasLineageCode(e, "lineage_invalid_state");
}

/** 请求水位越界（400 lineage_watermark_out_of_range）。 */
export function isLineageWatermarkOutOfRange(e: unknown): boolean {
  return hasLineageCode(e, "lineage_watermark_out_of_range");
}

/** 报告已清理（410 lineage_query_purged）。 */
export function isLineageQueryPurged(e: unknown): boolean {
  return hasLineageCode(e, "lineage_query_purged");
}

/**
 * 显式 retry 允许的暂时错误码（§12.2「基础设施失败」一行）。
 *
 * - 只有这两类代表"暂时不可用"：换主/存储抖动后重跑有意义。
 * - FILE_MISSING / HASH_MISMATCH / INVALID_PAYLOAD / UNSUPPORTED_PARSER /
 *   REFERENCE_MISSING 等是材料问题，重跑不会变好，服务端也不应重试 invalid/conflict 项。
 */
export const kLineageRetryableErrorCodes = [
  "lineage_source_temporarily_unavailable",
  "lineage_storage_unavailable",
] as const;

/**
 * 判定某个 last_error_code 是否属于"暂时错误"。
 *
 * @param strCode 任务上的 last_error_code；null 表示失败原因未给出。
 * @returns true 表示真正的暂时错误（允许显式 retry）。
 */
export function isLineageRetryableErrorCode(strCode: string | null | undefined): boolean {
  if (typeof strCode !== "string") return false;
  return (kLineageRetryableErrorCodes as readonly string[]).includes(strCode);
}

/** 对象不可见/不存在（404）。 */
export function isLineageNotFound(e: unknown): boolean {
  return e instanceof SpApiError && e.status === 404;
}

/**
 * 读取 CAS 冲突响应里的当前 revision。
 *
 * @param e 任意异常。
 * @returns 服务端给出的 current_revision；缺失时为 null。
 */
export function lineageCurrentRevision(e: unknown): number | null {
  if (!(e instanceof SpApiError)) return null;
  const value = e.details?.current_revision;
  return typeof value === "number" && Number.isSafeInteger(value) ? value : null;
}

// ---------------------------------------------------------------------------
// 幂等键与导出 URL
// ---------------------------------------------------------------------------

/** 递归按键序稳定序列化（丢弃 undefined），用于幂等键与去重键。 */
function stableStringify(value: unknown): string {
  if (value === null || typeof value !== "object") return JSON.stringify(value) ?? "null";
  if (Array.isArray(value)) return `[${value.map(stableStringify).join(",")}]`;
  const entries = Object.entries(value as Record<string, unknown>)
    .filter(([, entryValue]) => entryValue !== undefined)
    .sort(([strA], [strB]) => (strA < strB ? -1 : strA > strB ? 1 : 0));
  return `{${entries
    .map(([strKey, entryValue]) => `${JSON.stringify(strKey)}:${stableStringify(entryValue)}`)
    .join(",")}}`;
}

/** 64 位 FNV-1a（非加密，只要求稳定与低碰撞）。 */
function fnv1a64Hex(strText: string): string {
  let h = 0xcbf29ce484222325n;
  const prime = 0x100000001b3n;
  const mask = (1n << 64n) - 1n;
  for (let i = 0; i < strText.length; i += 1) {
    h ^= BigInt(strText.charCodeAt(i));
    h = (h * prime) & mask;
  }
  return h.toString(16).padStart(16, "0");
}

/**
 * 由「路由 + 请求体」派生稳定幂等键。
 *
 * - 同一意图（响应丢失后重试、双击）落到同一个键，服务端返回原结果。
 * - 输入变化（换版本、换水位）自然落到新键。
 * - 键为可打印 ASCII，长度 < 128，满足服务端头部约束。
 *
 * @param strRoute 方法 + 路径，例如 `POST /v1/lineage/trace`。
 * @param body 请求体；键序与 undefined 不影响结果。
 * @returns `web-lineage-` 前缀 + 16 位十六进制摘要。
 */
export function stableLineageKey(strRoute: string, body: unknown): string {
  return `web-lineage-${fnv1a64Hex(`${strRoute}\n${stableStringify(body)}`)}`;
}

/**
 * 生成一次提交意图的幂等键（重新查询/另查时使用）。
 *
 * - 同一意图的网络重试应由调用方复用它（不要每次重试都换键）。
 * - 查询 body 相同但用户明确要“现在再查一次”时，应生成新键，否则服务端会把
 *   请求当成同一意图重放旧报告，而不是按最新水位生成新报告。
 * - 不使用 `crypto.randomUUID()`：内网明文 HTTP 下不可用；这里只要求唯一性。
 *
 * @param strLabel 用途前缀（如 trace/impact），只取字母数字以避免头部非法字符。
 * @returns 1–128 个可打印 ASCII 字符的键。
 */
export function freshLineageKey(strLabel = "query"): string {
  const strSafe = strLabel.replace(/[^A-Za-z0-9]+/g, "").slice(0, 16) || "query";
  let strRandom: string;
  if (typeof crypto !== "undefined" && typeof crypto.getRandomValues === "function") {
    const arrBytes = new Uint8Array(16);
    crypto.getRandomValues(arrBytes);
    strRandom = Array.from(arrBytes, (nByte) => nByte.toString(16).padStart(2, "0")).join("");
  } else {
    strRandom = `${Date.now().toString(16)}${Math.random().toString(16).slice(2)}`;
  }
  return `web-lineage-${strSafe}-${strRandom}`.slice(0, 128);
}

/**
 * 断言平台不透明 ID 的形状（32 位小写十六进制）。
 *
 * 编码不能代替校验：`encodeURIComponent("..")` 仍是 `..`。
 *
 * @param strValue 待校验值。
 * @param strField 字段名（用于错误文案）。
 * @returns 原值，供链式使用。
 * @throws TypeError 形状不符。
 */
export function assertLineageId(strValue: string, strField = "id"): string {
  if (!/^[0-9a-f]{32}$/.test(strValue)) {
    throw new TypeError(`${strField} 必须是 32 位小写十六进制`);
  }
  return strValue;
}

/**
 * 把 purge 响应收窄成 Schema 的 `query_tombstone`（$defs/query_tombstone）。
 *
 * 服务端落盘记录原样回传，除 Schema 字段外还带内部字段（`schema_version`、`purged`）；
 * 那些不是契约的一部分，客户端既不依赖它们，也不把它们当类型成员。缺字段时抛
 * TypeError：调用方拿到的是"响应不符合契约"，而不是把 undefined 当成墓碑 UI 的数据。
 *
 * @param body purge 响应 JSON。
 * @param strQueryId 本次请求的 query_id（必须与响应一致）。
 * @returns 只有 query_id/revision/purged_at/reason 的墓碑。
 * @throws TypeError 响应缺字段或 query_id 不符。
 */
export function toQueryTombstone(body: unknown, strQueryId: string): LineageQueryTombstone {
  if (!isRecord(body)) throw new TypeError("purge 响应不是对象");
  const strTombstoneId = body.query_id;
  const nRevision = body.revision;
  const strPurgedAt = body.purged_at;
  const strReason = body.reason;
  if (typeof strTombstoneId !== "string" || !/^[0-9a-f]{32}$/.test(strTombstoneId)) {
    throw new TypeError("purge 响应.query_id 不是 32 位小写十六进制");
  }
  if (strTombstoneId !== strQueryId) throw new TypeError("purge 响应的 query_id 与请求不一致");
  if (typeof nRevision !== "number" || !Number.isSafeInteger(nRevision) || nRevision < 1) {
    throw new TypeError("purge 响应.revision 不是正整数");
  }
  if (typeof strPurgedAt !== "string" || strPurgedAt === "") {
    throw new TypeError("purge 响应.purged_at 缺失");
  }
  if (typeof strReason !== "string") throw new TypeError("purge 响应.reason 缺失");
  return { query_id: strTombstoneId, revision: nRevision, purged_at: strPurgedAt, reason: strReason };
}

/**
 * 构造固定导出路径（§17.6）。
 *
 * @param strQueryId 32 位小写十六进制 query_id。
 * @param strFormat `json` 或 `csv`。
 * @returns `/v1/lineage/queries/{id}/export?format=...`。
 * @throws TypeError 参数非法。
 */
export function queryExportPath(strQueryId: string, strFormat: LineageExportFormat): string {
  assertLineageId(strQueryId, "query_id");
  if (strFormat !== "json" && strFormat !== "csv") {
    throw new TypeError("format 必须是 json 或 csv");
  }
  return `/v1/lineage/queries/${strQueryId}/export?format=${strFormat}`;
}

/**
 * 构造导出 URL。
 *
 * Warning:
 *     只用于"复制链接/诊断"，**不要**放进 `<a href download>` 直接下载：裸链接带不上
 *     `X-Project-ID`，也无法把 401/403/410 的错误体翻译成可读原因，浏览器只会给出
 *     空白页或它自己的错误页。真正的下载走 `LineageClient.exportQuery`。
 *
 * @param strEndpoint API 端点；空串表示同源。
 * @param strQueryId 32 位小写十六进制 query_id。
 * @param strFormat `json` 或 `csv`。
 * @returns 去掉端点尾斜杠后的绝对/同源 URL。
 */
export function queryExportUrl(
  strEndpoint: string,
  strQueryId: string,
  strFormat: LineageExportFormat,
): string {
  const strBase = strEndpoint.replace(/\/+$/, "");
  return `${strBase}${queryExportPath(strQueryId, strFormat)}`;
}

/** 导出结果：字节 + 下载元信息（JSON/CSV 都走这里）。 */
export interface LineageExportResult {
  /** 原始响应字节（UTF-8、无 BOM）；不在此解码或重算摘要。 */
  body: Uint8Array;
  /** 服务端 Content-Type（缺省 null，例如代理剥离头部）。 */
  contentType: string | null;
  /** 服务端 Content-Disposition 原文；用于诊断。 */
  contentDisposition: string | null;
  /** 建议下载文件名：优先服务端，其次本地按 §17.6 规则生成。 */
  fileName: string | null;
  /** true 表示文件名取自服务端 Content-Disposition。 */
  fromServerFileName: boolean;
}

/**
 * 从 Content-Disposition 里取下载文件名。
 *
 * 只接受 `filename=` / `filename*=`（RFC 5987）两种形式；其余一律视为不可解析，交由
 * 调用方用本地规则命名。文件名只用于 `<a download>` 提示，服务端才是命名权威。
 *
 * @param strDisposition 响应头原文；缺失时传 null。
 * @param strFormat 期望扩展名（json/csv），不匹配视为不可解析。
 * @returns 文件名或 null。
 */
export function fileNameFromContentDisposition(
  strDisposition: string | null | undefined,
  strFormat: LineageExportFormat,
): string | null {
  if (typeof strDisposition !== "string" || strDisposition === "") return null;
  let strName: string | null = null;
  const matchExtended = /filename\*=UTF-8''([^;]+)/i.exec(strDisposition);
  if (matchExtended !== null) {
    try {
      strName = decodeURIComponent(matchExtended[1].trim());
    } catch {
      strName = null;
    }
  }
  if (strName === null) {
    const matchPlain = /filename="?([^";]+)"?/i.exec(strDisposition);
    if (matchPlain !== null) strName = matchPlain[1].trim();
  }
  if (strName === null || strName === "") return null;
  // 只允许平台生成的安全形状：lineage-<32hex>-<十进制>.<json|csv>。
  const strPattern =
    strFormat === "json" ? /^lineage-[0-9a-f]{32}-\d+\.json$/ : /^lineage-[0-9a-f]{32}-\d+\.csv$/;
  return strPattern.test(strName) ? strName : null;
}

/**
 * 与服务端 Content-Disposition 一致的下载文件名。
 *
 * 只含 32hex ID、十进制水位与固定扩展名，不拼外部业务 ID。
 *
 * @param strQueryId 32 位小写十六进制 query_id。
 * @param nAsOfRegistrationSeq 报告固定水位（非负整数）。
 * @param strFormat `json` 或 `csv`。
 * @returns `lineage-{query_id}-{seq}.{json|csv}`。
 * @throws TypeError 参数非法。
 */
export function queryExportFilename(
  strQueryId: string,
  nAsOfRegistrationSeq: number,
  strFormat: LineageExportFormat,
): string {
  assertLineageId(strQueryId, "query_id");
  if (!Number.isSafeInteger(nAsOfRegistrationSeq) || nAsOfRegistrationSeq < 0) {
    throw new TypeError("as_of_registration_seq 必须是非负整数");
  }
  if (strFormat !== "json" && strFormat !== "csv") {
    throw new TypeError("format 必须是 json 或 csv");
  }
  return `lineage-${strQueryId}-${nAsOfRegistrationSeq}.${strFormat}`;
}

// ---------------------------------------------------------------------------
// 客户端
// ---------------------------------------------------------------------------

/** 客户端配置：与 ApiClient 同源值，但独立成类以免改动既有客户端。 */
export interface LineageClientConfig {
  /** API 端点；空串表示同源（开发经 Vite 代理）。 */
  endpoint: string;
  /** 本页项目；空值不发 X-Project-ID。 */
  project?: string;
  /** 登录用户；空值不发 X-User-ID。 */
  user?: string;
  /** Cookie 会话的 CSRF 令牌；非安全方法携带。 */
  csrfToken?: string;
  /** 业务请求默认超时（毫秒）；<=0 关闭默认超时。 */
  timeoutMs?: number;
  /** 测试注入口；缺省用全局 fetch。 */
  fetchImpl?: typeof fetch;
  onUnauthorized?: (clientId?: string) => void;
  onCsrfFailed?: (clientId?: string) => void;
  onPermissionsChanged?: (clientId?: string) => void;
}

interface LineageRequestOptions {
  json?: unknown;
  /** 显式幂等键；缺省按路由 + 请求体派生。 */
  idempotencyKey?: string;
  signal?: AbortSignal;
  timeoutMs?: number;
  /** 额外请求头（导出用 Accept；不覆盖幂等键与 CSRF 的既有语义）。 */
  extraHeaders?: Record<string, string>;
}

/** 原始响应：导出按字节处理，不做 JSON 解码。 */
interface LineageRawResult {
  body: Uint8Array;
  contentType: string | null;
  contentDisposition: string | null;
}

/**
 * 血缘 v1 客户端。
 *
 * 只发一次请求：409/410 是终态，不在这里自动重试；网络/429/503 由调用方决定是否重试。
 */
export class LineageClient {
  private readonly m_cfg: LineageClientConfig;

  constructor(cfg: LineageClientConfig) {
    this.m_cfg = cfg;
  }

  /** 客户端归属标识（端点 + 项目 + 用户），供调用方校验迟到回调。 */
  get scopeId(): string {
    return `${this.m_cfg.endpoint}|${this.m_cfg.project ?? ""}|${this.m_cfg.user ?? ""}`;
  }

  // ---- 能力与注册表 ----

  /** GET /v1/lineage/capability：开关、限制、水位与补登记状态。 */
  capability(signal?: AbortSignal): Promise<LineageCapability> {
    return this.request("GET", "/v1/lineage/capability", { signal });
  }

  /** GET /v1/lineage/parsers：固定解析器注册表（有界，不分页）。 */
  parsers(signal?: AbortSignal): Promise<Record<string, unknown>> {
    return this.request("GET", "/v1/lineage/parsers", { signal });
  }

  // ---- 导入 ----

  /** POST /v1/lineage/imports（202）：创建异步逐项登记任务。 */
  createImport(body: LineageImportCreate, strKey?: string): Promise<LineageImportTask> {
    return this.request("POST", "/v1/lineage/imports", { json: body, idempotencyKey: strKey });
  }

  /** GET /v1/lineage/imports：按状态列任务，游标分页。 */
  listImports(
    params: { state?: LineageTaskState; limit?: number; cursor?: string; signal?: AbortSignal } = {},
  ): Promise<LineageImportList> {
    return this.request(
      "GET",
      `/v1/lineage/imports${buildQuery({ state: params.state, limit: params.limit, cursor: params.cursor })}`,
      { signal: params.signal },
    );
  }

  /** GET /v1/lineage/imports/{id}：任务当前状态与计数（不含逐项明细）。 */
  getImport(strImportId: string, signal?: AbortSignal): Promise<LineageImportTask> {
    return this.request("GET", `/v1/lineage/imports/${assertLineageId(strImportId, "import_id")}`, {
      signal,
    });
  }

  /** GET /v1/lineage/imports/{id}/items：逐项首轮/当前状态。 */
  listImportItems(
    strImportId: string,
    params: { status?: LineageItemStatus; limit?: number; cursor?: string; signal?: AbortSignal } = {},
  ): Promise<LineageItemList> {
    const strId = assertLineageId(strImportId, "import_id");
    return this.request(
      "GET",
      `/v1/lineage/imports/${strId}/items${buildQuery({
        status: params.status,
        limit: params.limit,
        cursor: params.cursor,
      })}`,
      { signal: params.signal },
    );
  }

  /** POST /v1/lineage/imports/{id}/cancel：以 CAS revision 请求取消。 */
  cancelImport(
    strImportId: string,
    body: LineageTaskAction,
    strKey?: string,
  ): Promise<LineageImportTask> {
    const strId = assertLineageId(strImportId, "import_id");
    return this.request("POST", `/v1/lineage/imports/${strId}/cancel`, {
      json: body,
      idempotencyKey: strKey,
    });
  }

  /** POST /v1/lineage/imports/{id}/retry：仅服务端判定可重试的 FAILED 任务生效。 */
  retryImport(
    strImportId: string,
    body: LineageTaskAction,
    strKey?: string,
  ): Promise<LineageImportTask> {
    const strId = assertLineageId(strImportId, "import_id");
    return this.request("POST", `/v1/lineage/imports/${strId}/retry`, {
      json: body,
      idempotencyKey: strKey,
    });
  }

  // ---- 查询与报告 ----

  /** POST /v1/lineage/trace：反向来源首页。 */
  trace(
    body: LineageQueryCreate,
    opts: { idempotencyKey?: string; signal?: AbortSignal } = {},
  ): Promise<LineageQueryPage> {
    return this.request("POST", "/v1/lineage/trace", {
      json: body,
      idempotencyKey: opts.idempotencyKey,
      signal: opts.signal,
    });
  }

  /** POST /v1/lineage/impact：正向影响首页。 */
  impact(
    body: LineageQueryCreate,
    opts: { idempotencyKey?: string; signal?: AbortSignal } = {},
  ): Promise<LineageQueryPage> {
    return this.request("POST", "/v1/lineage/impact", {
      json: body,
      idempotencyKey: opts.idempotencyKey,
      signal: opts.signal,
    });
  }

  /** GET /v1/lineage/queries/{id}：读取固定报告的一页。 */
  getQueryPage(
    strQueryId: string,
    params: { limit?: number; cursor?: string; signal?: AbortSignal } = {},
  ): Promise<LineageQueryPage> {
    const strId = assertLineageId(strQueryId, "query_id");
    return this.request(
      "GET",
      `/v1/lineage/queries/${strId}${buildQuery({
        limit: params.limit,
        cursor: params.cursor,
      })}`,
      { signal: params.signal },
    );
  }

  /** 固定报告导出 URL（只构造；下载请用 exportQuery，见其注意事项）。 */
  queryExportUrl(strQueryId: string, strFormat: LineageExportFormat): string {
    return queryExportUrl(this.m_cfg.endpoint, strQueryId, strFormat);
  }

  /**
   * GET /v1/lineage/queries/{id}/export?format=json|csv：取回导出字节与下载元信息。
   *
   * - 与其它请求同样携带 `X-Project-ID`/`X-User-ID`/Cookie/CSRF 与超时、取消信号；
   *   失败走 `mapLineageError`，410（lineage_query_purged）、403、401 都是可判定的
   *   `SpApiError`，调用方据此提示而不是拿到一段"看起来像正文"的错误 JSON。
   * - 文件名优先取服务端 `Content-Disposition`（§17.6 只含 32hex ID、水位与扩展名），
   *   缺失或不可解析时退回本地 `queryExportFilename`。
   * - 不校验、不重算 `report_sha256`：响应字节摘要不是报告摘要。
   *
   * @param strQueryId 32 位小写十六进制 query_id。
   * @param strFormat `json` 或 `csv`。
   * @param opts.signal 调用方取消信号（切报告/离开页面时中止）。
   * @returns 导出字节、Content-Type、服务端文件名与 Content-Disposition 原文。
   * @throws TypeError query_id/format 非法（不发请求）。
   * @throws SpApiError 非 2xx 响应（含 401/403/410）。
   */
  async exportQuery(
    strQueryId: string,
    strFormat: LineageExportFormat,
    opts: { signal?: AbortSignal; asOfRegistrationSeq?: number } = {},
  ): Promise<LineageExportResult> {
    const strPath = queryExportPath(strQueryId, strFormat);
    const result = await this.requestRaw(strPath, { signal: opts.signal, bAcceptJson: false });
    const strDisposition = result.contentDisposition;
    const strServerName = fileNameFromContentDisposition(strDisposition, strFormat);
    const nSeq = opts.asOfRegistrationSeq;
    const strFallback =
      typeof nSeq === "number" && nSeq >= 0 ? queryExportFilename(strQueryId, nSeq, strFormat) : null;
    const strFileName = strServerName ?? strFallback;
    return {
      body: result.body,
      contentType: result.contentType,
      contentDisposition: strDisposition,
      fileName: strFileName,
      fromServerFileName: strServerName !== null,
    };
  }

  /** POST /v1/lineage/queries/{id}/purge：清理报告，保留轻量墓碑（按 query_tombstone 收窄）。 */
  async purgeQuery(
    strQueryId: string,
    body: LineageTaskAction,
    strKey?: string,
  ): Promise<LineageQueryTombstone> {
    const strId = assertLineageId(strQueryId, "query_id");
    const raw = await this.request<unknown>("POST", `/v1/lineage/queries/${strId}/purge`, {
      json: body,
      idempotencyKey: strKey,
    });
    return toQueryTombstone(raw, strId);
  }

  // ---- 证据 ----

  /** GET /v1/lineage/evidence/{id}：声明、校验、可读性与历史。 */
  getEvidence(strEvidenceId: string, signal?: AbortSignal): Promise<LineageEvidenceRecord> {
    const strId = assertLineageId(strEvidenceId, "evidence_id");
    return this.request("GET", `/v1/lineage/evidence/${strId}`, { signal });
  }

  // ---- 矛盾 ----

  /** GET /v1/lineage/conflicts：按状态列矛盾组，游标分页。 */
  listConflicts(
    params: { state?: "OPEN" | "RESOLVED"; limit?: number; cursor?: string; signal?: AbortSignal } = {},
  ): Promise<LineageConflictList> {
    return this.request(
      "GET",
      `/v1/lineage/conflicts${buildQuery({
        state: params.state,
        limit: params.limit,
        cursor: params.cursor,
      })}`,
      { signal: params.signal },
    );
  }

  /** GET /v1/lineage/conflicts/{id}：差异、双方依据与处理历史。 */
  getConflict(strConflictId: string, signal?: AbortSignal): Promise<LineageConflictRecord> {
    const strId = assertLineageId(strConflictId, "conflict_id");
    return this.request("GET", `/v1/lineage/conflicts/${strId}`, { signal });
  }

  /** POST /v1/lineage/conflicts/{id}/resolve：CAS revision 的人工决定。 */
  resolveConflict(
    strConflictId: string,
    body: LineageConflictResolution,
    strKey?: string,
  ): Promise<LineageConflictRecord> {
    const strId = assertLineageId(strConflictId, "conflict_id");
    return this.request("POST", `/v1/lineage/conflicts/${strId}/resolve`, {
      json: body,
      idempotencyKey: strKey,
    });
  }

  // ---- 历史补登记 / 管理员 ----

  /** POST /v1/lineage/backfills（202）：恢复可读取的内部历史。 */
  createBackfill(strKey?: string): Promise<LineageMaintenanceTask> {
    return this.request("POST", "/v1/lineage/backfills", {
      json: { scope: "AVAILABLE_HISTORY" },
      idempotencyKey: strKey,
    });
  }

  /** GET /v1/lineage/backfills/{id}。 */
  getBackfill(strMaintenanceId: string, signal?: AbortSignal): Promise<LineageMaintenanceTask> {
    const strId = assertLineageId(strMaintenanceId, "maintenance_id");
    return this.request("GET", `/v1/lineage/backfills/${strId}`, { signal });
  }

  /**
   * POST /v1/admin/features/lineage：管理员开关能力（expected_revision CAS）。
   *
   * `optAtomicOutbox` 是全局 feature 上的可选原子 outbox 激活标记；缺省时不发送该字段
   * （兼容旧服务端），显式布尔值才进入请求体。标记只升不降。
   */
  setFeature(
    bEnabled: boolean,
    nExpectedRevision: number,
    strKey?: string,
    optAtomicOutbox?: boolean,
  ): Promise<LineageFeatureRecord> {
    return this.request("POST", "/v1/admin/features/lineage", {
      json: {
        expected_revision: nExpectedRevision,
        enabled: bEnabled,
        ...(optAtomicOutbox === undefined ? {} : { atomic_outbox: optAtomicOutbox }),
      },
      idempotencyKey: strKey,
    });
  }

  /** POST /v1/admin/lineage/rebuilds（202）：管理员触发分代索引重建。 */
  createRebuild(strProjectId: string, strKey?: string): Promise<LineageMaintenanceTask> {
    const strId = assertLineageId(strProjectId, "project_id");
    return this.request("POST", "/v1/admin/lineage/rebuilds", {
      json: { project_id: strId },
      idempotencyKey: strKey,
    });
  }

  /** GET /v1/admin/lineage/rebuilds/{id}。 */
  getRebuild(strMaintenanceId: string, signal?: AbortSignal): Promise<LineageMaintenanceTask> {
    const strId = assertLineageId(strMaintenanceId, "maintenance_id");
    return this.request("GET", `/v1/admin/lineage/rebuilds/${strId}`, { signal });
  }

  // ---- 传输 ----

  private async request<T>(
    strMethod: string,
    strPath: string,
    opts: LineageRequestOptions = {},
  ): Promise<T> {
    const res = await this.send(strMethod, strPath, opts);
    if (res.status === 204) return undefined as T;
    return (await res.json()) as T;
  }

  /**
   * 取原始响应字节与下载头（导出用）。
   *
   * 与 `request` 共用同一套头部、超时、取消与错误映射；区别只在成功分支不解析 JSON。
   */
  private async requestRaw(
    strPath: string,
    opts: { signal?: AbortSignal; bAcceptJson?: boolean } = {},
  ): Promise<LineageRawResult> {
    // bAcceptJson=false 表示"要的是字节，不是 JSON"：不能只靠 extraHeaders 覆盖，
    // 因为 send() 默认就会带 Accept: application/json。导出接受 */*，避免代理按
    // JSON 协商返回错误体。
    const mapHeaders: Record<string, string> =
      opts.bAcceptJson === false ? { Accept: "*/*" } : { Accept: "application/json" };
    const res = await this.send("GET", strPath, { signal: opts.signal, extraHeaders: mapHeaders });
    const byBody = new Uint8Array(await res.arrayBuffer());
    return {
      body: byBody,
      contentType: res.headers.get("Content-Type"),
      contentDisposition: res.headers.get("Content-Disposition"),
    };
  }

  /**
   * 发出一次请求并返回 Response；非 2xx 一律翻译成 `SpApiError` 后抛出。
   *
   * 所有方法共用，保证导出与普通请求的认证头、项目头、CSRF、超时和错误回调完全一致。
   */
  private async send(
    strMethod: string,
    strPath: string,
    opts: LineageRequestOptions = {},
  ): Promise<Response> {
    const headers: Record<string, string> = { Accept: "application/json" };
    if (this.m_cfg.project) headers["X-Project-ID"] = this.m_cfg.project;
    if (this.m_cfg.user) headers["X-User-ID"] = this.m_cfg.user;
    if (opts.json !== undefined) headers["Content-Type"] = "application/json";
    const bMutating = strMethod !== "GET" && strMethod !== "HEAD";
    if (bMutating && this.m_cfg.csrfToken) headers["X-CSRF-Token"] = this.m_cfg.csrfToken;
    if (bMutating) {
      // 血缘写请求必须带幂等键：显式键优先，否则由路由 + 请求体派生稳定键。
      headers["Idempotency-Key"] =
        opts.idempotencyKey ?? stableLineageKey(`${strMethod} ${strPath}`, opts.json ?? null);
    }
    if (opts.extraHeaders !== undefined) {
      for (const [strKey, strValue] of Object.entries(opts.extraHeaders)) {
        if (strKey.toLowerCase() === "accept") headers.Accept = strValue;
        else headers[strKey] = strValue;
      }
    }
    const nTimeoutMs = opts.timeoutMs ?? this.m_cfg.timeoutMs ?? kRequestTimeoutMs;
    const hSignal = composeRequestSignal(opts.signal, nTimeoutMs);
    const doFetch: typeof fetch =
      this.m_cfg.fetchImpl ?? ((input, init) => globalThis.fetch(input, init));

    let res: Response;
    try {
      res = await doFetch(this.buildUrl(strPath), {
        method: strMethod,
        headers,
        credentials: "include",
        body: opts.json !== undefined ? JSON.stringify(opts.json) : undefined,
        signal: hSignal,
      });
    } catch (e) {
      const bTimedOut = hSignal !== undefined && hSignal.aborted && !(opts.signal?.aborted ?? false);
      throw new SpApiError({
        status: 0,
        code: bTimedOut ? "request_timeout" : "network_error",
        message: bTimedOut
          ? `请求超时（${nTimeoutMs}ms）：${this.m_cfg.endpoint || "(同源)"} 未在时限内响应`
          : `无法连接服务端 ${this.m_cfg.endpoint || "(同源)"}：${String(e)}`,
      });
    }
    if (!res.ok) {
      let body: unknown;
      try {
        body = await res.json();
      } catch {
        body = undefined;
      }
      const err = mapLineageError(res.status, body, `HTTP ${res.status}`);
      if (res.status === 403 && err.code === "csrf_failed") {
        this.m_cfg.onCsrfFailed?.(this.m_cfg.endpoint);
      }
      if (res.status === 403 && err.code === "forbidden") {
        this.m_cfg.onPermissionsChanged?.(this.m_cfg.endpoint);
      }
      if (res.status === 401) this.m_cfg.onUnauthorized?.(this.m_cfg.endpoint);
      throw err;
    }
    return res;
  }

  /** 拼接端点与路径；端点为空表示同源。 */
  private buildUrl(strPath: string): string {
    const strBase = (this.m_cfg.endpoint ?? "").replace(/\/+$/, "");
    return `${strBase}${strPath}`;
  }
}

/**
 * 把可选过滤/分页参数拼成查询串。
 *
 * 未提供的值不下发，由服务端默认值决定；游标原样回传。
 *
 * @param params 过滤参数集合。
 * @returns `?a=b` 或空串。
 */
function buildQuery(params: Record<string, string | number | undefined>): string {
  const query = new URLSearchParams();
  for (const [strKey, value] of Object.entries(params)) {
    if (value === undefined) continue;
    query.set(strKey, String(value));
  }
  const strQuery = query.toString();
  return strQuery ? `?${strQuery}` : "";
}
