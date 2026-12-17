/**
 * 主动学习：把验证反馈转成人工确认的数据投入计划。
 *
 * 流程（docs/active-learning-workflow-contract.md、docs/active-learning-design.md §4/§6.2）：
 *   登记报告 → 登记库存 → 生成计划草稿（系统给出名单与额度）→ 人工核定额度/顺序/判断
 *   → 人工确认冻结 → 交接与结果记录 → 导出 JSON。
 *
 * 边界：
 * - 本页只提交人工点击的动作，不自动训练、部署、派发采集或排班；交接由人线下完成。
 * - `enabled=false` 时所有按钮都不出现；只读项目只读已确认计划，不出现任何写入口。
 * - 写请求固定携带当前草稿版本与原因，冲突交给服务端 409 判定后由人重新读取决定。
 * - 服务端从会话取项目/操作者/时间；请求体不得出现 plan_id/status/revision/reviewer 等字段，
 *   因此确认、取消、交接的正文只由 `expected_revision/reason/kind/artifact/handover` 组成。
 * - 证据由服务端按固定包版本字节重新准备：草稿正文与导出里的「证据」只作展示，
 *   不冒充已核验；本页不改写它们。
 * - 复采进度把「历史入账」与「当前有效/失效/未知」分开显示：旧后端缺字段一律写「未知」，
 *   不拿旧别名或目标值顶替；复核只在写权限下对记录列表里的原交付追加，不改写原记录。
 * - 结论性判断（weak/regressed/not_evaluated…）只来自人工输入，页面不按指标自动分类。
 *
 * 复采建议（P1 操作员视图）：
 * - 实现位于 `src/activeLearning/`：`RecollectionPreviewPanel.tsx`（懒加载分包，自带状态与确认
 *   对话框）、`ProposalBindingPanel.tsx`（计划侧绑定）与 `recollectionPreview.ts`（类型、文案与
 *   纯格式化函数）。本页只保留能力判断、计划类型与面板摆放，承接写入仍走 `writePlan`。
 * - 「复采建议预览」只调用已实现的只读计算入口 `POST /v1/active-learning/recollection-preview`，
 *   不创建计划、不占用采集额度；请求体固定四个字段，承接计划时原样回传。
 * - 每处内容都标出「生产方声明」或「平台核验」：训练回传的消费与逐案例评估是生产方声明，
 *   平台只核对固定文件字节、身份、关联与覆盖；摘要、缺口、计数、决策、库存范围与在途承诺
 *   是平台核验结果。平台无法判断生产方数据是否为模拟数据，页面不替它断言。
 * - 承接入口按建议类别分别门控：`recollect_demo` 需要 `recollection_proposal_enabled`（cv=41），
 *   `annotate_existing` 需要 `recollection_annotation_proposal_enabled`（cv=43）；缺字段一律按未开启，
 *   不把不支持的写操作发给旧集群。门控只影响承接入口，预览与逐组诊断（决策、原因码、计数、
 *   库存候选）照常显示；人工草稿里的标注额度不经过固定提案，不受这两个字段影响。
 * - 缺字段一律显示「未知」，不拿 0 或目标值顶替。
 * - 采集任务的额度分配、缺额结项与取消释放由采集任务记录；本页只在绑定面板里显示服务端
 *   随计划详情/导出给出的只读投影 `recollection_work_items`（任务、结算方式与结项事实），
 *   不推算、不改写，也不在没有路由的情况下伪造「单个采集任务」跳转。
 */

import { Suspense, lazy, useCallback, useEffect, useId, useRef, useState, type ReactNode } from "react";
import { ApiClient, describeApiError, SpApiError } from "../api/client";
import { useConfirmAction } from "../components/ConfirmDialog";
import { CopyableId } from "../components/CopyableId";
import { useAuth } from "../auth/AuthProvider";
import { ProposalBindingPanel } from "../activeLearning/ProposalBindingPanel";
// 只取类型：面板与本页共用同一份只读投影形状，运行时仍各自独立（不把懒加载分包拉进来）。
import type { RecollectionWorkItems } from "../activeLearning/recollectionPreview";
import styles from "./activeLearning.module.css";

// 复采建议面板按路由懒加载：低频、重表单，放进独立分包（面板自带状态与确认对话框）。
const RecollectionPreviewPanel = lazy(() => import("../activeLearning/RecollectionPreviewPanel"));

// ---- 服务端形状（按 src/engine/engine_active_learning.cpp 当前实现） ----

/** 固定文件引用；服务端要求五项齐全。 */
interface FixedArtifact {
  package_id: string;
  version: number;
  manifest_digest: string;
  path: string;
  sha256: string;
}

/** 报告按任务×场景的分组；`raw_metrics` 只作原口径展示，不参与自动判断。 */
interface FeedbackGroup {
  task_id?: string;
  scene_id?: string;
  sample_counts?: Record<string, number | null>;
  raw_metrics?: { name?: string; value?: string | number | null; unit?: string; denominator?: unknown }[];
  source_conclusion?: string | null;
  case_gap_reason?: string | null;
}

/** 反馈列表项（GET /feedback 的 items[]）。 */
interface FeedbackItem {
  feedback_id: string;
  revision: number;
  source_kind: string;
  dataset_role: string;
  model_ref?: Record<string, unknown>;
  plannable: boolean;
  context_mapping_ref?: Record<string, unknown>;
  group_count: number;
  gap_count: number;
  evidence_digest: string;
  review?: { reason?: string; by?: string; at?: string };
  registered_at: string;
  assessments?: { task_id: string; scene_id: string; kind: string; reason: string }[];
}

/** 库存列表项（GET /inventories 的 items[]）。 */
interface InventoryItem {
  inventory_id: string;
  reference_model_ref?: Record<string, unknown>;
  context_mapping_ref?: Record<string, unknown>;
  scope?: Record<string, unknown>;
  watermark?: Record<string, unknown>;
  observed_at: string;
  evidence_digest: string;
  review?: { reason?: string; by?: string; at?: string };
  registered_at: string;
  artifact?: FixedArtifact;
}

/** 计划状态项（GET /plans 的 items[]）。 */
interface PlanListItem {
  plan_id: string;
  revision: number;
  status: string;
  confirmed_revision: number;
  created_at: string;
  updated_at: string;
  inventory_id?: string;
  selection_digest?: string;
}

/** 分组状态码（src/engine/active_learning_selection.cpp groupStatusCode）。 */
type GroupStatusText = "complete" | "inventory_scope_incomplete" | "isolation_scope_incomplete"
  | "both_scopes_incomplete" | "actual_use_scope_incomplete" | "duplicate_group_request"
  | "invalid_group_request" | "unknown_status";

interface PlanGroup {
  task_id: string;
  scene_id: string;
  assessment?: { kind?: string; reason?: string; compare_to?: { feedback_id?: string; revision?: number } };
  priority_order: number;
  annotation_quota: number;
  recollection_target: number;
  status?: GroupStatusText;
  selected?: { episode_id?: string; collection_batch_id?: string; selection_rank?: number; reason?: string; usage_status?: string }[];
  reuse_recommendations?: { episode_id?: string; collection_batch_id?: string; reason?: string }[];
  exclusions?: { episode_id?: string; collection_batch_id?: string; disposition?: string; reason?: string }[];
  selected_count?: number;
  /** 服务端明确给出的差额；`null` 表示未计算或范围不完整，不能读成 0 或推算。 */
  annotation_shortfall?: number | null;
}

/** 分组状态 → 可读文案；只有 `complete` 表示范围内可确定。 */
const kGroupStatus: Record<string, string> = {
  complete: "范围内完整",
  inventory_scope_incomplete: "库存范围不完整",
  isolation_scope_incomplete: "隔离名单不完整",
  both_scopes_incomplete: "库存与隔离范围不完整",
  actual_use_scope_incomplete: "训练使用范围不完整",
  duplicate_group_request: "任务/场景重复",
  invalid_group_request: "分组请求无效",
  unknown_status: "状态未知",
};

interface PlanEvent {
  type?: string;
  revision?: number;
  reason?: string;
  by?: string;
  at?: string;
}

/** 复采复核（`recollection_recheck`）的逐集结论；`status` 只由服务端给出。 */
interface RecheckCheck {
  episode_id?: string;
  source_group_id?: string;
  status?: string;
  reason?: string;
}

interface PlanRecord {
  seq?: number;
  /** 复核响应额外携带的同一序号别名；与 `seq` 相同时优先读 `seq`。 */
  record_seq?: number;
  kind?: string;
  reason?: string;
  appended_by?: string;
  appended_at?: string;
  declared?: unknown;
  /** 是否本次记录让复采计数增加（仅新证明入账时为 true）。 */
  counts_toward_target?: boolean;
  /** 复采结果记录的逐集核验（append 时确定）。 */
  credit?: { credited?: unknown[]; unverified?: unknown[] } | null;
  /** 复核记录指向的原复采交付记录序号；原记录与复核记录都是只追加、不改写。 */
  target_record_seq?: number;
  checks?: RecheckCheck[];
  unknown_count?: number;
  checked_by?: string;
  checked_at?: string;
}

/**
 * 逐组复采进度：服务端在确认版本上累计的计数，不是页面推算。
 *
 * - 旧字段 `qualified_count` 仍是「历史入账」别名；`remaining_target` 是计入未知时的
 *   可确定差额，`null` 表示存在未确定项。
 * - `historical_*` 与 `current_*` 下标量旧后端没有：缺字段一律显示「未知」，
 *   不拿旧字段或目标值顶替。
 */
interface RecollectionProgress {
  task_id: string;
  scene_id: string;
  recollection_target?: number;
  qualified_count?: number;
  remaining_target?: number | null;
  historical_qualified_count?: number | null;
  historical_remaining_target?: number | null;
  current_valid_count?: number | null;
  current_invalid_count?: number | null;
  current_unknown_count?: number | null;
  current_remaining_target?: number | null;
}

/** 计划版本（GET /plans/{id}）；草稿与状态/事件/结果分列在同一响应里。 */
interface PlanView {
  plan_id: string;
  revision: number;
  status: string;
  confirmed_revision: number;
  policy_id?: string;
  inventory_id?: string;
  inventory_observed_at?: string;
  selection_digest?: string;
  change_reason?: string;
  created_by?: string;
  created_at?: string;
  feedback_refs?: { feedback_id: string; revision: number }[];
  groups?: PlanGroup[];
  events?: PlanEvent[];
  records?: PlanRecord[];
  /** 该版本（须已确认）的复采进度；草稿或没有计数时可能缺失/为空数组。 */
  recollection_progress?: RecollectionProgress[];
  /** 已确认版本的固定正文引用；采集任务承接计划时必须用它，不能用 selection_digest。 */
  plan_ref?: { plan_id?: string; revision?: number; sha256?: string };
  /** 承接复采建议时随计划正文保存的固定预览请求与分组摘要。 */
  proposal_ref?: { preview?: unknown; proposal_digest?: string };
  /**
   * 引用本版本固定正文引用的采集工作只读投影；仅「已确认且承接提案」的版本由服务端附加，
   * 读取不可用时只有 `status` 与空数组。展示全部交给 `ProposalBindingPanel`，本页不推算。
   */
  recollection_work_items?: RecollectionWorkItems;
  /** 服务端核验后写入的提案绑定；不可由客户端提交。 */
  proposal_binding?: {
    task_id?: string;
    scene_id?: string;
    proposal_digest?: string;
    input_digest?: string;
    observed_state_digest?: string;
    suggested_new_qualified_count?: number;
    instruction?: string;
    recollection_target?: number;
  };
}

interface PlanExport {
  export_version: number;
  plan_id: string;
  revision: number;
  exported_at: string;
  plan: unknown;
  events: unknown[];
  records: unknown[];
  recollection_progress?: RecollectionProgress[];
  /** 导出正文同样带采集工作只读投影；导出文件原样下载，本页不加工。 */
  recollection_work_items?: RecollectionWorkItems;
}

// ---- 文案表 ----

const kFrame: Record<string, string> = {
  offline_validation: "离线验证",
  robot_validation: "真机验证",
  online_feedback: "线上反馈",
};

const kRole: Record<string, string> = {
  validation: "验证",
  diagnostic: "诊断",
  independent_test: "独立测试",
};

const kKind: { value: string; label: string; hint: string }[] = [
  { value: "weak", label: "薄弱 · 可投入", hint: "有证据表明值得优先改进；可填写两类额度。" },
  { value: "regressed", label: "退化 · 可投入", hint: "相对参考版本退化；也需口径可比，可填写两类额度。" },
  { value: "insufficient_evidence", label: "证据不足 · 先补验证", hint: "样本或记录不足；额度必须为 0。" },
  { value: "not_evaluated", label: "未评估 · 未知", hint: "没有验证覆盖；额度必须为 0。" },
];

const kRecordKind: { value: string; label: string }[] = [
  { value: "handover", label: "交接" },
  { value: "receipt", label: "签收回执" },
  { value: "annotation", label: "标注结果" },
  { value: "recollection", label: "复采交付" },
  { value: "quality", label: "质量复核" },
  { value: "training", label: "实际训练使用" },
  { value: "validation", label: "后续验证" },
  { value: "issue", label: "问题或失效反馈" },
  { value: "recollection_recheck", label: "复采复核" },
];

const kStatusText: Record<string, string> = {
  draft: "草稿",
  confirmed: "已确认",
  cancelled: "已取消",
};

/** 常见的服务端业务码 → 人能照做的动作。 */
const kCodeHint: Record<string, string> = {
  version_conflict: "草稿已被他人改过。重新读取，确认后再提交。",
  invalid_state: "当前状态不接受这个动作。重新读取计划状态。",
  plan_conflict: "计划编号或目标版本已存在。",
  work_conflict: "所选工作项已被其他已确认计划占用；不自动替换名单，请人工决定。",
  evidence_changed: "证据在生成后已变化。重新读取并建立新版本。",
  evidence_unavailable: "证据当前不可读。补齐文件后再试。",
  reference_mismatch: "报告与库存的参考模型或任务/场景映射不一致。",
  assessment_not_supported: "该判断缺少可规划依据：报告不可规划、独立测试，或未提供可比报告。",
  invalid_evidence: "固定文件内容不满足所需字段。",
  invalid_artifact: "固定引用不完整：需要包、版本、清单摘要、路径、文件摘要五项。",
  forbidden: "当前项目没有此权限或登录状态已改变。",
  not_found: "记录不存在或无权查看。",
  cluster_version_too_old: "集群尚未全部支持该能力。",
  database_unavailable: "元数据尚未跟上主节点，请稍后重试。",
  invalid_request: "请求内容不完整或超出范围（例如缺少记录序号或复核原因）。",
  invalid_policy: "复采分析策略文件不是受支持的 v1 格式，或分组字段缺失、越界、重复。",
  preview_evidence_limit: "预览读取的固定证据超过上限；请拆分或减少引用后重试。",
  recollection_conflict: "该任务×场景的复采承诺或采集工作尚未处置；先处置或合并，不重复分配同一缺口。",
  recollection_quota_exceeded: "同一承诺下的累计分配量已超过计划复采目标。",
  active_recollection_pending: "同一任务×场景已有正在执行的复采承诺；先结清或结算采集任务，再取消计划。",
};

const kPlanIdPattern = /^[a-f0-9]{32}$/;
const kHashPattern = /^[0-9a-f]{64}$/;
const kMaxReasonBytes = 4096;
const kMaxGroups = 64;
const kMaxRefs = 32;

// ---- 纯函数 ----

/** 服务端返回的字段不一定存在；只读访问统一走这里，避免渲染时抛错。 */
function obj(v: unknown): Record<string, unknown> {
  return v !== null && typeof v === "object" && !Array.isArray(v) ? (v as Record<string, unknown>) : {};
}

function num(v: unknown): number | null {
  if (typeof v === "number" && Number.isFinite(v)) return v;
  if (typeof v === "string" && /^-?\d+(?:\.\d+)?$/.test(v.trim())) return Number(v);
  return null;
}

function text(v: unknown): string {
  return typeof v === "string" ? v : "";
}

/** 错误详情里逐条原因（blockers/conflicts/gap 列表）。 */
function detailList(v: unknown): string[] {
  if (!Array.isArray(v)) return [];
  const out: string[] = [];
  for (const item of v.slice(0, 12)) {
    if (typeof item === "string") out.push(item === "" ? "（未注明）" : item);
    else if (item !== null && typeof item === "object") {
      const m = obj(item);
      const label = [m.task_id, m.scene_id].map(text).filter((s) => s !== "").join(" / ");
      const rest = [m.reason, m.reserved_by_plan_id ? `被计划 ${text(m.reserved_by_plan_id).slice(0, 8)} 占用` : "", text(m.reason)].filter((s) => s !== "");
      out.push([label, rest[0] ?? "", rest[1] ?? ""].filter((s) => s !== "").join(" · ") || "（无说明）");
    }
  }
  return out;
}

/** 错误 → 可读说明。`details.details` 是服务端 `error.details`。 */
function describeFailure(err: unknown): { message: string; hint: string; items: string[] } {
  if (err instanceof SpApiError) {
    const extra = obj(obj(err.details).details);
    const items = [
      ...detailList(extra.conflicts),
      ...detailList(extra.blockers),
      ...detailList(extra.gaps),
    ];
    return {
      message: `${err.status} ${err.code}：${err.message}${err.requestId ? `（请求 ${err.requestId.slice(0, 8)}）` : ""}`,
      hint: kCodeHint[err.code] ?? "",
      items,
    };
  }
  return { message: describeApiError(err), hint: "", items: [] };
}

function formatTime(strValue: string | undefined): string {
  if (!strValue) return "—";
  const d = new Date(strValue);
  return Number.isNaN(d.getTime()) ? strValue : d.toLocaleString("zh-CN", { hour12: false });
}

function shortId(strValue: string): string {
  return strValue.length > 8 ? `${strValue.slice(0, 8)}…` : strValue;
}

/**
 * 把服务端的各类「缺口」渲染成可读名目。
 *
 * - `gaps` 既可能是字符串码（`source_report_refs_missing`），也可能是 `{path, reason}` 引用缺口。
 * - 库存记录里的 `plannable_reasons` 是对象数组（`{inventory_or_isolation_incomplete}`）。
 */
function gapLabels(arr: unknown, field: string): string[] {
  if (!Array.isArray(arr)) return [];
  const out: string[] = [];
  for (const item of arr) {
    if (typeof item === "string") out.push(item === "" ? "（未注明）" : item);
    else if (item !== null && typeof item === "object") {
      const m = obj(item);
      const p = text(m.path ?? m.field ?? m.ref ?? field);
      const r = text(m.reason ?? m.code ?? m.message);
      out.push([p, r].filter((s) => s !== "").join("：") || "（未注明）");
    }
  }
  return out;
}

function scaleText(raw: unknown): string {
  const m = obj(raw);
  const parts: string[] = [];
  for (const [key, value] of Object.entries(m)) {
    const n = num(value);
    parts.push(`${key} ${n ?? "未知"}`);
  }
  return parts.join(" · ");
}

// ---- 草稿模型 ----

interface DraftGroupInput {
  task_id: string;
  scene_id: string;
  kind: string;
  reason: string;
  /** 仅 `regressed` 使用：可比较的已登记固定报告（`assessment.compare_to`）。 */
  compare_to: { feedback_id: string; revision: number } | null;
  priority_order: number | "";
  annotation_quota: number | "";
  recollection_target: number | "";
}

/** 报告身份键 `feedback_id|revision`，与勾选集合同形。 */
function refKey(strFeedbackId: string, nRevision: number): string {
  return `${strFeedbackId}|${nRevision}`;
}

/**
 * 拆分身份键：按最后一个 `|` 切分。
 *
 * `feedback_id` 是引擎的不透明 ID（可含 `|`），只有末尾的版本号是数字，
 * 因此不能用 `split("|")`。
 *
 * @param strKey `refKey` 产生的键。
 * @returns 报告 ID 与版本号；没有分隔符时版本为 NaN（由调用方按无效处理）。
 */
function parseRefKey(strKey: string): { feedback_id: string; revision: number } {
  const nCut = strKey.lastIndexOf("|");
  if (nCut < 0) return { feedback_id: strKey, revision: Number.NaN };
  return { feedback_id: strKey.slice(0, nCut), revision: Number(strKey.slice(nCut + 1)) };
}

/**
 * 引擎的不透明 ID（`validOpaqueId`）：非空、≤128 字节、无 `/` 与控制字符。
 *
 * 这些 ID 不是十六进制（例如 `validation-1`），不能拿计划编号的形式去校验。
 */
function isOpaqueId(strValue: string): boolean {
  if (strValue === "" || new TextEncoder().encode(strValue).length > 128) return false;
  for (let i = 0; i < strValue.length; i += 1) {
    const nCode = strValue.charCodeAt(i);
    if (nCode < 0x20 || nCode === 0x7f) return false;
    if (strValue[i] === "/") return false;
  }
  return true;
}

/** 比较依据：可接受的不透明报告 ID + 安全正整数版本。 */
function isComparableRef(v: DraftGroupInput["compare_to"]): v is NonNullable<DraftGroupInput["compare_to"]> {
  if (v === null) return false;
  return isOpaqueId(v.feedback_id) && Number.isSafeInteger(v.revision) && v.revision >= 1;
}

interface DraftConflict {
  group: string;
  reasons: string[];
}

interface DraftCheck {
  ok: boolean;
  conflicts: DraftConflict[];
  groups: Record<string, unknown>[];
}

/** 额度只对 weak/regressed 生效；其它判断下非 0 会被服务端拒绝。 */
function quotasApply(kind: string): boolean {
  return kind === "weak" || kind === "regressed";
}

function parseCount(value: number | ""): number {
  return value === "" ? 0 : value;
}

/**
 * 提交前把草稿转成服务端分组：只发送人工可编辑字段，顺序按优先序号重排。
 *
 * 与 parseGroupRequests 的约束一一对应，先在本页给出定位到分组的错误，
 * 避免把半份草稿发上去再收 400。
 */
function validateDraft(items: DraftGroupInput[], ownRefs: ReadonlySet<string>): DraftCheck {
  const conflicts: DraftConflict[] = [];
  const groups: Record<string, unknown>[] = [];
  const seenPair = new Set<string>();
  const seenRank = new Set<number>();
  if (items.length === 0) {
    return { ok: false, conflicts: [{ group: "整体", reasons: ["至少需要一个任务×场景分组。"] }], groups: [] };
  }
  if (items.length > kMaxGroups) {
    return { ok: false, conflicts: [{ group: "整体", reasons: [`分组超过上限 ${kMaxGroups}。`] }], groups: [] };
  }
  for (const item of items) {
    const reasons: string[] = [];
    const pair = `${item.task_id}\u0000${item.scene_id}`;
    if (item.task_id.trim() === "" || item.scene_id.trim() === "") reasons.push("任务与场景都必填。");
    else if (seenPair.has(pair)) reasons.push("同一任务/场景重复。");
    else seenPair.add(pair);
    if (!kKind.some((k) => k.value === item.kind)) reasons.push("请选择判断类型。");
    const bRegressed = item.kind === "regressed";
    const cmp = item.compare_to;
    if (bRegressed) {
      if (!isComparableRef(cmp)) {
        reasons.push("退化判断必须选择一份可比较的已登记报告（比较依据）。");
      } else if (ownRefs.has(refKey(cmp.feedback_id, cmp.revision))) {
        // 比较依据不能是本次引用的同一份；服务端还会核对模型/映射/口径是否一致。
        reasons.push("比较依据不能是本次引用的同一份报告。");
      }
    }
    if (item.reason.trim() === "") reasons.push("判断理由必填。");
    if (new TextEncoder().encode(item.reason).length > kMaxReasonBytes) reasons.push("理由过长。");
    const rank = item.priority_order;
    if (rank === "" || !Number.isInteger(rank) || rank < 1) reasons.push("优先序号必须是正整数。");
    else if (seenRank.has(rank)) reasons.push(`优先序号 ${rank} 与其它分组重复。`);
    else seenRank.add(rank);
    const nQuota = parseCount(item.annotation_quota);
    const nTarget = parseCount(item.recollection_target);
    if (!Number.isInteger(nQuota) || nQuota < 0) reasons.push("标注额度必须是非负整数。");
    if (!Number.isInteger(nTarget) || nTarget < 0) reasons.push("复采目标必须是非负整数。");
    if (!quotasApply(item.kind) && (nQuota !== 0 || nTarget !== 0)) {
      reasons.push("该判断不产生选择或复采，标注额度与复采目标必须为 0。");
    }
    const label = `${item.task_id || "（任务缺失）"} / ${item.scene_id || "（场景缺失）"}`;
    if (reasons.length > 0) {
      conflicts.push({ group: label, reasons });
      continue;
    }
    const assessment: Record<string, unknown> = { kind: item.kind, reason: item.reason.trim() };
    // 仅退化判断携带 compare_to；其它判断不发送该字段（服务端按 kind 校验支撑证据）。
    if (item.kind === "regressed" && item.compare_to !== null) {
      assessment.compare_to = {
        feedback_id: item.compare_to.feedback_id,
        revision: item.compare_to.revision,
      };
    }
    groups.push({
      task_id: item.task_id.trim(),
      scene_id: item.scene_id.trim(),
      assessment,
      priority_order: rank,
      annotation_quota: nQuota,
      recollection_target: nTarget,
    });
  }
  groups.sort((a, b) => (a.priority_order as number) - (b.priority_order as number));
  return { ok: conflicts.length === 0, conflicts, groups };
}

/** 由已有计划分组生成可编辑草稿（修订时回填）。 */
function draftFromPlan(groups: PlanGroup[] | undefined): DraftGroupInput[] {
  return (groups ?? []).map((g): DraftGroupInput => ({
    task_id: text(g.task_id),
    scene_id: text(g.scene_id),
    kind: text(g.assessment?.kind),
    reason: text(g.assessment?.reason),
    compare_to: parseCompareTo(g.assessment?.compare_to),
    priority_order: Number.isInteger(g.priority_order) && g.priority_order > 0 ? Number(g.priority_order) : "",
    annotation_quota: Number.isInteger(g.annotation_quota) ? Number(g.annotation_quota) : 0,
    recollection_target: Number.isInteger(g.recollection_target) ? Number(g.recollection_target) : 0,
  })).sort((a, b) => (Number(a.priority_order) || 0) - (Number(b.priority_order) || 0));
}

/** 回填比较依据：只接受完整的 `{feedback_id, revision}`，否则视为未选。 */
function parseCompareTo(v: unknown): { feedback_id: string; revision: number } | null {
  const m = obj(v);
  const strId = text(m.feedback_id);
  const nRev = num(m.revision);
  if (!isOpaqueId(strId) || nRev === null || !Number.isSafeInteger(nRev) || nRev < 1) return null;
  return { feedback_id: strId, revision: nRev };
}

/** 新建分组时的默认值：判断待选，比较依据留空。 */
function emptyGroup(nRank: number): DraftGroupInput {
  return {
    task_id: "", scene_id: "", kind: "", reason: "", compare_to: null,
    priority_order: nRank, annotation_quota: 0, recollection_target: 0,
  };
}

/**
 * 本地草稿与当前查看版本是否一致（确认/修订前的必要前置）。
 *
 * - 比较的是「保存版本的分组」而非最后一次生成结果：确认只冻结服务端已保存的名单。
 * - 本地改动尚未保存时，确认会把未保存的额度/分组提交给服务端校验，因此必须禁用，
 *   让用户先「保存为新版本」或重新生成。
 */
function draftDiff(
  local: DraftGroupInput[],
  saved: DraftGroupInput[],
  localRefs: ReadonlySet<string>,
  savedRefs: ReadonlySet<string>,
  strLocalInventory: string,
  strSavedInventory: string,
): string[] {
  const arrDiff: string[] = [];
  const key = (g: DraftGroupInput) => `${g.task_id}\u0000${g.scene_id}`;
  const mapLocal = new Map(local.map((g) => [key(g), g]));
  const mapSaved = new Map(saved.map((g) => [key(g), g]));
  for (const g of local) {
    if (g.task_id === "" || g.scene_id === "") continue;
    const savedGroup = mapSaved.get(key(g));
    if (savedGroup === undefined) {
      arrDiff.push(`新增分组 ${g.task_id} / ${g.scene_id}`);
      continue;
    }
    if (text(savedGroup.kind) !== text(g.kind)) arrDiff.push(`${g.task_id} / ${g.scene_id} 判断有改动`);
    if (text(savedGroup.reason) !== text(g.reason)) arrDiff.push(`${g.task_id} / ${g.scene_id} 理由有改动`);
    const strCmpLocal = g.compare_to === null ? "" : refKey(g.compare_to.feedback_id, g.compare_to.revision);
    const strCmpSaved = savedGroup.compare_to === null ? "" : refKey(savedGroup.compare_to.feedback_id, savedGroup.compare_to.revision);
    if (strCmpLocal !== strCmpSaved) arrDiff.push(`${g.task_id} / ${g.scene_id} 比较依据有改动`);
    if (parseCount(savedGroup.priority_order) !== parseCount(g.priority_order)) arrDiff.push(`${g.task_id} / ${g.scene_id} 优先序号有改动`);
    if (parseCount(savedGroup.annotation_quota) !== parseCount(g.annotation_quota)) arrDiff.push(`${g.task_id} / ${g.scene_id} 标注额度有改动`);
    if (parseCount(savedGroup.recollection_target) !== parseCount(g.recollection_target)) arrDiff.push(`${g.task_id} / ${g.scene_id} 复采目标有改动`);
  }
  for (const g of saved) {
    if (!mapLocal.has(key(g))) arrDiff.push(`移出分组 ${g.task_id} / ${g.scene_id}`);
  }
  for (const strRef of localRefs) {
    if (!savedRefs.has(strRef)) arrDiff.push(`新增报告 ${shortId(parseRefKey(strRef).feedback_id)}`);
  }
  for (const strRef of savedRefs) {
    if (!localRefs.has(strRef)) arrDiff.push(`移除报告 ${shortId(parseRefKey(strRef).feedback_id)}`);
  }
  if (strSavedInventory !== "" && strLocalInventory !== "" && strLocalInventory !== strSavedInventory) {
    arrDiff.push("库存已更换");
  }
  return arrDiff;
}


/**
 * 只可审计、不能进入规划的登记：独立测试或服务端判定不可规划。
 *
 * 它们仍可展开查看原始指标与缺口，但勾选框不向计划提供（服务端也会以 422 拒绝）。
 */
function isAuditOnly(fb: FeedbackItem): boolean {
  return !fb.plannable || fb.dataset_role === "independent_test";
}

/** 计划引用的报告身份集合（`feedback_id|revision`）。 */
function savedRefsOf(plan: PlanView | null): { feedback_id: string; revision: number }[] {
  return plan?.feedback_refs ?? [];
}

/**
 * 取某分组的服务端复采进度（按任务/场景精确匹配）。
 *
 * @returns 该组进度；没有计数条目时为 null（未知），不按目标或已选名单推算。
 */
function progressFor(
  arrProgress: RecollectionProgress[] | undefined,
  strTask: string,
  strScene: string,
): RecollectionProgress | null {
  if (!Array.isArray(arrProgress)) return null;
  return arrProgress.find((p) => text(p.task_id) === strTask && text(p.scene_id) === strScene) ?? null;
}

/**
 * 读一个计数字段；缺失、`null` 或非数字都返回 null（显示「未知」）。
 *
 * 旧后端没有 `historical_*`/`current_*` 字段，绝不能退回旧别名或目标值冒充这些口径。
 */
function countOrNull(v: unknown): number | null {
  const n = num(v);
  return n !== null && n >= 0 ? n : null;
}

/** 计数显示：未知只写「未知」，不写 0。 */
function countText(v: unknown): string {
  const n = countOrNull(v);
  return n === null ? "未知" : String(n);
}

/**
 * 记录是否仍可触发复核：只追加的复采交付、序号已确认。
 *
 * 复核记录本身、交接/回执等没有复采入账的记录都不在此列。
 */
function isRecheckableRecord(r: PlanRecord): r is PlanRecord & { seq: number } {
  return text(r.kind) === "recollection" && r.counts_toward_target === true &&
    typeof r.seq === "number" && Number.isSafeInteger(r.seq) && r.seq > 0;
}

/** 该复采记录在列表里是否已有复核记录（按目标记录序号匹配）。 */
function rechecksOf(arrRecords: PlanRecord[] | undefined, nSeq: number): PlanRecord[] {
  if (!Array.isArray(arrRecords)) return [];
  return arrRecords.filter((r) => text(r.kind) === "recollection_recheck" && num(r.target_record_seq) === nSeq);
}

/** 人工交接（无外部固定文件）的记录类型；其余结果类型必须带固定 artifact。 */
const kManualHandoverKinds: readonly string[] = ["handover", "receipt"];

/**
 * 只能由专用动作追加、不出现在「记录类型」下拉里的记录。
 *
 * 复核必须绑定原交付序号并另走确认流程，手选 `kind` 会绕过目标校验。
 */
const kAppendOnlyKinds: readonly string[] = ["recollection_recheck"];

const kWorkType: { value: string; label: string }[] = [
  { value: "annotation", label: "标注交接" },
  { value: "recollection", label: "复采交接" },
];

/**
 * 记录绑定的确认版本。
 *
 * - 已确认计划 → 其确认版本本身（查看旧/历史版本时不可绑定）。
 * - 草稿视图 → 只有「已保存版本就是同一确认版本」时才能取到冻结名单摘要；
 *   摘要未知时返回 null，要求先打开确认版，绝不猜摘要、也不拿当前草稿的摘要去配对旧版本。
 *
 * @param plan 当前查看的计划版本。
 * @param saved 已保存版本（查看草稿时即已确认的版本）。
 * @returns 绑定的确认版本号与冻结名单摘要；不可绑定时为 null。
 */
function resolveConfirmedTarget(
  plan: PlanView | null,
  saved: PlanView | null,
): { revision: number; selection_digest: string } | null {
  if (plan === null) return null;
  if (plan.status === "confirmed" && plan.confirmed_revision > 0) {
    // 已确认计划只在其确认版本上可绑定；查看的历史版本另由打开确认版解决。
    if (plan.revision === plan.confirmed_revision) {
      return { revision: plan.confirmed_revision, selection_digest: text(plan.selection_digest) };
    }
    return null;
  }
  if (plan.status === "draft" && plan.confirmed_revision > 0 &&
    saved !== null && saved.plan_id === plan.plan_id &&
    saved.status === "confirmed" &&
    saved.revision === plan.confirmed_revision) {
    return { revision: saved.revision, selection_digest: text(saved.selection_digest) };
  }
  return null;
}

/** 记录按钮是否可用：固定文件类只需有效引用；人工交接还需接收方与已知名单摘要。 */
function canAppendRecord(
  plan: PlanView | null,
  saved: PlanView | null,
  strKind: string,
  strReason: string,
  strRaw: string,
  strRecipient: string,
): boolean {
  if (plan === null || strReason.trim() === "") return false;
  if (strKind === "handover" || strKind === "receipt") {
    const target = resolveConfirmedTarget(plan, saved);
    return target !== null && text(target.selection_digest) !== "" && strRecipient.trim() !== "";
  }
  return strRaw.trim() !== "";
}

/** 粘贴一个固定引用：只接受服务端要求的五项，其余字段视而不见。 */
function parseArtifact(strRaw: string): { value?: FixedArtifact; error?: string } {
  let parsed: unknown;
  try {
    parsed = JSON.parse(strRaw);
  } catch {
    return { error: "不是合法 JSON。" };
  }
  const m = obj(parsed);
  const strPackage = text(m.package_id);
  const nVersion = num(m.version);
  const strManifest = text(m.manifest_digest);
  const strPath = text(m.path);
  const strSha = text(m.sha256);
  if (strPackage === "" || !kPlanIdPattern.test(strPackage)) return { error: "package_id 必须是 32 位小写十六进制。" };
  if (nVersion === null || !Number.isInteger(nVersion) || nVersion < 1) return { error: "version 必须是正整数。" };
  if (!kHashPattern.test(strManifest)) return { error: "manifest_digest 必须是 64 位小写十六进制。" };
  if (strPath === "") return { error: "path 不能为空。" };
  if (!kHashPattern.test(strSha)) return { error: "sha256 必须是 64 位小写十六进制。" };
  return { value: { package_id: strPackage, version: nVersion, manifest_digest: strManifest, path: strPath, sha256: strSha } };
}

// ---- 小组件 ----

function ErrorBlock({ strError }: { strError: { message: string; hint: string; items: string[] } | null }) {
  if (strError === null) return null;
  return (
    <div className={styles.errorBox} role="alert">
      <p className={styles.errorText}>{strError.message}</p>
      {strError.hint !== "" && <p className={styles.errorHint}>{strError.hint}</p>}
      {strError.items.length > 0 && (
        <ul className={styles.errorList}>
          {strError.items.map((strItem, i) => <li key={`${i}-${strItem}`}>{strItem}</li>)}
        </ul>
      )}
    </div>
  );
}

function Note({ children }: { children: ReactNode }) {
  return <p className={styles.note} role="status">{children}</p>;
}

function ReasonField({
  label, value, onChange, hint, required, id,
}: {
  label: string; value: string; onChange: (v: string) => void; hint?: string; required?: boolean; id: string;
}) {
  const nBytes = new TextEncoder().encode(value).length;
  const bOver = nBytes > kMaxReasonBytes;
  return (
    <div className={styles.field}>
      <label htmlFor={id}>{label}{required && <span className={styles.req} aria-hidden="true"> *</span>}</label>
      <textarea
        id={id}
        value={value}
        onChange={(e) => onChange(e.target.value)}
        aria-invalid={bOver || (required === true && value.trim() === "") || undefined}
        aria-describedby={hint ? `${id}-hint` : undefined}
        rows={2}
      />
      <div className={styles.fieldMeta} id={hint ? `${id}-hint` : undefined}>
        {hint && <span>{hint}</span>}
        <span className={bOver ? styles.overLimit : undefined}>{nBytes} / {kMaxReasonBytes} 字节</span>
      </div>
    </div>
  );
}

function Badge({ children, tone }: { children: ReactNode; tone: "gray" | "blue" | "orange" | "green" | "red" }) {
  return <span className={`${styles.badge} ${styles[`badge_${tone}`]}`}>{children}</span>;
}

// ---- 页面 ----

/**
 * 主动学习工作流页。
 *
 * Props 要点：
 * - `api` 已绑定当前项目与用户；实例变化（切换项目/端点/用户）时清空全部页面状态，
 *   丢弃在途响应，避免把旧项目的草稿或计划画到新项目上。
 */
export function ActiveLearningPage({ api }: { api: ApiClient }) {
  const { session } = useAuth();
  const strProject = session?.current_project_id ?? "";

  // 能力与项目读数
  const [optCap, setOptCap] = useState<{
    enabled: boolean;
    inspection_policy?: string;
    /** 固定提案承接（cv=41，复采建议）；缺键按未开启处理。 */
    recollection_proposal_enabled?: boolean;
    /**
     * 固定待标注提案承接（cv=43，只承接 annotate_existing）；缺键按未开启处理。
     *
     * 与 cv=41 分开判断：集群只支持 cv=41 时仍可承接新采建议，但不会给出待标注承接入口；
     * 缺字段不是「未知」，按未开启处理，避免把不支持的写操作发给旧集群。
     */
    recollection_annotation_proposal_enabled?: boolean;
  } | null>(null);
  const [strCapError, setStrCapError] = useState<string | null>(null);
  const [bCapLoading, setBCapLoading] = useState(true);

  // 登记入口：报告 / 库存
  const [strRegTab, setStrRegTab] = useState<"feedback" | "inventory">("feedback");
  const [strFeedbackRaw, setStrFeedbackRaw] = useState("");
  const [strFeedbackReason, setStrFeedbackReason] = useState("");
  const [strInventoryRaw, setStrInventoryRaw] = useState("");
  const [strInventoryReason, setStrInventoryReason] = useState("");
  const [regError, setRegError] = useState<{ message: string; hint: string; items: string[] } | null>(null);
  const [strRegNote, setStrRegNote] = useState<string | null>(null);
  const [bRegBusy, setBRegBusy] = useState(false);

  // 列表
  const [arrFeedback, setArrFeedback] = useState<FeedbackItem[]>([]);
  const [arrInventory, setArrInventory] = useState<InventoryItem[]>([]);
  const [arrPlans, setArrPlans] = useState<PlanListItem[]>([]);
  const [bListsLoading, setBListsLoading] = useState(false);
  const [strListError, setStrListError] = useState<string | null>(null);
  const [nListEpoch, setNListEpoch] = useState(0);
  const [setExpanded, setSetExpanded] = useState<ReadonlySet<string>>(new Set());
  // 默认只列可规划报告；独立测试/证据不全的记录只在显式查看时出现，且不能勾选进计划。
  const [bShowAuditOnly, setBShowAuditOnly] = useState(false);

  // 计划编辑
  const [strInventoryChoice, setStrInventoryChoice] = useState("");
  const [setRefs, setSetRefs] = useState<ReadonlySet<string>>(new Set());
  const [arrDraft, setArrDraft] = useState<DraftGroupInput[]>([]);
  const [optTarget, setOptTarget] = useState<{ plan_id: string; revision: number } | null>(null);
  const [optPlan, setOptPlan] = useState<PlanView | null>(null);
  // 已保存版本（只读预览与「改动未保存」判定的基准）；编辑历史版本时与 optPlan 分离。
  const [optSaved, setOptSaved] = useState<PlanView | null>(null);
  const [bRevising, setBRevising] = useState(false);
  const [, setBPlanLoading] = useState(false);
  const [planError, setPlanError] = useState<{ message: string; hint: string; items: string[] } | null>(null);
  const [arrConflicts, setArrConflicts] = useState<DraftConflict[]>([]);
  const [strChangeReason, setStrChangeReason] = useState("");
  const [strConfirmReason, setStrConfirmReason] = useState("");
  const [strCancelReason, setStrCancelReason] = useState("");
  const [strRecordKind, setStrRecordKind] = useState("handover");
  const [strRecordReason, setStrRecordReason] = useState("");
  const [strRecordRaw, setStrRecordRaw] = useState("");
  // 人工交接（无固定文件）的接收方与工作类型；摘要始终取绑定确认版的冻结值。
  const [strHandoverRecipient, setStrHandoverRecipient] = useState("");
  const [strHandoverWorkType, setStrHandoverWorkType] = useState("annotation");
  // 复采复核：记录列表里的原交付序号 + 人工复核原因。提交后一次性清空回读。
  const [optRecheckSeq, setOptRecheckSeq] = useState<number | null>(null);
  const [strRecheckReason, setStrRecheckReason] = useState("");
  const [bPlanBusy, setBPlanBusy] = useState(false);
  const [strPlanNote, setStrPlanNote] = useState<string | null>(null);

  // 在途/幂等管理
  const apiRef = useRef(api);
  apiRef.current = api;
  const nActionRef = useRef(0);
  const bPlanBusyRef = useRef(false);
  const mapIntentKeyRef = useRef(new Map<string, string>());
  const { elConfirm, request: requestConfirm } = useConfirmAction();
  const idPrefix = useId();

  const bCapEnabled = optCap?.enabled === true;
  const bCanWrite = ((session?.projects.find((p) => p.project_id === strProject)?.can_write ?? false)
    && (api.isAdmin || api.hasPermission("data.manage"))) && bCapEnabled;
  // 预览与提案承接都另需训练交付权限；权限表显式列出且不含该权限时才隐藏入口。
  const bCanPreview = bCanWrite && api.hasPermission("training.deliver");
  const bProposalEnabled = optCap?.recollection_proposal_enabled === true;
  // 待标注提案承接独立门控（cv=43）：缺字段按未开启；不影响上面的 cv=41 复采承接，
  // 也不影响人工草稿里的标注额度（那条路径不经过固定提案）。
  const bAnnotationProposalEnabled = optCap?.recollection_annotation_proposal_enabled === true;

  // ---- 读取能力 ----

  const loadCapability = useCallback(async (signal?: AbortSignal) => {
    setBCapLoading(true);
    setStrCapError(null);
    try {
      const jsCap = await apiRef.current.activeLearningCapability(signal);
      if (!signal?.aborted) setOptCap(jsCap);
    } catch (err) {
      if (!signal?.aborted) {
        setOptCap(null);
        setStrCapError(describeApiError(err));
      }
    } finally {
      if (!signal?.aborted) setBCapLoading(false);
    }
    // 不依赖 api：它随会话刷新重建，但不是"要重探"的信号；
    // 否则 403 → 刷新权限 → 新 api → effect 重跑 → 再 403，形成闪烁循环。
  }, []);

  useEffect(() => {
    const hAbort = new AbortController();
    void loadCapability(hAbort.signal);
    return () => hAbort.abort();
  }, [loadCapability]);

  // ---- 列表（能力开启后才读）----

  const loadLists = useCallback(async (signal?: AbortSignal) => {
    setBListsLoading(true);
    setStrListError(null);
    try {
      const [jsFb, jsInv, jsPlans] = await Promise.all([
        apiRef.current.activeLearningList<FeedbackItem>("feedback", undefined, signal),
        apiRef.current.activeLearningList<InventoryItem>("inventories", undefined, signal),
        apiRef.current.activeLearningList<PlanListItem>("plans", undefined, signal),
      ]);
      if (signal?.aborted) return;
      setArrFeedback(Array.isArray(jsFb.items) ? jsFb.items : []);
      setArrInventory(Array.isArray(jsInv.items) ? jsInv.items : []);
      setArrPlans(Array.isArray(jsPlans.items) ? jsPlans.items : []);
    } catch (err) {
      if (!signal?.aborted) setStrListError(describeApiError(err));
    } finally {
      if (!signal?.aborted) setBListsLoading(false);
    }
  }, []);

  useEffect(() => {
    setArrFeedback([]);
    setArrInventory([]);
    setArrPlans([]);
    setStrListError(null);
    if (!bCapEnabled) return;
    const hAbort = new AbortController();
    void loadLists(hAbort.signal);
    return () => hAbort.abort();
    // 同样不含 api：列表重拉的信号是能力开关与显式 epoch，不是客户端重建。
  }, [bCapEnabled, loadLists, nListEpoch]);

  /**
   * api 变化即视为「换项目/换人」：清空草稿、目标与在途动作，避免旧项目的计划被写回。
   *
   * 单独 effect 而不是散在列表逻辑里：能力尚未开启时草稿同样必须清空。
   */
  useEffect(() => {
    ++nActionRef.current;
    bPlanBusyRef.current = false;
    setBPlanBusy(false);
    mapIntentKeyRef.current.clear();
    setOptTarget(null);
    setOptPlan(null);
    setArrDraft([]);
    setSetRefs(new Set());
    setStrInventoryChoice("");
    setPlanError(null);
    setArrConflicts([]);
    setStrPlanNote(null);
    setSetExpanded(new Set());
    setStrHandoverRecipient("");
    setStrRecordRaw("");
    setStrRecordReason("");
    setOptRecheckSeq(null);
    setStrRecheckReason("");
  }, [api]);

  // ---- 写请求：意图级幂等键 + 单一在途 ----

  /**
   * 发送一个写请求。
   *
   * - 同一意图（路径 + 正文）在网络失败重试时复用同一个幂等键；成功后随即释放。
   * - 成功后自动重新读取计划与列表，避免界面停留在旧版本。
   */
  async function writePlan<T>(
    path: string,
    body: Record<string, unknown>,
    options: { syncPlan?: boolean; reloadLists?: boolean; revision?: number } = {},
  ): Promise<T | null> {
    if (!bCanWrite || bPlanBusyRef.current) return null;
    const strMapKey = `${path}|${JSON.stringify(body)}`;
    let strKey = mapIntentKeyRef.current.get(strMapKey);
    if (strKey === undefined) {
      strKey = crypto.randomUUID();
      mapIntentKeyRef.current.set(strMapKey, strKey);
    }
    const nAction = ++nActionRef.current;
    bPlanBusyRef.current = true;
    setBPlanBusy(true);
    setPlanError(null);
    setStrPlanNote(null);
    setArrConflicts([]);
    try {
      const jsResult = await api.activeLearningWrite<T>(path, body, strKey);
      mapIntentKeyRef.current.delete(strMapKey);
      return jsResult;
    } catch (err) {
      if (apiRef.current === api && nAction === nActionRef.current) setPlanError(describeFailure(err));
      return null;
    } finally {
      if (apiRef.current === api && nAction === nActionRef.current) {
        bPlanBusyRef.current = false;
        setBPlanBusy(false);
        if (options.reloadLists === true) setNListEpoch((n) => n + 1);
        if (options.syncPlan === true) void syncTargetPlan(options.revision);
      }
    }
  }

  /**
   * 重新读取计划的状态与事件/记录（当前查看版本）。
   *
   * 只有用户没有未保存编辑、且查看的就是该计划的最新版本时才回填草稿；
   * 否则保持用户的本地编辑，仅刷新只读预览与状态。
   */
  const syncTargetPlan = useCallback(async (nRevision?: number) => {
    const target = optTarget;
    if (target === null || apiRef.current !== api) return;
    setBPlanLoading(true);
    try {
      const jsPlan = await api.activeLearningPlan<PlanView>(target.plan_id, nRevision);
      if (apiRef.current !== api) return;
      setOptPlan(jsPlan);
      setOptSaved(jsPlan);
      setArrDraft((prev) => {
        const saved = draftFromPlan(jsPlan.groups);
        if (prev.length === 0) return saved;
        return draftDiff(prev, saved, setRefs, new Set(savedRefsOf(jsPlan).map((r) => `${r.feedback_id}|${r.revision}`)), "", "").length === 0
          ? saved
          : prev;
      });
    } catch (err) {
      if (apiRef.current === api) setPlanError(describeFailure(err));
    } finally {
      if (apiRef.current === api) setBPlanLoading(false);
    }
    // optTarget 变化由打开动作负责读取；这里只在提交成功后同步同一目标。
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [api, optTarget]);

  // ---- 登记 ----

  async function submitRegistration(kind: "feedback" | "inventory") {
    if (!bCanWrite || bPlanBusyRef.current) return;
    const strRaw = kind === "feedback" ? strFeedbackRaw : strInventoryRaw;
    const strReason = (kind === "feedback" ? strFeedbackReason : strInventoryReason).trim();
    setRegError(null);
    setStrRegNote(null);
    const parsed = parseArtifact(strRaw);
    if (parsed.value === undefined) {
      setRegError({ message: `固定引用无效：${parsed.error}`, hint: "", items: [] });
      return;
    }
    if (strReason === "") {
      setRegError({ message: "请填写核对理由。", hint: "", items: [] });
      return;
    }
    const bOk = await requestConfirm({
      strTitle: kind === "feedback" ? "登记这份验证报告？" : "登记这份固定库存？",
      strMessage: (
        <p>
          平台会按固定包版本读取实际字节并记录登记水位；同一身份同一摘要重复登记不会新增记录，
          不同内容会被拒绝。登记不会触发训练、部署或数据派发。
        </p>
      ),
      strConfirmLabel: kind === "feedback" ? "登记报告" : "登记库存",
      strCancelLabel: "返回检查",
      arrDetails: [
        { strLabel: "固定包", strValue: `${parsed.value.package_id.slice(0, 12)}… v${parsed.value.version}` },
        { strLabel: "清单摘要", strValue: shortId(parsed.value.manifest_digest) },
        { strLabel: "文件", strValue: parsed.value.path },
        { strLabel: "文件摘要", strValue: shortId(parsed.value.sha256) },
        { strLabel: "核对理由", strValue: strReason },
      ],
    });
    if (!bOk || !bCanWrite || bPlanBusyRef.current) return;
    const strPath = kind === "feedback" ? "feedback" : "inventories";
    // 指纹覆盖完整请求体（含 review_reason）：改理由即新的意图，不会复用旧键返回旧结果。
    const jsBody = { artifact: parsed.value, review_reason: strReason };
    const strMapKey = `${strPath}|${JSON.stringify(jsBody)}`;
    let strKey = mapIntentKeyRef.current.get(strMapKey);
    if (strKey === undefined) {
      strKey = crypto.randomUUID();
      mapIntentKeyRef.current.set(strMapKey, strKey);
    }
    const nAction = ++nActionRef.current;
    bPlanBusyRef.current = true;
    setBRegBusy(true);
    try {
      await api.activeLearningWrite(strPath, jsBody, strKey);
      mapIntentKeyRef.current.delete(strMapKey);
      if (apiRef.current !== api) return;
      setStrRegNote(kind === "feedback" ? "报告已登记。请核对列表中的可规划状态与缺口。" : "库存已登记。规划前请核对范围、水位与缺口。");
      if (kind === "feedback") {
        setStrFeedbackRaw("");
        setStrFeedbackReason("");
        setStrRegTab("feedback");
      } else {
        setStrInventoryRaw("");
        setStrInventoryReason("");
      }
      setNListEpoch((n) => n + 1);
    } catch (err) {
      if (apiRef.current === api && nAction === nActionRef.current) setRegError(describeFailure(err));
    } finally {
      if (apiRef.current === api && nAction === nActionRef.current) {
        bPlanBusyRef.current = false;
        setBRegBusy(false);
      }
    }
  }

  // ---- 计划读取与目标 ----

  async function openPlan(planId: string, revision?: number) {
    if (!kPlanIdPattern.test(planId)) {
      setPlanError({ message: "计划编号格式无效。", hint: "", items: [] });
      return;
    }
    setBPlanLoading(true);
    setPlanError(null);
    setArrConflicts([]);
    try {
      const jsPlan = await api.activeLearningPlan<PlanView>(planId, revision);
      if (apiRef.current !== api) return;
      setOptTarget({ plan_id: jsPlan.plan_id, revision: jsPlan.revision });
      setOptPlan(jsPlan);
      setOptSaved(jsPlan);
      setBRevising(false);
      setArrDraft(jsPlan.status === "draft" ? draftFromPlan(jsPlan.groups) : []);
      setStrInventoryChoice(text(jsPlan.inventory_id));
      setSetRefs(new Set((jsPlan.feedback_refs ?? []).map((r) => `${r.feedback_id}|${r.revision}`)));
      setStrChangeReason("");
      setStrConfirmReason("");
      setStrCancelReason("");
      setStrRecordKind("handover");
      setStrRecordReason("");
      setStrRecordRaw("");
      setStrHandoverRecipient("");
    } catch (err) {
      if (apiRef.current === api) {
        setOptPlan(null);
        setPlanError(describeFailure(err));
      }
    } finally {
      if (apiRef.current === api) setBPlanLoading(false);
    }
  }

  function startNewDraft() {
    setOptTarget(null);
    setOptPlan(null);
    setOptSaved(null);
    setBRevising(false);
    setArrDraft([]);
    setSetRefs(new Set());
    setStrInventoryChoice("");
    setPlanError(null);
    setStrPlanNote(null);
    setArrConflicts([]);
    setStrChangeReason("");
  }

  /**
   * 进入修订：以「已确认版本」为种子建立可编辑草稿。
   *
   * - 目标仍是同一 plan_id；保存后得到新草稿版本，确认前原确认版保持生效并继续可交接/结果。
   * - 报告引用与库存沿用确认版，避免在未确认前替换固定证据。
   */
  function startRevision() {
    if (optPlan === null || optPlan.confirmed_revision < 1) return;
    const source = optPlan;
    setBRevising(true);
    setOptSaved(source);
    setArrDraft(draftFromPlan(source.groups));
    setSetRefs(new Set((source.feedback_refs ?? []).map((r) => `${r.feedback_id}|${r.revision}`)));
    setStrInventoryChoice(text(source.inventory_id));
    setStrChangeReason("");
    setStrConfirmReason("");
    setStrCancelReason("");
    setPlanError(null);
    setArrConflicts([]);
    setStrPlanNote(`已进入修订：以第 ${source.confirmed_revision} 版为起点。保存后需重新确认，原确认版在此之前保持生效。`);
  }

  function exitRevision() {
    setBRevising(false);
    if (optSaved !== null) {
      setOptPlan(optSaved);
      setArrDraft(draftFromPlan(optSaved.groups));
      setSetRefs(new Set((optSaved.feedback_refs ?? []).map((r) => `${r.feedback_id}|${r.revision}`)));
      setStrInventoryChoice(text(optSaved.inventory_id));
    }
    setStrChangeReason("");
    setPlanError(null);
    setArrConflicts([]);
    setStrPlanNote(null);
  }

  function addGroupFromFeedback(strTask: string, strScene: string) {
    const strKey = `${strTask}|${strScene}`;
    if (arrDraft.some((g) => `${g.task_id}|${g.scene_id}` === strKey)) {
      setStrPlanNote("该任务/场景已在草稿中。");
      return;
    }
    const nRank = arrDraft.reduce((nMax, g) => Math.max(nMax, Number(g.priority_order) || 0), 0) + 1;
    setArrDraft([...arrDraft, {
      ...emptyGroup(nRank),
      task_id: strTask,
      scene_id: strScene,
    }]);
  }

  function updateGroup(index: number, patch: Partial<DraftGroupInput>) {
    setArrDraft(arrDraft.map((g, i) => {
      if (i !== index) return g;
      const next = { ...g, ...patch };
      // 换成不产生投入的判断时同步清零额度，避免提交后被拒。
      if (patch.kind !== undefined && !quotasApply(patch.kind)) {
        next.annotation_quota = 0;
        next.recollection_target = 0;
      }
      // 只有退化判断携带比较依据；切走后不再保留，避免误发给其它判断。
      if (patch.kind !== undefined && patch.kind !== "regressed") next.compare_to = null;
      return next;
    }));
  }

  // ---- 计划写入 ----

  function prepareDraft(): DraftCheck | null {
    const check = validateDraft(arrDraft, setRefs);
    setArrConflicts(check.conflicts);
    if (setRefs.size === 0) {
      setArrConflicts([...check.conflicts, { group: "证据", reasons: ["至少选择一份已登记的报告。" ] }]);
      return null;
    }
    if (setRefs.size > kMaxRefs) {
      setArrConflicts([...check.conflicts, { group: "证据", reasons: [`报告引用超过上限 ${kMaxRefs}。`] }]);
      return null;
    }
    if (!check.ok) return null;
    return check;
  }

  function selectedRefs(): { feedback_id: string; revision: number }[] {
    return [...setRefs].map((k) => {
      const { feedback_id: id, revision: rev } = parseRefKey(k);
      return { feedback_id: id, revision: Number(rev) };
    });
  }

  async function createPlan() {
    if (strInventoryChoice === "") {
      setPlanError({ message: "请选择一份已登记库存。", hint: "", items: [] });
      return;
    }
    const check = prepareDraft();
    if (check === null) return;
    const bOk = await requestConfirm({
      strTitle: "生成计划草稿？",
      strMessage: (
        <p>
          系统按批次轮转给出候选名单与各分组额度；这还不是训练数据，也不会派发采集。
          生成后仍需逐项核对名单、短缺与排除原因，再由人确认。
        </p>
      ),
      strConfirmLabel: "生成草稿",
      strCancelLabel: "返回检查",
      arrDetails: [
        { strLabel: "库存", strValue: shortId(strInventoryChoice) },
        { strLabel: "报告", strValue: `${setRefs.size} 份` },
        { strLabel: "分组", strValue: `${check.groups.length} 组` },
      ],
    });
    if (!bOk) return;
    const jsPlan = await writePlan<PlanView>("plans", {
      expected_revision: 0,
      inventory_id: strInventoryChoice,
      feedback_refs: selectedRefs(),
      groups: check.groups,
    }, { reloadLists: true });
    if (jsPlan !== null) {
      setOptTarget({ plan_id: jsPlan.plan_id, revision: jsPlan.revision });
      setOptPlan(jsPlan);
      setOptSaved(jsPlan);
      setBRevising(false);
      setArrDraft(draftFromPlan(jsPlan.groups));
      setStrPlanNote("草稿已生成。核对下方只读名单、缺口与排除原因后确认。");
    }
  }

  async function revisePlan() {
    if (optPlan === null || optTarget === null) return;
    if (strChangeReason.trim() === "") {
      setPlanError({ message: "请填写修订原因。", hint: "", items: [] });
      return;
    }
    const check = prepareDraft();
    if (check === null) return;
    const bOk = await requestConfirm({
      strTitle: "保存为新草稿版本？",
      strMessage: <p>已确认的版本不会被改写；新版本保存后仍需人工确认。执行方已有的工作不会因修订自动撤销。</p>,
      strConfirmLabel: "保存新版本",
      strCancelLabel: "继续编辑",
      arrDetails: [
        { strLabel: "当前版本", strValue: `第 ${optPlan.revision} 版` },
        { strLabel: "新版本", strValue: `第 ${optPlan.revision + 1} 版` },
        { strLabel: "修订原因", strValue: strChangeReason.trim() },
      ],
    });
    if (!bOk || !kPlanIdPattern.test(optPlan.plan_id)) return;
    const jsPlan = await writePlan<PlanView>(`plans/${optPlan.plan_id}/revisions`, {
      expected_revision: optTarget.revision,
      change_reason: strChangeReason.trim(),
      feedback_refs: selectedRefs(),
      groups: check.groups,
    }, { reloadLists: true });
    // 失败只提示错误，不改草稿；修订模式下原确认版预览仍在。
    if (jsPlan !== null) {
      setOptTarget({ plan_id: jsPlan.plan_id, revision: jsPlan.revision });
      setOptPlan(jsPlan);
      setOptSaved(jsPlan);
      setBRevising(false);
      setArrDraft(draftFromPlan(jsPlan.groups));
      setStrChangeReason("");
      setStrPlanNote("新草稿版本已保存；原确认版在重新确认前仍生效。核对名单后再确认。");
    }
  }

  async function confirmPlan() {
    if (optPlan === null || optTarget === null) return;
    if (optPlan.status !== "draft") {
      setPlanError({ message: "只有草稿可以确认。", hint: "", items: [] });
      return;
    }
    if (strConfirmReason.trim() === "") {
      setPlanError({ message: "请填写确认说明。", hint: "", items: [] });
      return;
    }
    const nSelected = (optPlan.groups ?? []).reduce((n, g) => n + (g.selected_count ?? g.selected?.length ?? 0), 0);
    const bOk = await requestConfirm({
      strTitle: "确认并冻结这份计划？",
      strMessage: (
        <p>
          服务端会按当前数据状态重新核对证据与工作占用，冲突时整份拒绝且不写入。
          确认后本版内容不可修改；计划生效不等于采集已经派发、数据已经合格或训练已经执行。
        </p>
      ),
      strConfirmLabel: "确认计划",
      strCancelLabel: "返回核对",
      bDanger: true,
      arrDetails: [
        { strLabel: "计划", strValue: shortId(optPlan.plan_id) },
        { strLabel: "版本", strValue: `第 ${optTarget.revision} 版` },
        { strLabel: "分组", strValue: `${optPlan.groups?.length ?? 0} 组` },
        { strLabel: "已选工作项", strValue: `${nSelected} 集` },
        { strLabel: "确认说明", strValue: strConfirmReason.trim() },
      ],
    });
    if (!bOk || !kPlanIdPattern.test(optPlan.plan_id)) return;
    const jsPlan = await writePlan<PlanView>(`plans/${optPlan.plan_id}/confirm`, {
      expected_revision: optTarget.revision,
      reason: strConfirmReason.trim(),
    }, { reloadLists: true });
    if (jsPlan !== null) {
      setOptPlan(jsPlan);
      setOptSaved(jsPlan);
      setStrConfirmReason("");
      setStrPlanNote("计划已确认并冻结。交接请另行登记，不自动派发。");
    }
  }

  async function cancelPlan() {
    if (optPlan === null || optTarget === null) return;
    if (optPlan.status === "cancelled") return;
    if (strCancelReason.trim() === "") {
      setPlanError({ message: "请填写取消原因。", hint: "", items: [] });
      return;
    }
    const bOk = await requestConfirm({
      strTitle: "取消这份计划？",
      strMessage: <p>取消只会追加一条事件；已经确认并占用的工作项不会自动重新分配。固定提案复采计划须先安全处置采集任务、执行单和结项反馈。取消后本页不再写入该计划。</p>,
      strConfirmLabel: "取消计划",
      strCancelLabel: "返回",
      bDanger: true,
      arrDetails: [
        { strLabel: "计划", strValue: shortId(optPlan.plan_id) },
        { strLabel: "版本", strValue: `第 ${optTarget.revision} 版` },
        { strLabel: "取消原因", strValue: strCancelReason.trim() },
      ],
    });
    if (!bOk || !kPlanIdPattern.test(optPlan.plan_id)) return;
    const jsPlan = await writePlan<PlanView>(`plans/${optPlan.plan_id}/cancel`, {
      expected_revision: optTarget.revision,
      reason: strCancelReason.trim(),
    }, { reloadLists: true });
    if (jsPlan !== null) {
      setOptPlan(jsPlan);
      setOptSaved(jsPlan);
      setBRevising(false);
      setStrCancelReason("");
      setStrPlanNote("计划已取消。已占用的工作项不会自动重新分配。");
    }
  }

  async function appendRecord() {
    if (optPlan === null || optTarget === null) return;
    const bManual = kManualHandoverKinds.includes(strRecordKind);
    if (strRecordReason.trim() === "") {
      setPlanError({ message: "请填写记录说明。", hint: "", items: [] });
      return;
    }
    // 绑定版本与摘要必须来自该确认版本自身；草稿或历史版本上不猜。
    const target = resolveConfirmedTarget(optPlan, optSaved);
    if (target === null) {
      setPlanError({
        message: "需要先打开该计划的确认版本才能登记交接或结果。",
        hint: "当前查看的不是确认版本，无法确定其冻结名单摘要；请在「计划版本」里点「确认版」后再记录。",
        items: [],
      });
      return;
    }
    if (target.selection_digest === "" && bManual) {
      setPlanError({ message: "该确认版本的冻结名单摘要不可读，暂不能登记人工交接。", hint: "请重新打开确认版后再试。", items: [] });
      return;
    }
    let artifact: FixedArtifact | undefined;
    if (!bManual) {
      // 标注/复采/质量/训练/验证/问题等结果必须带可核验的固定文件。
      if (strRecordRaw.trim() === "") {
        setPlanError({ message: "该记录类型需要粘贴固定文件引用。", hint: "", items: [] });
        return;
      }
      const parsed = parseArtifact(strRecordRaw);
      if (parsed.value === undefined) {
        setPlanError({ message: `固定引用无效：${parsed.error}`, hint: "", items: [] });
        return;
      }
      artifact = parsed.value;
    } else if (strHandoverRecipient.trim() === "") {
      setPlanError({ message: "请填写交接接收方。", hint: "", items: [] });
      return;
    }
    const strRecipient = strHandoverRecipient.trim();
    const bOk = await requestConfirm({
      strTitle: bManual ? "登记人工交接？" : "追加记录？",
      strMessage: (
        <p>
          记录绑定第 {target.revision} 版已确认计划，另行追加，不改写固定计划；执行方自述的合格数不会被平台
          直接计作合格示范。本操作不创建采集任务、不派发工作。
        </p>
      ),
      strConfirmLabel: "追加记录",
      strCancelLabel: "返回",
      arrDetails: [
        { strLabel: "计划", strValue: shortId(optPlan.plan_id) },
        { strLabel: "绑定版本", strValue: `第 ${target.revision} 版（已确认）` },
        { strLabel: "记录类型", strValue: kRecordKind.find((k) => k.value === strRecordKind)?.label ?? strRecordKind },
        ...(bManual
          ? [
            { strLabel: "工作类型", strValue: kWorkType.find((w) => w.value === strHandoverWorkType)?.label ?? strHandoverWorkType },
            { strLabel: "接收方", strValue: strRecipient },
            { strLabel: "名单摘要", strValue: target.selection_digest },
          ]
          : [{ strLabel: "固定文件", strValue: artifact?.path ?? "" }]),
        { strLabel: "记录说明", strValue: strRecordReason.trim() },
      ],
    });
    if (!bOk || !kPlanIdPattern.test(optPlan.plan_id)) return;
    const jsBody: Record<string, unknown> = {
      expected_revision: target.revision,
      kind: strRecordKind,
      reason: strRecordReason.trim(),
    };
    if (bManual) {
      jsBody.handover = {
        work_type: strHandoverWorkType,
        recipient: strRecipient,
        // 只引用绑定确认版自己的冻结摘要，绝不用当前草稿的摘要。
        manifest_sha256: target.selection_digest,
      };
    } else {
      jsBody.artifact = artifact;
    }
    const jsResult = await writePlan<PlanRecord>(`plans/${optPlan.plan_id}/records`, jsBody,
      { syncPlan: true, reloadLists: true, revision: target.revision });
    if (jsResult !== null) {
      setStrRecordReason("");
      setStrRecordRaw("");
      setStrHandoverRecipient("");
      setOptRecheckSeq(null);
      setStrRecheckReason("");
      // 复采记录按服务端 credit 说本次核验结果；其它记录不加计数结论。
      const nCredited = Array.isArray(jsResult.credit?.credited) ? jsResult.credit!.credited!.length : 0;
      const nUnverified = Array.isArray(jsResult.credit?.unverified) ? jsResult.credit!.unverified!.length : 0;
      const strCredit = jsResult.credit === undefined || jsResult.credit === null
        ? ""
        : nCredited > 0
          ? `本次核验计入 ${nCredited} 集${nUnverified > 0 ? `，另有 ${nUnverified} 集未通过核验` : ""}。`
          : `本次核验未计入目标${nUnverified > 0 ? `（${nUnverified} 集未通过核验）` : ""}。`;
      setStrPlanNote(`记录已追加（第 ${jsResult.seq ?? "?"} 条），绑定第 ${target.revision} 版。${strCredit}`);
    }
  }

  /**
   * 对记录列表里一条已入账的复采交付发起只追加的复核。
   *
   * - 绑定查看中的确认版本自身（`plan.revision === confirmed_revision` 时才是同一精确版本），
   *   正文固定 `{kind, expected_revision, record_seq, reason}`，与追加记录同走 `POST …/records`。
   * - 复核不改写原交付、不推进计划版本、也不让计数增加；结果如何只由服务端回读。
   * - 只读会话没有入口，这里再以 `writePlan` 的写权限门槛拦一次。
   */
  async function recheckRecord(r: PlanRecord & { seq: number }) {
    if (optPlan === null || optTarget === null || !bCanWrite) return;
    const target = resolveConfirmedTarget(optPlan, optSaved);
    if (target === null) {
      setPlanError({
        message: "需要先打开该计划的确认版本才能复核复采交付。",
        hint: "复核只能绑定精确的已确认版本；请在「计划版本」里点「确认版」后再试。",
        items: [],
      });
      return;
    }
    const strReason = strRecheckReason.trim();
    if (strReason === "") {
      setPlanError({ message: "请填写复核原因。", hint: "", items: [] });
      return;
    }
    // 复核只绑定查看中的确认版本；记录序号由列表原样带入，页面不改写原记录。
    const nRecordSeq = r.seq;
    const bOk = await requestConfirm({
      strTitle: "复核这条复采交付？",
      strMessage: (
        <p>
          复核从原交付的固定文件重新核对每集当前是否仍有效，只追加一条「复采复核」记录；
          原交付记录与计划第 {target.revision} 版都不会被改写，历史入账数也不会改变。
        </p>
      ),
      strConfirmLabel: "提交复核",
      strCancelLabel: "返回",
      arrDetails: [
        { strLabel: "计划", strValue: shortId(optPlan.plan_id) },
        { strLabel: "绑定版本", strValue: `第 ${target.revision} 版（已确认）` },
        { strLabel: "原交付记录", strValue: `第 ${nRecordSeq} 条` },
        ...(text(r.reason) !== "" ? [{ strLabel: "原记录说明", strValue: text(r.reason) }] : []),
        { strLabel: "复核原因", strValue: strReason },
      ],
    });
    if (!bOk || !kPlanIdPattern.test(optPlan.plan_id)) return;
    const jsResult = await writePlan<PlanRecord>(`plans/${optPlan.plan_id}/records`, {
      kind: "recollection_recheck",
      expected_revision: target.revision,
      record_seq: nRecordSeq,
      reason: strReason,
    }, { syncPlan: true, reloadLists: true, revision: target.revision });
    if (jsResult !== null) {
      setOptRecheckSeq(null);
      setStrRecheckReason("");
      const arrChecks = Array.isArray(jsResult.checks) ? jsResult.checks : [];
      const nValid = arrChecks.filter((c) => text(c.status) === "valid").length;
      const nInvalid = arrChecks.filter((c) => text(c.status) === "invalid").length;
      const nUnknown = arrChecks.length - nValid - nInvalid;
      setStrPlanNote(
        `已追加复采复核（第 ${jsResult.record_seq ?? jsResult.seq ?? "?"} 条），复核第 ${nRecordSeq} 条交付：` +
        `当前有效 ${nValid} 集、当前失效 ${nInvalid} 集、当前未知 ${nUnknown} 集。原交付记录未改写。`,
      );
    }
  }

  async function exportPlan() {
    if (optPlan === null) return;
    if (optPlan.confirmed_revision < 1 || optPlan.confirmed_revision !== optPlan.revision) {
      setPlanError({ message: "只能导出已确认的版本。", hint: "", items: [] });
      return;
    }
    setPlanError(null);
    setStrPlanNote(null);
    try {
      const jsExport = await api.activeLearningExport<PlanExport>(optPlan.plan_id, optPlan.confirmed_revision);
      if (apiRef.current !== api) return;
      const blob = new Blob([JSON.stringify(jsExport, null, 2)], { type: "application/json" });
      const strUrl = URL.createObjectURL(blob);
      const elAnchor = document.createElement("a");
      elAnchor.href = strUrl;
      elAnchor.download = `active-learning-${optPlan.plan_id.slice(0, 8)}-r${optPlan.confirmed_revision}.json`;
      elAnchor.click();
      window.setTimeout(() => URL.revokeObjectURL(strUrl), 1000);
      setStrPlanNote("已导出确认版本的 JSON。交接仍需线下进行。");
    } catch (err) {
      if (apiRef.current === api) setPlanError(describeFailure(err));
    }
  }

  // ---- 复采提案承接（面板组装正文，这里走既有写通道并回填计划视图） ----

  /**
   * 提交一份承接复采建议的计划草稿。
   *
   * 正文由 `RecollectionPreviewPanel` 组装（`proposal_ref.preview` 原样回传预览请求），
   * 写入、意图级幂等键与单一在途仍由 `writePlan` 负责；成功后与「生成计划草稿」同样回填视图。
   */
  async function createProposalPlan(jsBody: Record<string, unknown>): Promise<PlanView | null> {
    const jsPlan = await writePlan<PlanView>("plans", jsBody, { reloadLists: true });
    if (jsPlan === null) return null;
    setOptTarget({ plan_id: jsPlan.plan_id, revision: jsPlan.revision });
    setOptPlan(jsPlan);
    setOptSaved(jsPlan);
    setBRevising(false);
    setArrDraft(draftFromPlan(jsPlan.groups));
    setStrInventoryChoice(text(jsPlan.inventory_id));
    setSetRefs(new Set((jsPlan.feedback_refs ?? []).map((r) => `${r.feedback_id}|${r.revision}`)));
    setStrChangeReason("");
    setStrConfirmReason("");
    setStrCancelReason("");
    return jsPlan;
  }

  // ---- 渲染 ----

  if (bCapLoading && optCap === null && strCapError === null) {
    return (
      <div className={styles.page}>
        <header className={styles.head}><div><h1>主动学习</h1><p className={styles.lede}>正在检查能力…</p></div></header>
        <p className={styles.note}>正在读取能力与项目权限。</p>
      </div>
    );
  }

  const jsTargetFeedback = arrFeedback.filter((f) => setRefs.has(`${f.feedback_id}|${f.revision}`));
  // 本地草稿 vs 已保存版本：与查看版本不同即视为未保存编辑，确认按钮据此禁用。
  const arrLocalDiff = optSaved !== null && optPlan !== null && optPlan.status === "draft" && !bRevising
    ? draftDiff(
      arrDraft,
      draftFromPlan(optSaved.groups),
      setRefs,
      new Set(savedRefsOf(optSaved).map((r) => `${r.feedback_id}|${r.revision}`)),
      strInventoryChoice,
      text(optSaved.inventory_id),
    )
    : [];
  const optOpenPlan = optPlan;

  return (
    <div className={styles.page}>
      <header className={styles.head}>
        <div>
          <h1>主动学习</h1>
          <p className={styles.lede}>核对固定证据，由人确认投入，冻结并交接。</p>
        </div>
        <button type="button" disabled={bListsLoading} onClick={() => setNListEpoch((n) => n + 1)}>
          {bListsLoading ? "刷新中…" : "刷新列表"}
        </button>
      </header>

      {strCapError !== null && (
        <div className={styles.errorBox} role="alert">
          <p className={styles.errorText}>能力读取失败：{strCapError}</p>
          <p className={styles.errorHint}>没有能力响应时本页不提供任何写入入口。</p>
          <button type="button" onClick={() => void loadCapability()}>重试</button>
        </div>
      )}

      {!bCapEnabled && strCapError === null && (
        <section className={`card ${styles.gate}`} aria-labelledby="al-gate">
          <h2 id="al-gate">主动学习工作流尚未开启</h2>
          <p className={styles.muted}>
            当前后端或集群尚未报告能力开启。为避免在半可用状态下冻结计划，本页不展示可执行按钮。
          </p>
          <p className={styles.muted}>需要读取已有记录时，请联系项目管理员确认完整工作流与集群版本。</p>
          {optCap?.inspection_policy && <p className={styles.muted}>检查策略：{optCap.inspection_policy}</p>}
        </section>
      )}

      {bCapEnabled && !bCanWrite && (
        <section className={`card ${styles.gate}`} aria-labelledby="al-readonly">
          <h2 id="al-readonly">只读权限</h2>
          <p className={styles.muted}>
            当前项目没有「管理」写权限，或登录状态不可写。你可以查看已确认计划、事件与导出，
            但不能登记报告/库存、生成或确认计划、追加交接与结果。
          </p>
        </section>
      )}

      {bCapEnabled && (
        <>
          {bCanWrite && (
            <section className="card" aria-labelledby="al-register">
              <div className={styles.sectionHead}>
                <h2 id="al-register">登记固定证据</h2>
                <p className={styles.muted}>粘贴平台已发布的固定文件引用；文件内容由服务端按字节核对。</p>
              </div>
              <div className={styles.tabs} role="tablist" aria-label="登记类型">
                {(["feedback", "inventory"] as const).map((strKey) => (
                  <button
                    key={strKey}
                    type="button"
                    role="tab"
                    id={`${idPrefix}-regtab-${strKey}`}
                    aria-selected={strRegTab === strKey}
                    aria-controls={`${idPrefix}-regpanel`}
                    className={strRegTab === strKey ? `${styles.tab} ${styles.tabActive}` : styles.tab}
                    onClick={() => { setStrRegTab(strKey); setRegError(null); setStrRegNote(null); }}
                  >
                    {strKey === "feedback" ? "验证报告" : "固定库存"}
                  </button>
                ))}
              </div>
              <div id={`${idPrefix}-regpanel`} role="tabpanel" aria-labelledby={`${idPrefix}-regtab-${strRegTab}`}>
                {strRegTab === "feedback" ? (
                  <>
                    <p className={styles.muted}>
                      登记来源、用途与模型身份；独立测试可保存供审计，但不可用于规划。报告之间不聚合出统一得分。
                    </p>
                    <ArtifactInput id={`${idPrefix}-fb-raw`} label="报告文件固定引用（JSON）"
                      value={strFeedbackRaw} onChange={setStrFeedbackRaw} />
                    <ReasonField id={`${idPrefix}-fb-reason`} label="核对理由" required
                      value={strFeedbackReason} onChange={setStrFeedbackReason}
                      hint="写明核对的文件与口径，例如「逐项核对逐场景指标与映射」。" />
                  </>
                ) : (
                  <>
                    <p className={styles.muted}>
                      库存须声明本次覆盖范围、参考模型、候选名单与逐项来源。库存不是全项目数据全集，缺证据会保留缺口。
                    </p>
                    <ArtifactInput id={`${idPrefix}-inv-raw`} label="库存文件固定引用（JSON）"
                      value={strInventoryRaw} onChange={setStrInventoryRaw} />
                    <ReasonField id={`${idPrefix}-inv-reason`} label="核对理由" required
                      value={strInventoryReason} onChange={setStrInventoryReason}
                      hint="写明观察时点、覆盖批次与使用/隔离依据。" />
                  </>
                )}
                <ErrorBlock strError={regError} />
                {strRegNote !== null && <Note>{strRegNote}</Note>}
                <div className={styles.actions}>
                  <button type="button" className="primary" disabled={bRegBusy || bPlanBusy}
                    onClick={() => void submitRegistration(strRegTab)}>
                    {bRegBusy ? "登记中…" : strRegTab === "feedback" ? "登记报告" : "登记库存"}
                  </button>
                </div>
              </div>
            </section>
          )}

          {strListError !== null && (
            <div className={styles.errorBox} role="alert">
              <p className={styles.errorText}>列表读取失败：{strListError}</p>
              <button type="button" onClick={() => setNListEpoch((n) => n + 1)}>重试</button>
            </div>
          )}

          <div className={styles.workflowGrid}>
            <section className="card" aria-labelledby="al-evidence">
              <h2 id="al-evidence">证据与选择</h2>
              <p className={styles.muted}>先选一份库存与报告，再勾选要判断的任务×场景。</p>

              <div className={styles.field}>
                <label htmlFor={`${idPrefix}-inv-choice`}>计划使用的库存</label>
                <select id={`${idPrefix}-inv-choice`} value={strInventoryChoice}
                  onChange={(e) => setStrInventoryChoice(e.target.value)}
                  aria-describedby={`${idPrefix}-inv-choice-hint`}
                  disabled={arrInventory.length === 0}>
                  <option value="">{arrInventory.length === 0 ? "还没有可用的库存" : "请选择库存"}</option>
                  {arrInventory.map((inv) => (
                    <option key={inv.inventory_id} value={inv.inventory_id}>
                      {shortId(inv.inventory_id)} · 观测 {formatTime(inv.observed_at)}
                    </option>
                  ))}
                </select>
                <div className={styles.fieldMeta} id={`${idPrefix}-inv-choice-hint`}>
                  {optOpenPlan === null && strInventoryChoice === "" && arrInventory.length > 0
                    ? <span>先选库存，才能把报告分组加入草稿。</span>
                    : <span>生成草稿时固定这一份库存；之后不会跟随最新数据。</span>}
                </div>
                {strInventoryChoice !== "" && (
                  <div className={styles.fieldMeta}>
                    {(() => {
                      const opt = arrInventory.find((i) => i.inventory_id === strInventoryChoice);
                      if (!opt) return null;
                      const scope = obj(opt.scope);
                      return (
                        <span>
                          参考模型：{Object.keys(obj(opt.reference_model_ref)).join("/") || "未知"} · 水位：{Object.keys(obj(opt.watermark)).join("/") || "未知"}
                          {Object.keys(scope).length > 0 ? ` · 范围：${Object.keys(scope).join("/")}` : ""}
                        </span>
                      );
                    })()}
                  </div>
                )}
              </div>

              <div className={styles.sectionHead}>
                <h3 className={styles.subHead}>已登记报告</h3>
                {arrFeedback.some((fb) => isAuditOnly(fb)) && (
                  <label className={styles.checkRow}>
                    <input type="checkbox" checked={bShowAuditOnly}
                      onChange={(e) => setBShowAuditOnly(e.target.checked)} />
                    显示不可规划/独立测试（仅供查看）
                  </label>
                )}
              </div>
              {arrFeedback.length === 0 ? (
                <p className={styles.muted}>{bListsLoading ? "读取中…" : "还没有登记报告。"}</p>
              ) : (
                <ul className={styles.evidenceList}>
                  {arrFeedback.filter((fb) => bShowAuditOnly || !isAuditOnly(fb)).map((fb) => {
                    const strKey = `${fb.feedback_id}|${fb.revision}`;
                    const bAudit = isAuditOnly(fb);
                    const bChecked = setRefs.has(strKey);
                    const bExpanded = setExpanded.has(strKey);
                    const arrGaps = gapLabels((fb as unknown as { gaps?: unknown }).gaps, "gaps");
                    const arrFallbackGaps = arrGaps.length > 0 ? arrGaps : (fb.gap_count > 0 ? [`缺口 ${fb.gap_count} 项（详见原始报告视图）`] : []);
                    return (
                      <li key={strKey} className={styles.evidenceItem}>
                        <div className={styles.evidenceRow}>
                          <label className={styles.checkRow}>
                            <input type="checkbox" checked={bChecked} disabled={!bCanWrite || bAudit}
                              aria-label={bAudit ? `报告 ${shortId(fb.feedback_id)} 第 ${fb.revision} 版仅供查看，不能加入计划` : undefined}
                              onChange={(e) => {
                                const next = new Set(setRefs);
                                if (e.target.checked) next.add(strKey);
                                else next.delete(strKey);
                                setSetRefs(next);
                              }} />
                            <span className={styles.mono}>{shortId(fb.feedback_id)}</span>
                            <span className={styles.muted}>第 {fb.revision} 版</span>
                          </label>
                          <div className={styles.badges}>
                            <Badge tone={fb.plannable ? "green" : "red"}>{fb.plannable ? "可规划" : "不可规划"}</Badge>
                            <Badge tone="blue">{kFrame[fb.source_kind] ?? fb.source_kind}</Badge>
                            <Badge tone={fb.dataset_role === "independent_test" ? "orange" : "gray"}>
                              {kRole[fb.dataset_role] ?? fb.dataset_role}
                            </Badge>
                          </div>
                        </div>
                        <div className={styles.evidenceMeta}>
                          <span>分组 {fb.group_count}</span>
                          <span>缺口 {fb.gap_count}</span>
                          <span>{formatTime(fb.registered_at)}</span>
                          {fb.review?.at && <span>核对于 {formatTime(fb.review.at)}{fb.review.by ? ` · ${fb.review.by}` : ""}</span>}
                        </div>
                        {fb.review?.reason && <p className={styles.reviewReason}>核对理由：{fb.review.reason}</p>}
                        {bAudit && (
                          <p className={styles.warnLine}>
                            仅供查看：独立测试/不可规划报告不会进入计划；取消右上筛选即可默认隐藏，展开仍可读原始指标与缺口。
                          </p>
                        )}
                        {!fb.plannable && !bAudit && (
                          <p className={styles.warnLine}>
                            不可规划：口径缺失或证据不完整；仅作展示，不能支持「薄弱」或「退化」。
                          </p>
                        )}
                        {(arrFallbackGaps.length > 0 || (fb.assessments?.length ?? 0) > 0) && (
                          <details className={styles.details}>
                            <summary>缺口与已有判断</summary>
                            {arrFallbackGaps.length > 0 && (
                              <>
                                <p className={styles.detailLabel}>证据缺口</p>
                                <ul className={styles.gapList}>{arrFallbackGaps.map((s, i) => <li key={i}>{s}</li>)}</ul>
                              </>
                            )}
                            {(fb.assessments?.length ?? 0) > 0 && (
                              <>
                                <p className={styles.detailLabel}>登记时的人工判断</p>
                                <ul className={styles.gapList}>
                                  {fb.assessments!.map((a) => (
                                    <li key={`${a.task_id}|${a.scene_id}`}>{a.task_id} / {a.scene_id} · {a.kind} · {a.reason}</li>
                                  ))}
                                </ul>
                              </>
                            )}
                          </details>
                        )}
                        {fb.group_count > 0 && (
                          <button type="button" className={styles.linkButton}
                            aria-expanded={bExpanded}
                            onClick={() => {
                              const next = new Set(setExpanded);
                              if (next.has(strKey)) next.delete(strKey);
                              else next.add(strKey);
                              setSetExpanded(next);
                            }}>
                            {bExpanded ? "收起任务×场景" : "展开任务×场景"}
                          </button>
                        )}
                        {bExpanded && (
                          <FeedbackGroups fb={fb} onAdd={addGroupFromFeedback}
                            bCanWrite={bCanWrite} inDraft={arrDraft}
                            bNeedsInventory={optOpenPlan === null && strInventoryChoice === ""} />
                        )}
                      </li>
                    );
                  })}
                </ul>
              )}
            </section>

            <section className="card" aria-labelledby="al-draft">
              <div className={styles.sectionHead}>
                <h2 id="al-draft">
                  {optOpenPlan === null ? "新计划草稿" : `计划 · 第 ${optOpenPlan.revision} 版`}
                </h2>
                <span className={styles.badges}>
                  {bRevising && <Badge tone="orange">修订中</Badge>}
                  {optOpenPlan !== null && (
                    <Badge tone={optOpenPlan.status === "draft" ? "blue" : optOpenPlan.status === "confirmed" ? "green" : "gray"}>
                      {kStatusText[optOpenPlan.status] ?? optOpenPlan.status}
                    </Badge>
                  )}
                </span>
              </div>

              {optOpenPlan !== null && (
                <div className={styles.planMeta}>
                  <div><span className={styles.metaLabel}>计划</span><CopyableId value={optOpenPlan.plan_id} head={10} /></div>
                  <div><span className={styles.metaLabel}>当前版本</span><span>第 {optOpenPlan.revision} 版</span></div>
                  <div><span className={styles.metaLabel}>确认版本</span>
                    <span>{optOpenPlan.confirmed_revision > 0 ? `第 ${optOpenPlan.confirmed_revision} 版` : "未确认"}</span>
                  </div>
                  <div><span className={styles.metaLabel}>名单摘要</span><span className={styles.mono}>{shortId(text(optOpenPlan.selection_digest))}</span></div>
                </div>
              )}
              {bRevising && optSaved !== null && (
                <p className={styles.muted}>
                  正在基于第 {optSaved.confirmed_revision} 版编辑；保存前原确认版继续生效，可继续登记交接与结果。
                </p>
              )}

              <ProposalBindingPanel plan={optOpenPlan ?? optSaved} />

              <ErrorBlock strError={planError} />
              {arrConflicts.length > 0 && (
                <ul className={styles.conflictList} role="alert">
                  {arrConflicts.map((c, i) => (
                    <li key={`${i}-${c.group}`}><strong>{c.group}</strong>：{c.reasons.join("；")}</li>
                  ))}
                </ul>
              )}
              {strPlanNote !== null && <Note>{strPlanNote}</Note>}

              {/* 只读选择预览：草稿在确认前也能看到已保存版本的实际名单、服务端差额与排除原因。 */}
              {optSaved !== null && (
                <div className={styles.previewBlock}>
                  <h3 className={styles.subHead}>
                    已保存版本（第 {optSaved.revision} 版）的名单预览
                    {optSaved.status === "confirmed" && <span className={styles.muted}> · 已确认</span>}
                  </h3>
                  <FrozenPlan
                    plan={optSaved}
                    bShowEvents={optSaved.status !== "draft"}
                    arrProgress={optSaved.status === "draft" ? undefined : optSaved.recollection_progress}
                    bShowRecheck={bCanWrite && optOpenPlan !== null && resolveConfirmedTarget(optOpenPlan, optSaved) !== null}
                    optRecheckSeq={optRecheckSeq}
                    setOptRecheckSeq={setOptRecheckSeq}
                    strRecheckReason={strRecheckReason}
                    setRecheckReason={setStrRecheckReason}
                    bRecheckBusy={bPlanBusy}
                    onRecheck={(r) => { if (optOpenPlan !== null) void recheckRecord(r); }}
                  />
                  {optSaved.status === "draft" && (
                    <p className={styles.muted}>
                      预览来自已保存的第 {optSaved.revision} 版；本地额度、分组或报告的改动必须先「保存为新版本」才会重新生成名单。
                    </p>
                  )}
                </div>
              )}

              {(optOpenPlan === null || optOpenPlan.status === "draft" || bRevising) && (
                <>
                  {bRevising && optSaved !== null && <h3 className={styles.subHead}>新版本内容</h3>}
                  <DraftEditor
                    idPrefix={idPrefix}
                    arrDraft={arrDraft}
                    setArrDraft={setArrDraft}
                    updateGroup={updateGroup}
                    removeGroup={(index) => setArrDraft(arrDraft.filter((_, i) => i !== index))}
                    bCanWrite={bCanWrite}
                    bBusy={bPlanBusy}
                    arrPlannable={arrFeedback.filter((fb) => !isAuditOnly(fb))}
                    setOwnRefs={setRefs}
                  />
                </>
              )}

              {optOpenPlan === null && (
                <div className={styles.actions}>
                  <button type="button" className="primary"
                    disabled={!bCanWrite || bPlanBusy || arrDraft.length === 0}
                    onClick={() => void createPlan()}>
                    {bPlanBusy ? "提交中…" : "生成计划草稿"}
                  </button>
                  {arrDraft.length === 0 && <span className={styles.muted}>先在左侧展开报告并勾选任务×场景。</span>}
                </div>
              )}

              {/* 草稿确认/修订/取消：本地与保存版本不一致时禁用确认，确认只冻结已保存版本。 */}
              {optOpenPlan !== null && optOpenPlan.status === "draft" && !bRevising && (
                <div className={styles.draftActions}>
                  <h3 className={styles.subHead}>确认或修订</h3>
                  <p className={styles.muted}>
                    确认冻结的是当前查看的第 {optOpenPlan.revision} 版。对额度、分组或报告的改动先保存为新版本。
                  </p>
                  {arrLocalDiff.length > 0 ? (
                    <div className={styles.diffBox} role="status">
                      <p className={styles.detailLabel}>以下本地改动尚未保存（{arrLocalDiff.length} 项）：</p>
                      <ul className={styles.gapList}>{arrLocalDiff.slice(0, 8).map((d, i) => <li key={i}>{d}</li>)}</ul>
                      <p className={styles.muted}>保存为新版本后才能确认；当前预览仍是已保存版本。</p>
                    </div>
                  ) : (
                    <p className={styles.okLine}>本地内容与已保存版本一致，可确认。</p>
                  )}
                  <div className={styles.field}>
                    <label htmlFor={`${idPrefix}-plan-change`}>修订原因<span className={styles.req} aria-hidden="true"> *</span></label>
                    <input id={`${idPrefix}-plan-change`} value={strChangeReason}
                      onChange={(e) => setStrChangeReason(e.target.value)}
                      placeholder="说明改动了哪些额度或顺序" />
                  </div>
                  <div className={styles.field}>
                    <label htmlFor={`${idPrefix}-plan-confirm`}>确认说明<span className={styles.req} aria-hidden="true"> *</span></label>
                    <input id={`${idPrefix}-plan-confirm`} value={strConfirmReason}
                      onChange={(e) => setStrConfirmReason(e.target.value)}
                      placeholder="说明已核对的名单、缺口与证据" />
                  </div>
                  <div className={styles.field}>
                    <label htmlFor={`${idPrefix}-plan-cancel`}>取消原因</label>
                    <input id={`${idPrefix}-plan-cancel`} value={strCancelReason}
                      onChange={(e) => setStrCancelReason(e.target.value)} />
                  </div>
                  <div className={styles.actions}>
                    <button type="button" className="primary"
                      disabled={!bCanWrite || bPlanBusy || strConfirmReason.trim() === "" || arrLocalDiff.length > 0}
                      aria-describedby={arrLocalDiff.length > 0 ? `${idPrefix}-confirm-blocked` : undefined}
                      onClick={() => void confirmPlan()}>
                      {bPlanBusy ? "提交中…" : "确认并冻结"}
                    </button>
                    <button type="button" disabled={!bCanWrite || bPlanBusy || strChangeReason.trim() === ""}
                      onClick={() => void revisePlan()}>保存为新版本</button>
                    <button type="button" className="danger"
                      disabled={!bCanWrite || bPlanBusy || strCancelReason.trim() === ""}
                      onClick={() => void cancelPlan()}>取消计划</button>
                    <button type="button" disabled={bPlanBusy} onClick={startNewDraft}>新建草稿</button>
                  </div>
                  {arrLocalDiff.length > 0 && (
                    <p className={styles.muted} id={`${idPrefix}-confirm-blocked`}>
                      确认已禁用：存在未保存的本地改动。确认只会冻结服务端已保存的名单。
                    </p>
                  )}
                  <p className={styles.muted}>确认会按当前数据与占用重新核对；冲突时整份拒绝，不会静默替换名单。</p>
                </div>
              )}

              {/* 修订模式：保存新版本或放弃；原确认版保持生效。 */}
              {optOpenPlan !== null && bRevising && (
                <div className={styles.draftActions}>
                  <h3 className={styles.subHead}>保存修订</h3>
                  <div className={styles.field}>
                    <label htmlFor={`${idPrefix}-rev-change`}>修订原因<span className={styles.req} aria-hidden="true"> *</span></label>
                    <input id={`${idPrefix}-rev-change`} value={strChangeReason}
                      onChange={(e) => setStrChangeReason(e.target.value)}
                      placeholder="说明改动了哪些额度或顺序" />
                  </div>
                  <div className={styles.actions}>
                    <button type="button" className="primary"
                      disabled={!bCanWrite || bPlanBusy || strChangeReason.trim() === ""}
                      onClick={() => void revisePlan()}>保存为新版本</button>
                    <button type="button" disabled={bPlanBusy} onClick={exitRevision}>放弃修订</button>
                  </div>
                  <p className={styles.muted}>保存后得到新草稿版本，原确认版在重新确认前保持生效；执行方已有工作不会自动撤销。</p>
                </div>
              )}

              {/* 已确认/已取消：导出、修订、取消（均以当前版本 CAS）。 */}
              {optOpenPlan !== null && optOpenPlan.status !== "draft" && !bRevising && (
                <div className={styles.draftActions}>
                  <h3 className={styles.subHead}>冻结计划操作</h3>
                  {optOpenPlan.status === "confirmed" && (
                    <div className={styles.field}>
                      <label htmlFor={`${idPrefix}-frozen-cancel`}>取消原因</label>
                      <input id={`${idPrefix}-frozen-cancel`} value={strCancelReason}
                        onChange={(e) => setStrCancelReason(e.target.value)}
                        placeholder="说明取消原因" />
                    </div>
                  )}
                  <div className={styles.actions}>
                    <button type="button" className="primary"
                      disabled={optOpenPlan.confirmed_revision < 1}
                      onClick={() => void exportPlan()}>导出已确认 JSON</button>
                    {optOpenPlan.status === "confirmed" && (
                      <button type="button" disabled={!bCanWrite || bPlanBusy} onClick={startRevision}>修订为新版本</button>
                    )}
                    {optOpenPlan.status === "confirmed" && (
                      <button type="button" className="danger"
                        disabled={!bCanWrite || bPlanBusy || strCancelReason.trim() === ""}
                        onClick={() => void cancelPlan()}>取消计划</button>
                    )}
                    <button type="button" disabled={bPlanBusy} onClick={startNewDraft}>新建草稿</button>
                  </div>
                  <p className={styles.muted}>
                    导出确认版本正文、判断、名单、事件与结果；修订与取消都另起版本/事件，不改写本版；交接与派发仍需线下进行。
                  </p>
                </div>
              )}

              {optOpenPlan !== null && optOpenPlan.confirmed_revision > 0 && (
                <RecordPanel
                  idPrefix={idPrefix}
                  plan={optOpenPlan}
                  saved={optSaved}
                  bCanWrite={bCanWrite}
                  bBusy={bPlanBusy}
                  strKind={strRecordKind} setKind={setStrRecordKind}
                  strReason={strRecordReason} setReason={setStrRecordReason}
                  strRaw={strRecordRaw} setRaw={setStrRecordRaw}
                  strRecipient={strHandoverRecipient} setRecipient={setStrHandoverRecipient}
                  strWorkType={strHandoverWorkType} setWorkType={setStrHandoverWorkType}
                  onAppend={() => void appendRecord()}
                />
              )}
            </section>
          </div>

          <Suspense fallback={<p className={styles.muted}>正在加载复采建议面板…</p>}>
            <RecollectionPreviewPanel
              api={api}
              arrFeedback={arrFeedback}
              arrInventory={arrInventory}
              bCanPreview={bCanPreview}
              bProposalEnabled={bProposalEnabled}
              bAnnotationProposalEnabled={bAnnotationProposalEnabled}
              bPlanBusy={bPlanBusy}
              onCreatePlan={createProposalPlan}
            />
          </Suspense>

          <section className="card" aria-labelledby="al-plans">
            <div className={styles.sectionHead}>
              <h2 id="al-plans">计划版本</h2>
              <p className={styles.muted}>草稿仅对有写权限的会话可见；已确认计划对读权限可见。</p>
            </div>
            {arrPlans.length === 0 ? (
              <p className={styles.muted}>{bListsLoading ? "读取中…" : "还没有计划。"}</p>
            ) : (
              <div className={styles.planTableWrap}>
                <table className={styles.table}>
                  <thead>
                    <tr>
                      <th scope="col">计划</th>
                      <th scope="col">版本</th>
                      <th scope="col">状态</th>
                      <th scope="col">确认版本</th>
                      <th scope="col">更新时间</th>
                      <th scope="col"><span className="visually-hidden">操作</span></th>
                    </tr>
                  </thead>
                  <tbody>
                    {arrPlans.map((p) => (
                      <tr key={p.plan_id}>
                        <td className={styles.mono}>{shortId(p.plan_id)}</td>
                        <td className="num">{p.revision}</td>
                        <td><Badge tone={p.status === "draft" ? "blue" : p.status === "confirmed" ? "green" : "gray"}>
                          {kStatusText[p.status] ?? p.status}
                        </Badge></td>
                        <td className="num">{p.confirmed_revision > 0 ? p.confirmed_revision : "—"}</td>
                        <td>{formatTime(p.updated_at)}</td>
                        <td className={styles.cellAction}>
                          <button type="button" disabled={bPlanBusy} onClick={() => void openPlan(p.plan_id)}>打开</button>
                          {p.confirmed_revision > 0 && (
                            <button type="button" disabled={bPlanBusy}
                              onClick={() => void openPlan(p.plan_id, p.confirmed_revision)}>确认版</button>
                          )}
                        </td>
                      </tr>
                    ))}
                  </tbody>
                </table>
              </div>
            )}
          </section>

          <p className={styles.footnote}>
            {jsTargetFeedback.length > 0 ? `将引用 ${jsTargetFeedback.length} 份报告。` : ""}
            本页面不运行模型、不部署、不排班、不派发采集；所有写入都由人工点击触发。
          </p>
        </>
      )}
      {elConfirm}
    </div>
  );
}

// ---- 子视图 ----

/**
 * 固定引用输入：粘贴 JSON，`parseArtifact` 在提交时校验五项，这里只展示解析状态。
 */
function ArtifactInput({ id, label, value, onChange }: {
  id: string; label: string; value: string; onChange: (v: string) => void;
}) {
  const parsed = value.trim() === "" ? null : parseArtifact(value);
  return (
    <div className={styles.field}>
      <label htmlFor={id}>{label}</label>
      <textarea id={id} value={value} onChange={(e) => onChange(e.target.value)} rows={4}
        aria-invalid={parsed?.error !== undefined || undefined}
        aria-describedby={`${id}-status`}
        placeholder='{"package_id":"…","version":1,"manifest_digest":"…","path":"…","sha256":"…"}' />
      <div className={styles.fieldMeta} id={`${id}-status`}>
        {value.trim() === "" ? (
          <span>从包详情复制固定引用；只接受这五个字段。</span>
        ) : parsed?.value !== undefined ? (
          <span className={styles.okText}>引用格式有效：{parsed.value.path}</span>
        ) : (
          <span className={styles.overLimit}>{parsed?.error}</span>
        )}
      </div>
    </div>
  );
}

/** 展开后的报告分组：原始计数、原口径指标与来源结论，都只作展示。 */
function FeedbackGroups({ fb, onAdd, bCanWrite, inDraft, bNeedsInventory }: {
  fb: FeedbackItem;
  onAdd: (strTask: string, strScene: string) => void;
  bCanWrite: boolean;
  inDraft: DraftGroupInput[];
  bNeedsInventory: boolean;
}) {
  const groups = ((fb as unknown as { groups?: FeedbackGroup[] }).groups ?? []);
  if (groups.length === 0) {
    const source = fb.assessments ?? [];
    return source.length === 0
      ? <p className={styles.muted}>列表响应未携带分组明细；请以原报告视图为准。</p>
      : null;
  }
  return (
    <ul className={styles.groupList}>
      {groups.map((g, i) => {
        const strTask = text(g.task_id);
        const strScene = text(g.scene_id);
        const bIn = inDraft.some((d) => d.task_id === strTask && d.scene_id === strScene);
        return (
          <li key={`${strTask}|${strScene}|${i}`} className={styles.groupItem}>
            <div className={styles.groupHead}>
              <span><strong>{strTask || "（任务缺失）"}</strong> / {strScene || "（场景缺失）"}</span>
              {bCanWrite && strTask !== "" && strScene !== "" && (
                <button type="button" onClick={() => onAdd(strTask, strScene)} disabled={bIn || bNeedsInventory}
                  title={bNeedsInventory ? "先选择计划使用的库存" : undefined}>
                  {bIn ? "已在草稿" : "加入草稿"}
                </button>
              )}
            </div>
            {g.sample_counts && Object.keys(g.sample_counts).length > 0 && (
              <p className={styles.groupCounts}>样本：{scaleText(g.sample_counts) || "（无计数）"}</p>
            )}
            {Array.isArray(g.raw_metrics) && g.raw_metrics.length > 0 && (
              <dl className={styles.metricList}>
                {g.raw_metrics.map((m, j) => (
                  <div key={`${text(m.name)}-${j}`} className={styles.metricRow}>
                    <dt>{text(m.name) || "指标"}</dt>
                    <dd className="num">
                      {num(m.value) === null ? "空" : String(m.value)}
                      <span className="unit"> {text(m.unit)}</span>
                    </dd>
                  </div>
                ))}
              </dl>
            )}
            {g.source_conclusion ? (
              <p className={styles.sourceConclusion}>验证端结论：{g.source_conclusion}</p>
            ) : (
              <p className={styles.muted}>验证端未给出结论；是否薄弱由负责人判断，页面不按数值自动认定。</p>
            )}
            {g.case_gap_reason && <p className={styles.muted}>案例缺口：{g.case_gap_reason}</p>}
          </li>
        );
      })}
    </ul>
  );
}

/** 草稿编辑器：每个任务×场景独立填写判断、顺序与两类额度。 */
function DraftEditor({ idPrefix, arrDraft, setArrDraft, updateGroup, removeGroup, bCanWrite, bBusy, arrPlannable, setOwnRefs }: {
  idPrefix: string;
  arrDraft: DraftGroupInput[];
  setArrDraft: (next: DraftGroupInput[]) => void;
  updateGroup: (index: number, patch: Partial<DraftGroupInput>) => void;
  removeGroup: (index: number) => void;
  bCanWrite: boolean;
  bBusy: boolean;
  /** 可作为比较依据的已登记可规划报告（服务端再核对口径是否一致）。 */
  arrPlannable: FeedbackItem[];
  /** 本次计划引用的报告键；这些不作为比较依据。 */
  setOwnRefs: ReadonlySet<string>;
}) {
  if (arrDraft.length === 0) {
    return <p className={styles.muted}>还没有分组。展开一份报告，选择任务×场景后自动加入草稿。</p>;
  }
  return (
    <ol className={styles.draftList}>
      {arrDraft.map((g, i) => {
        const strFieldId = `${idPrefix}-g${i}`;
        const bQuotas = quotasApply(g.kind);
        return (
          <li key={`${g.task_id}|${g.scene_id}|${i}`} className={styles.draftGroup}>
            <div className={styles.draftGroupHead}>
              <span><strong>{g.task_id}</strong> / {g.scene_id}</span>
              <button type="button" className={styles.linkButton} disabled={!bCanWrite || bBusy}
                onClick={() => removeGroup(i)}>移出草稿</button>
            </div>
            <div className={styles.draftFields}>
              <div className={styles.field}>
                <label htmlFor={`${strFieldId}-kind`}>判断</label>
                <select id={`${strFieldId}-kind`} value={g.kind} disabled={!bCanWrite || bBusy}
                  onChange={(e) => updateGroup(i, { kind: e.target.value })}>
                  <option value="">请选择</option>
                  {kKind.map((k) => <option key={k.value} value={k.value}>{k.label}</option>)}
                </select>
                {g.kind !== "" && <span className={styles.fieldMeta}>{kKind.find((k) => k.value === g.kind)?.hint}</span>}
              </div>
              {g.kind === "regressed" && (() => {
                // 比较依据：只排除本次计划引用的报告；其余可规划报告都列出，
                // 是否真可比（模型/映射/口径）由服务端判定，页面不预判。
                const strCurrent = g.compare_to === null ? "" : refKey(g.compare_to.feedback_id, g.compare_to.revision);
                const arrOptions = arrPlannable.filter((fb) => !setOwnRefs.has(refKey(fb.feedback_id, fb.revision)));
                // 保存值可能已不在当前可规划集合（例如报告后来不可规划）：保留一项以免静默清空。
                const bSelectedListed = g.compare_to !== null &&
                  arrOptions.some((fb) => refKey(fb.feedback_id, fb.revision) === strCurrent);
                return (
                  <div className={styles.field}>
                    <label htmlFor={`${strFieldId}-cmp`}>
                      比较依据<span className={styles.req} aria-hidden="true"> *</span>
                    </label>
                    <select id={`${strFieldId}-cmp`} value={strCurrent}
                      disabled={!bCanWrite || bBusy}
                      aria-describedby={`${strFieldId}-cmp-hint`}
                      onChange={(e) => {
                        const strValue = e.target.value;
                        if (strValue === "") {
                          updateGroup(i, { compare_to: null });
                          return;
                        }
                        const { feedback_id: strId, revision: nRev } = parseRefKey(strValue);
                        updateGroup(i, { compare_to: { feedback_id: strId, revision: nRev } });
                      }}>
                      <option value="">请选择一份已登记报告</option>
                      {!bSelectedListed && strCurrent !== "" && (
                        <option value={strCurrent}>
                          {`${shortId(parseRefKey(strCurrent).feedback_id)} v${parseRefKey(strCurrent).revision}（当前保存值）`}
                        </option>
                      )}
                      {arrOptions.map((fb) => (
                        <option key={refKey(fb.feedback_id, fb.revision)} value={refKey(fb.feedback_id, fb.revision)}>
                          {`${fb.feedback_id.slice(0, 8)}… v${fb.revision} · ${kFrame[fb.source_kind] ?? fb.source_kind} · ${kRole[fb.dataset_role] ?? fb.dataset_role}`}
                        </option>
                      ))}
                    </select>
                    <span className={styles.fieldMeta} id={`${strFieldId}-cmp-hint`}>
                      退化须与另一份报告比较；平台会核对参考模型、任务/场景映射与口径是否一致，不一致时不判定退化。
                    </span>
                  </div>
                );
              })()}
              <div className={styles.field}>
                <label htmlFor={`${strFieldId}-reason`}>判断理由<span className={styles.req} aria-hidden="true"> *</span></label>
                <input id={`${strFieldId}-reason`} value={g.reason} disabled={!bCanWrite || bBusy}
                  onChange={(e) => updateGroup(i, { reason: e.target.value })}
                  placeholder="引用哪份报告、哪类指标与历史对照" />
              </div>
              <div className={styles.field}>
                <label htmlFor={`${strFieldId}-rank`}>优先序号</label>
                <input id={`${strFieldId}-rank`} type="number" min={1} step={1} value={g.priority_order}
                  disabled={!bCanWrite || bBusy}
                  onChange={(e) => updateGroup(i, { priority_order: e.target.value === "" ? "" : Number(e.target.value) })} />
              </div>
              <div className={styles.field}>
                <label htmlFor={`${strFieldId}-quota`}>标注额度</label>
                <input id={`${strFieldId}-quota`} type="number" min={0} step={1} value={g.annotation_quota}
                  disabled={!bCanWrite || bBusy || !bQuotas}
                  onChange={(e) => updateGroup(i, { annotation_quota: e.target.value === "" ? "" : Number(e.target.value) })} />
              </div>
              <div className={styles.field}>
                <label htmlFor={`${strFieldId}-target`}>复采目标</label>
                <input id={`${strFieldId}-target`} type="number" min={0} step={1} value={g.recollection_target}
                  disabled={!bCanWrite || bBusy || !bQuotas}
                  onChange={(e) => updateGroup(i, { recollection_target: e.target.value === "" ? "" : Number(e.target.value) })} />
              </div>
            </div>
            {!bQuotas && g.kind !== "" && (
              <p className={styles.muted}>该判断只产生补验证/未知建议；两类额度保持 0。</p>
            )}
          </li>
        );
      })}
      <li>
        <button type="button" disabled={!bCanWrite || bBusy}
          onClick={() => {
            const nRank = arrDraft.reduce((nMax, g) => Math.max(nMax, Number(g.priority_order) || 0), 0) + 1;
            setArrDraft([...arrDraft, emptyGroup(nRank)]);
          }}>手动添加分组</button>
        {arrDraft.some((g) => g.task_id === "" || g.scene_id === "") && (
          <div className={styles.manualRow}>
            {arrDraft.map((g, i) => (g.task_id === "" || g.scene_id === "") ? (
              <div key={i} className={styles.field}>
                <label>第 {i + 1} 组任务 / 场景</label>
                <input value={g.task_id} disabled={!bCanWrite} placeholder="task_id"
                  onChange={(e) => updateGroup(i, { task_id: e.target.value })} />
                <input value={g.scene_id} disabled={!bCanWrite} placeholder="scene_id"
                  onChange={(e) => updateGroup(i, { scene_id: e.target.value })} />
              </div>
            ) : null)}
          </div>
        )}
      </li>
    </ol>
  );
}

/**
 * 一组复采进度的只读摘要：历史入账与「当前」口径并列，未知一律写「未知」。
 *
 * 旧后端没有 `historical_*`/`current_*` 字段：此时不显示 0，也不拿 `qualified_count`
 * 或目标值冒充当前有效数。
 */
function RecollectionProgressStrip({ optProgress }: { optProgress: RecollectionProgress | null }) {
  if (optProgress === null) return null;
  const bHasCurrent = optProgress.current_valid_count !== undefined
    || optProgress.current_invalid_count !== undefined
    || optProgress.current_unknown_count !== undefined
    || optProgress.current_remaining_target !== undefined;
  // `remaining_target` 为 null 表示含未确定项；旧后端缺字段同样按未确定显示。
  const bRemainingUnsettled = countOrNull(optProgress.remaining_target) === null
    || (countOrNull(optProgress.current_unknown_count) ?? 0) > 0;
  const nUnknown = countOrNull(optProgress.current_unknown_count);
  return (
    <>
      <div className={styles.metricStrip}>
        <span>历史入账 <span className="num">{countText(optProgress.historical_qualified_count)}</span></span>
        <span>历史差额（当时） <span className="num">{countText(optProgress.historical_remaining_target)}</span></span>
        {bHasCurrent && (
          <>
            <span>当前有效 <span className="num">{countText(optProgress.current_valid_count)}</span></span>
            <span className={nUnknown !== null && nUnknown > 0 ? styles.warnText : undefined}>
              当前未知 <span className="num">{countText(optProgress.current_unknown_count)}</span>
            </span>
            <span>当前失效 <span className="num">{countText(optProgress.current_invalid_count)}</span></span>
            <span className={bRemainingUnsettled ? styles.warnText : undefined}>
              距当前目标 <span className="num">{countText(optProgress.current_remaining_target)}</span>
              {bRemainingUnsettled && <span className={styles.muted}>（含未知项，未确定）</span>}
            </span>
          </>
        )}
      </div>
      {!bHasCurrent && (
        <p className={styles.muted}>
          服务端未返回当前有效/失效/未知口径：只显示历史入账，不据此声称当前仍有效。
        </p>
      )}
      <p className={styles.muted}>
        历史入账是追加复采时的核验事实；当前有效/失效/未知是服务端按最近一次复核与当下范围得出的结论。
        复核只会另追加一条记录，不改写原交付记录与计划版本。
      </p>
    </>
  );
}

/**
 * 记录列表：只读展示；写权限下对已入账的复采交付给出「复核这条交付」。
 *
 * 复核记录与原交付并列显示、各自独立；不会编辑或覆盖任何原记录。
 */
function PlanRecordList({
  plan, bShowRecheck, optRecheckSeq, setOptRecheckSeq,
  strRecheckReason, setRecheckReason, bRecheckBusy, onRecheck,
}: {
  plan: PlanView;
  bShowRecheck?: boolean;
  optRecheckSeq?: number | null;
  setOptRecheckSeq?: (v: number | null) => void;
  strRecheckReason?: string;
  setRecheckReason?: (v: string) => void;
  bRecheckBusy?: boolean;
  onRecheck?: (r: PlanRecord & { seq: number }) => void;
}) {
  if ((plan.records?.length ?? 0) === 0) {
    return <p className={styles.muted}>尚无记录。交接与结果需人工另行登记。</p>;
  }
  return (
    <ul className={styles.gapList}>
      {plan.records!.map((r, i) => {
        // 只按服务端 credit 说事实：入账数来自 credit.credited 长度；
        // 没有复采核验的记录（交接、回执等）不加计数结论。
        const nCredited = Array.isArray(r.credit?.credited) ? r.credit!.credited!.length : 0;
        const nUnverified = Array.isArray(r.credit?.unverified) ? r.credit!.unverified!.length : 0;
        const bHasCredit = r.credit !== undefined && r.credit !== null;
        const bRecheck = text(r.kind) === "recollection_recheck";
        const arrChecks = bRecheck && Array.isArray(r.checks) ? r.checks : [];
        const nValid = arrChecks.filter((c) => text(c.status) === "valid").length;
        const nInvalid = arrChecks.filter((c) => text(c.status) === "invalid").length;
        const nUnknown = bRecheck
          ? Number(r.unknown_count) || Math.max(0, arrChecks.length - nValid - nInvalid)
          : 0;
        const arrRechecks = r.seq !== undefined ? rechecksOf(plan.records, r.seq) : [];
        const bCanRecheck = bShowRecheck === true && isRecheckableRecord(r);
        const bEditing = bCanRecheck && optRecheckSeq === r.seq;
        const strFieldId = `recheck-${r.seq ?? i}`;
        return (
          <li key={r.seq ?? i}>
            #{r.seq ?? i + 1} · {kRecordKind.find((k) => k.value === r.kind)?.label ?? text(r.kind)} · {formatTime(r.appended_at)}
            {r.appended_by && ` · ${r.appended_by}`}
            {r.reason && ` · ${r.reason}`}
            {bHasCredit && nCredited > 0 && <span className={styles.muted}>（本次核验计入 {nCredited} 集）</span>}
            {bHasCredit && nCredited === 0 && <span className={styles.muted}>（本次核验未计入目标）</span>}
            {bHasCredit && nUnverified > 0 && (
              <span className={styles.muted}>（{nUnverified} 集未通过核验，不计入）</span>
            )}
            {bRecheck && (
              <span className={styles.muted}>
                （复核第 {num(r.target_record_seq) ?? "?"} 条交付 · 当前有效 {nValid} · 当前失效 {nInvalid} · 当前未知 {nUnknown}）
              </span>
            )}
            {!bRecheck && arrRechecks.length > 0 && (
              <span className={styles.muted}>（已复核 {arrRechecks.length} 次）</span>
            )}
            {bCanRecheck && !bEditing && (
              <button type="button" className={styles.linkButton}
                onClick={() => { setOptRecheckSeq?.(r.seq); setRecheckReason?.(""); }}>
                复核这条交付
              </button>
            )}
            {bEditing && (
              <div className={styles.recheckBox}>
                <p className={styles.muted}>
                  复核第 {r.seq} 条复采交付：只追加一条复核记录，原交付与计划版本都不改写。
                </p>
                <div className={styles.field}>
                  <label htmlFor={`${strFieldId}-reason`}>
                    复核原因<span className={styles.req} aria-hidden="true"> *</span>
                  </label>
                  <input id={`${strFieldId}-reason`} value={strRecheckReason ?? ""} maxLength={4096}
                    disabled={bRecheckBusy === true}
                    aria-describedby={`${strFieldId}-hint`}
                    onChange={(e) => setRecheckReason?.(e.target.value)}
                    placeholder="例如：审批已撤销，复核这批交付当前是否仍有效" />
                  <div className={styles.fieldMeta} id={`${strFieldId}-hint`}>
                    复核会重新读取原交付的固定文件；原记录保持不变，结果以新记录追加。
                  </div>
                </div>
                <div className={styles.actions}>
                  <button type="button"
                    disabled={bRecheckBusy === true || (strRecheckReason ?? "").trim() === ""}
                    onClick={() => { onRecheck?.(r); }}>
                    {bRecheckBusy === true ? "提交中…" : "提交复核"}
                  </button>
                  <button type="button" disabled={bRecheckBusy === true}
                    onClick={() => { setOptRecheckSeq?.(null); setRecheckReason?.(""); }}>
                    取消
                  </button>
                </div>
              </div>
            )}
          </li>
        );
      })}
    </ul>
  );
}

/**
 * 计划版本的只读预览：各分组额度、服务端名单、缺口与排除原因。
 *
 * 只展示服务端给出的字段：
 * - `annotation_shortfall` 为 `null`/缺失时显示「未知」，不按额度减已选推算（范围不完整时
 *   服务端本就不给差额）；只有数值时显示该数值。
 * - 分组状态码为 `complete` 之外时提示原因，避免把「范围不完整」读成「候选不足 0」。
 * - 名单缺失、范围完整且差额存在时，差额本身即服务端结论，不再另写推断句。
 */
function FrozenPlan({ plan, bShowEvents, arrProgress, bShowRecheck, optRecheckSeq, setOptRecheckSeq, strRecheckReason, setRecheckReason, bRecheckBusy, onRecheck }: {
  plan: PlanView;
  bShowEvents: boolean;
  /** 服务端复采进度；仅在已确认版本上有意义，草稿/缺失时为 undefined。 */
  arrProgress?: RecollectionProgress[];
  /** 记录列表是否显示「复核这条交付」；只读会话与未绑定确认版本时为 false。 */
  bShowRecheck?: boolean;
  /** 正在编辑复核原因的原交付序号；同一时间只开一条。 */
  optRecheckSeq?: number | null;
  setOptRecheckSeq?: (v: number | null) => void;
  strRecheckReason?: string;
  setRecheckReason?: (v: string) => void;
  bRecheckBusy?: boolean;
  onRecheck?: (r: PlanRecord & { seq: number }) => void;
}) {
  return (
    <div className={styles.frozen}>
      {plan.feedback_refs && plan.feedback_refs.length > 0 && (
        <p className={styles.muted}>
          引用报告：{plan.feedback_refs.map((r) => `${shortId(r.feedback_id)} v${r.revision}`).join("、")}
        </p>
      )}
      <ul className={styles.resultGroups}>
        {(plan.groups ?? []).map((g, i) => {
          const nSelected = typeof g.selected_count === "number"
            ? g.selected_count
            : g.selected?.length ?? 0;
          const optShort = typeof g.annotation_shortfall === "number" ? g.annotation_shortfall : null;
          const optProgress = progressFor(arrProgress, text(g.task_id), text(g.scene_id));
          const strStatus = text(g.status);
          const bComplete = strStatus === "complete";
          return (
            <li key={`${g.task_id}|${g.scene_id}|${i}`} className={styles.resultGroup}>
              <div className={styles.draftGroupHead}>
                <span><strong>{g.task_id}</strong> / {g.scene_id}</span>
                <span className={styles.badges}>
                  <Badge tone="gray">优先 {g.priority_order}</Badge>
                  {strStatus !== "" && <Badge tone={bComplete ? "green" : "orange"}>{kGroupStatus[strStatus] ?? strStatus}</Badge>}
                </span>
              </div>
              <div className={styles.metricStrip}>
                <span>判断：{kKind.find((k) => k.value === g.assessment?.kind)?.label ?? (text(g.assessment?.kind) || "未填")}</span>
                <span>标注额度 <span className="num">{g.annotation_quota}</span></span>
                <span>已选 <span className="num">{nSelected}</span></span>
                <span className={optShort !== null && optShort > 0 ? styles.warnText : undefined}>
                  服务端差额 <span className="num">{optShort === null ? "未知" : optShort}</span>
                </span>
                <span>复采目标 <span className="num">{g.recollection_target}</span></span>
              </div>
              <RecollectionProgressStrip optProgress={optProgress} />
              {g.assessment?.reason && <p className={styles.reviewReason}>理由：{g.assessment.reason}</p>}
              {optProgress === null && (g.recollection_target > 0 || bShowEvents) && (
                <p className={styles.muted}>该组没有服务端进度条目：各计数均为未知，页面不按目标或名单推算。</p>
              )}
              {g.assessment?.kind === "regressed" && g.assessment.compare_to !== undefined && (
                <p className={styles.muted}>
                  比较依据：{shortId(text(g.assessment.compare_to?.feedback_id))} v{num(g.assessment.compare_to?.revision) ?? "?"}
                </p>
              )}
              {!bComplete && strStatus !== "" && (
                <p className={styles.warnLine}>
                  分组未在完整范围内求值（{kGroupStatus[strStatus] ?? strStatus}）：已选名单与差额只反映当前可确定部分，
                  不据此声称候选不足。
                </p>
              )}
              {(g.selected?.length ?? 0) > 0 && (
                <details className={styles.details} open={(g.selected?.length ?? 0) <= 5}>
                  <summary>固定名单（{g.selected!.length}）</summary>
                  <ul className={styles.gapList}>
                    {g.selected!.map((sel, j) => (
                      <li key={`${text(sel.episode_id)}-${j}`}>
                        <span className={styles.mono}>{text(sel.episode_id)}</span>
                        {sel.collection_batch_id && <span className={styles.muted}> · 批次 {sel.collection_batch_id}</span>}
                        {typeof sel.selection_rank === "number" && sel.selection_rank > 0 && ` · 顺序 ${sel.selection_rank}`}
                        {sel.usage_status && ` · 使用 ${sel.usage_status}`}
                        {sel.reason && <span className={styles.muted}> · {sel.reason}</span>}
                      </li>
                    ))}
                  </ul>
                </details>
              )}
              {(g.reuse_recommendations?.length ?? 0) > 0 && (
                <details className={styles.details}>
                  <summary>复用建议（{g.reuse_recommendations!.length}，不冲减额度）</summary>
                  <ul className={styles.gapList}>
                    {g.reuse_recommendations!.map((r, j) => (
                      <li key={j}><span className={styles.mono}>{text(r.episode_id)}</span> · {text(r.reason)}</li>
                    ))}
                  </ul>
                </details>
              )}
              {(g.exclusions?.length ?? 0) > 0 && (
                <details className={styles.details}>
                  <summary>排除原因（{g.exclusions!.length}）</summary>
                  <ul className={styles.gapList}>
                    {g.exclusions!.map((x, j) => (
                      <li key={j}>
                        <span className={styles.mono}>{text(x.episode_id)}</span>
                        {x.disposition && ` · ${x.disposition}`}
                        {x.reason && <span className={styles.muted}> · {x.reason}</span>}
                      </li>
                    ))}
                  </ul>
                </details>
              )}
            </li>
          );
        })}
      </ul>
      {bShowEvents && (
        <>
          <h3 className={styles.subHead}>事件</h3>
          {(plan.events?.length ?? 0) === 0 ? <p className={styles.muted}>暂无事件。</p> : (
            <ul className={styles.gapList}>
              {plan.events!.map((e, i) => (
                <li key={i}>
                  {text(e.type) || "事件"} · 第 {e.revision ?? "?"} 版 · {formatTime(e.at)}
                  {e.by && ` · ${e.by}`}
                  {e.reason && ` · ${e.reason}`}
                </li>
              ))}
            </ul>
          )}
          <h3 className={styles.subHead}>交接与结果记录</h3>
          <PlanRecordList
            plan={plan}
            bShowRecheck={bShowRecheck}
            optRecheckSeq={optRecheckSeq}
            setOptRecheckSeq={setOptRecheckSeq}
            strRecheckReason={strRecheckReason}
            setRecheckReason={setRecheckReason}
            bRecheckBusy={bRecheckBusy}
            onRecheck={onRecheck}
          />
        </>
      )}
    </div>
  );
}

/** 交接/结果追加：固定文件引用 + 记录类型 + 说明；绑定精确已确认版本。 */
function RecordPanel({
  idPrefix, plan, saved, bCanWrite, bBusy,
  strKind, setKind, strReason, setReason, strRaw, setRaw,
  strRecipient, setRecipient, strWorkType, setWorkType, onAppend,
}: {
  idPrefix: string;
  plan: PlanView;
  saved: PlanView | null;
  bCanWrite: boolean;
  bBusy: boolean;
  strKind: string;
  setKind: (v: string) => void;
  strReason: string;
  setReason: (v: string) => void;
  strRaw: string;
  setRaw: (v: string) => void;
  strRecipient: string;
  setRecipient: (v: string) => void;
  strWorkType: string;
  setWorkType: (v: string) => void;
  onAppend: () => void;
}) {
  const bManual = kManualHandoverKinds.includes(strKind);
  // 绑定目标只来自确认版本；草稿/历史版本取不到摘要时为 null，界面明确要求先打开确认版。
  const target = resolveConfirmedTarget(plan, saved);
  const strDigest = target === null ? "" : text(target.selection_digest);
  const bDigestKnown = strDigest !== "";
  const bReady = canAppendRecord(plan, saved, strKind, strReason, strRaw, strRecipient);
  const strBindHint = `${idPrefix}-rec-bind`;
  const strBlockedHint = `${idPrefix}-rec-blocked`;
  return (
    <div className={styles.recordPanel}>
      <h3 className={styles.subHead}>追加交接或结果</h3>
      <p className={styles.muted}>
        记录只追加，不改写固定计划。执行方声明的合格数不会直接计作合格示范。
      </p>

      {/* 只读绑定信息：版本与冻结名单摘要都必须来自该确认版本本身。 */}
      <dl className={styles.bindRow} data-bind={target === null ? "unresolved" : target.revision} aria-label="记录绑定信息">
        <div>
          <dt>绑定版本</dt>
          <dd>{target === null ? "未确定（需先打开确认版）" : `第 ${target.revision} 版（已确认）`}</dd>
        </div>
        <div>
          <dt>冻结名单摘要</dt>
          <dd className={styles.mono}>{bDigestKnown ? strDigest : "未知"}</dd>
        </div>
        <div>
          <dt>当前查看</dt>
          <dd>第 {plan.revision} 版 · {kStatusText[plan.status] ?? plan.status}</dd>
        </div>
      </dl>
      {target === null && (
        <p className={styles.warnLine} id={strBindHint} role="status">
          当前不是可绑定的确认版本。请先在「计划版本」列表中打开该计划的「确认版」再登记；不会用当前版本的摘要替代。
        </p>
      )}
      {target !== null && bManual && !bDigestKnown && (
        <p className={styles.warnLine} id={strBindHint} role="status">
          该确认版本的冻结名单摘要读不到，无法登记人工交接。请重新打开确认版。
        </p>
      )}

      <div className={styles.field}>
        <label htmlFor={`${idPrefix}-rec-kind`}>记录类型</label>
        <select id={`${idPrefix}-rec-kind`} value={strKind} disabled={!bCanWrite || bBusy}
          aria-describedby={target === null ? strBindHint : undefined}
          onChange={(e) => setKind(e.target.value)}>
          {kRecordKind.filter((k) => !kAppendOnlyKinds.includes(k.value))
            .map((k) => <option key={k.value} value={k.value}>{k.label}</option>)}
        </select>
      </div>

      {bManual ? (
        <>
          <div className={styles.field}>
            <label htmlFor={`${idPrefix}-rec-work`}>交接工作类型</label>
            <select id={`${idPrefix}-rec-work`} value={strWorkType} disabled={!bCanWrite || bBusy}
              onChange={(e) => setWorkType(e.target.value)}>
              {kWorkType.map((w) => <option key={w.value} value={w.value}>{w.label}</option>)}
            </select>
          </div>
          <div className={styles.field}>
            <label htmlFor={`${idPrefix}-rec-recipient`}>
              交接接收方<span className={styles.req} aria-hidden="true"> *</span>
            </label>
            <input id={`${idPrefix}-rec-recipient`} value={strRecipient} disabled={!bCanWrite || bBusy}
              maxLength={256}
              aria-describedby={`${idPrefix}-rec-recipient-hint`}
              onChange={(e) => setRecipient(e.target.value)}
              placeholder="团队或责任人，例如 标注组 A / 采集负责人 张三" />
            <div className={styles.fieldMeta} id={`${idPrefix}-rec-recipient-hint`}>
              接收方是线下接手工作的人或团队；平台不会据此派发任务或排班。
            </div>
          </div>
          <p className={styles.muted}>
            人工交接不带外部固定文件；平台会把上面的冻结名单摘要作为交接清单摘要一并记录。
          </p>
        </>
      ) : (
        <ArtifactInput id={`${idPrefix}-rec-raw`} label="记录文件固定引用（JSON）" value={strRaw} onChange={setRaw} />
      )}

      <ReasonField id={`${idPrefix}-rec-reason`} label="记录说明" required
        value={strReason} onChange={setReason} hint="写明交接对象、回执或结果的实际事实。" />
      <div className={styles.actions}>
        <button type="button"
          disabled={!bCanWrite || bBusy || !bReady}
          aria-describedby={!bReady ? strBlockedHint : undefined}
          onClick={onAppend}>{bBusy ? "提交中…" : bManual ? "登记人工交接" : "追加记录"}</button>
      </div>
      {!bReady && (
        <p className={styles.muted} id={strBlockedHint}>
          {target === null
            ? "先打开确认版。"
            : bManual
              ? "填写记录说明与接收方后才能登记。"
              : "填写记录说明并粘贴固定文件引用后才能追加。"}
        </p>
      )}
    </div>
  );
}
