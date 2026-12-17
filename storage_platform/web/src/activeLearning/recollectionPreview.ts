/**
 * 复采建议视图的共享类型、文案与纯格式化函数（不含 JSX）。
 *
 * 供 `RecollectionPreviewPanel.tsx`（懒加载）与 `ProposalBindingPanel.tsx`（静态）使用，
 * 让主动学习页面本身只保留能力判断、类型与面板摆放。
 *
 * 约束：
 * - 形状严格对应服务端 `POST /v1/active-learning/recollection-preview` 的响应与
 *   `buildRecollectionPreview` 的输出，以及计划详情/导出里的只读 `recollection_work_items`
 *   投影；缺字段一律按「未知」处理，不补零、不推算。
 * - 本模块只做读取与文案映射，不发起请求、不改写任何状态。
 * - 这里的小工具与 `pages/ActiveLearning.tsx` 里的同名工具刻意各自保留：面板分包不能
 *   反向静态依赖页面模块（否则会形成循环并把懒加载失效）。文案与页面保持逐字一致。
 */

import { SpApiError, describeApiError } from "../api/client";

// ---- 服务端形状 ----

/** 固定文件引用；服务端要求五项齐全。 */
export interface PreviewArtifact {
  package_id: string;
  version: number;
  manifest_digest: string;
  path: string;
  sha256: string;
}

/** 预览读取的固定文件引用：服务端在固定五项之外附 `kind` 与字节核验结论。 */
export interface PreviewArtifactRef extends PreviewArtifact {
  kind?: string;
  byte_validation?: string;
}

/** 逐组计数：全部由服务端按固定证据与策略计算，页面不推算、不补零。 */
export interface PreviewCounts {
  expected_sources?: number;
  valid_sources?: number;
  failed_sources?: number;
  valid_batches?: number;
  failure_rate_bps?: number;
  conclusion_coverage_bps?: number;
  consumed_sources?: number;
  reusable_sources?: number;
  pending_annotation_sources?: number;
  training_coverage_target?: number;
  coverage_gap?: number;
  coverage_gap_after_reuse?: number;
  max_new_qualified?: number;
  suggested_new_qualified_count?: number;
  remaining_gap?: number;
}

/** 该分组在当前库存与在途承诺上的范围；`status` 只由服务端给出。 */
export interface PreviewInventoryView {
  status?: string;
  active_recollection?: boolean;
  reuse_recommendations?: unknown[];
  pending_annotation_candidates?: unknown[];
  used_source_conflicts?: string[];
  excluded_source_conflicts?: string[];
}

export interface PreviewGroup {
  task_id?: string;
  scene_id?: string;
  decision?: string;
  reason_codes?: string[];
  weak?: boolean;
  can_generate_request?: boolean;
  counts?: PreviewCounts;
  inventory?: PreviewInventoryView;
  /** 生产方声明的逐案例评估与训练消费；平台只核对身份、关联与覆盖。 */
  cases?: unknown[];
  consumed?: unknown[];
  input_digest?: string;
  revision?: number;
  acquisition_spec?: Record<string, unknown> | null;
  acceptance_spec?: Record<string, unknown> | null;
  followup_evaluation?: Record<string, unknown> | null;
  proposal_digest?: string;
  proposal_id?: string;
}

export interface PreviewResult {
  schema_version?: number;
  algorithm?: string;
  project_id?: string;
  input_digest?: string;
  observed_state_digest?: string;
  evidence_status?: { complete?: boolean; reasons?: string[] };
  evaluation?: Record<string, unknown>;
  training?: Record<string, unknown>;
  basis?: Record<string, unknown>;
  checkpoint_ref?: unknown;
  evaluation_config_ref?: unknown;
  evidence_refs?: PreviewArtifactRef[];
  decision?: string;
  reason_codes?: string[];
  revision?: number;
  groups?: PreviewGroup[];
  proposal_digest?: string;
  proposal_id?: string;
}

/**
 * 预览请求体：服务端要求恰好四个字段。
 *
 * 承接为计划草稿时必须原样放进 `proposal_ref.preview`，服务端会按同一请求重跑预览。
 */
export interface PreviewRequest {
  feedback_ref: { feedback_id: string; revision: number };
  input_artifact: PreviewArtifact;
  inventory_id: string;
  policy_ref: PreviewArtifact;
}

/** 计划正文里的提案引用与服务端核验后的绑定（不可由客户端提交）。 */
export interface PlanProposalRef {
  preview?: unknown;
  proposal_digest?: string;
}

export interface PlanProposalBinding {
  task_id?: string;
  scene_id?: string;
  proposal_digest?: string;
  input_digest?: string;
  observed_state_digest?: string;
  suggested_new_qualified_count?: number;
  instruction?: string;
  recollection_target?: number;
}

/** 已确认版本的固定正文引用；采集任务承接计划时必须用它，不能用 selection_digest。 */
export interface PlanFixedRef {
  plan_id?: string;
  revision?: number;
  sha256?: string;
}

/**
 * 复采结算记录（cv42 `recollection_settlement`）：`mode` 只由服务端给出
 * （cancel / partial_close / full_close），`released_count` 是平台证明未填补而释放的额度。
 * 缺字段一律按「未知」显示，不拿 0 或目标值顶替。
 */
export interface RecollectionWorkSettlement {
  schema_version?: number;
  kind?: string;
  collection_task_id?: string;
  plan_ref?: PlanFixedRef;
  proposal_digest?: string;
  target_count?: number;
  qualified_count?: number;
  released_count?: number;
  mode?: string;
  created_at?: string;
  created_by?: string;
  closure_id?: string;
  closure_seq?: number;
  state_version?: number;
}

/** 任务上的复采额度标记：确认时原子分配，采集任务侧记录，本页只读。 */
export interface RecollectionWorkAllocation {
  plan_ref?: PlanFixedRef;
  proposal_digest?: string;
  target_count?: number;
}

/** 结项记录（只追加）；`target_met` 是观察时达标，不等于任务已结项或额度已释放。 */
export interface RecollectionWorkClosure {
  closure_id?: string;
  at?: string;
  target_met?: boolean;
  counts?: Record<string, unknown> | null;
  recollection_settlement?: RecollectionWorkSettlement | null;
}

/** 引用同一固定正文引用的一个采集任务。 */
export interface RecollectionWorkItem {
  collection_task_id?: string;
  task_id?: string;
  scene_id?: string;
  status?: string;
  target_count?: number;
  allocation?: RecollectionWorkAllocation | null;
  settlement?: RecollectionWorkSettlement | null;
  /** 服务端判定该任务是否仍有未处置的额度/执行单/回执；缺字段按未知。 */
  unsettled?: boolean;
  closures?: RecollectionWorkClosure[];
}

/**
 * 计划详情/导出里的只读采集工作摘要投影（`recollection_work_items`）。
 *
 * - 只在「已确认且承接提案」的版本上由服务端附加；草稿、旧后端或非提案计划没有此字段。
 * - `status` 为 `available`/`unavailable`；读取不可用时服务端只给状态与空数组，
 *   此时不得显示任何计数或明细，也不拿 0 顶替。
 * - 计数（`task_count`/`settled_task_count`/`unsettled_task_count`）覆盖全部匹配任务；
 *   `items` 最多 `max_items` 条，`truncated` 说明是否还有任务未列出。
 */
export interface RecollectionWorkItems {
  status?: string;
  plan_ref?: PlanFixedRef;
  task_count?: number;
  settled_task_count?: number;
  unsettled_task_count?: number;
  items?: RecollectionWorkItem[];
  truncated?: boolean;
  max_items?: number;
}

/** 徽标色调；文字永远表意，颜色只作辅助。 */
export type Tone = "gray" | "blue" | "orange" | "green" | "red";

/** 错误块形状：与页面 ErrorBlock 一致。 */
export interface PanelError {
  message: string;
  hint: string;
  items: string[];
}

// ---- 文案表 ----

/** 逐组决策 → 可读文案与人工下一步；是否可生成请求只读 `can_generate_request`。 */
export const kDecision: Record<string, { label: string; tone: Tone; next: string }> = {
  recollect_demo: {
    label: "定向新采建议",
    tone: "green",
    next: "证据齐备且覆盖不足：可由负责人承接为计划草稿。平台不会自动创建计划、派发采集或占用额度。",
  },
  reuse_existing: {
    label: "复用现有库存",
    tone: "blue",
    next: "人工下一步：核对可复用来源并安排复用；足量复用时不补采，平台不生成复采请求。",
  },
  annotate_existing: {
    label: "先标注现有库存",
    tone: "blue",
    next: "人工下一步：先完成待标注库存的正式标注与质检，再重新预览；未通过的待标注项不提前抵扣覆盖。",
  },
  repair_or_diagnose: {
    label: "修复或诊断",
    tone: "orange",
    next: "人工下一步：按列出的版本、事件或运行配置复核并修复；问题解决后按新证据重新预览。",
  },
  review_sampling: {
    label: "核查采样",
    tone: "orange",
    next: "人工下一步：先核查训练加载与采样原因；平台不生成复采请求。",
  },
  request_evidence: {
    label: "补齐证据",
    tone: "orange",
    next: "人工下一步：补齐指定证据或补验证后重新预览；平台不生成复采请求。",
  },
  active_recollection_pending: {
    label: "已有执行中的复采承诺",
    tone: "gray",
    next: "该任务×场景已有未处置的复采承诺：先处置或合并，不重复分配同一缺口。",
  },
  investigate: {
    label: "调查",
    tone: "gray",
    next: "覆盖已达目标仍薄弱：保留已消费样本与对照证据供排查；平台不生成复采请求。",
  },
  observe: {
    label: "观察",
    tone: "gray",
    next: "有效评估未触发薄弱阈值：记录观察结果即可。",
  },
};

/** 规则核心与平台入口给出的原因码 → 说明；未列出的按前缀归类并保留原码。 */
export const kReasonCode: Record<string, string> = {
  evidence_group_missing: "证据里没有这个任务×场景分组",
  policy_group_missing: "策略文件没有这个任务×场景分组",
  evidence_incomplete: "证据层判定不完整",
  evaluation_config_mismatch: "策略与证据的评估配置不一致",
  sampling_issue: "存在采样或过滤问题",
  evidence_inconsistent: "来源与批次计数互相矛盾",
  empty_denominator: "没有有效分母",
  insufficient_valid_sources: "有效来源数低于策略下限",
  insufficient_valid_batches: "有效采集批次数低于策略下限",
  insufficient_conclusion_coverage: "结论覆盖率低于策略下限",
  not_weak: "失败比例未达薄弱阈值",
  coverage_target_met: "训练覆盖已达目标",
  inventory_missing: "库存里没有这个任务×场景",
  inventory_scope_incomplete: "库存范围不完整",
  inventory_candidate_conflict: "库存候选与已消费或已排除来源冲突",
  reuse_inventory_sufficient: "合格未用库存足以补足覆盖",
  pending_annotation_inventory: "存在待标注库存",
  active_recollection_commitment: "同范围已有执行中的复采承诺",
  collection_limit_zero: "策略的单轮新采上限为 0",
  coverage_gap: "训练覆盖低于目标",
  new_collection_required: "需要新采",
  feedback_not_plannable: "报告不可规划",
  inventory_not_plannable: "库存不可规划",
  feedback_inventory_reference_mismatch: "报告与库存的参考模型或任务/场景映射不一致",
};

/** 未逐条列出的证据层诊断码按前缀归类，只作阅读辅助，不改写原码。 */
export const kReasonCategory: Record<string, string> = {
  evaluation: "评估证据诊断",
  training: "训练消费诊断",
  window: "消费窗口诊断",
  snapshot: "快照诊断",
  splits: "划分诊断",
  consumed: "消费身份诊断",
  protected: "保护名单诊断",
  classification: "分类映射诊断",
  annotation: "标注引用诊断",
  registered: "已登记报告诊断",
  sampling: "采样诊断",
  zero: "采样诊断",
};

/** 预览计数项：标签、解释与是否按万分比显示。 */
export const kPreviewMetric: { key: keyof PreviewCounts; label: string; hint: string; bps?: boolean }[] = [
  { key: "expected_sources", label: "名单内独立来源", hint: "固定验证名单按同源去重后的来源数。" },
  { key: "valid_sources", label: "有效来源（分母）", hint: "有通过或失败结论的独立来源数。" },
  { key: "failed_sources", label: "失败来源（分子）", hint: "按评估协议聚合为失败的独立来源数。" },
  { key: "valid_batches", label: "有效采集批次", hint: "有效来源涉及的独立采集批次数。" },
  { key: "failure_rate_bps", label: "失败比例", hint: "失败来源 ÷ 有效来源，按万分比给出。", bps: true },
  { key: "conclusion_coverage_bps", label: "结论覆盖率", hint: "有效来源 ÷ 名单内来源，按万分比给出。", bps: true },
  { key: "consumed_sources", label: "已消费独立来源 C", hint: "训练实际消费（有正抽样暴露）的独立来源数。" },
  { key: "reusable_sources", label: "可复用独立来源 R", hint: "经核验未用且可复用的独立来源数，与 C 互斥。" },
  { key: "pending_annotation_sources", label: "待标注来源", hint: "库存里待标注的独立来源数；通过标注与质检前不抵扣覆盖。" },
  { key: "training_coverage_target", label: "训练覆盖目标 T", hint: "负责人确认的策略给出的覆盖目标。" },
  { key: "coverage_gap", label: "覆盖缺口", hint: "max(0, T − C)。" },
  { key: "coverage_gap_after_reuse", label: "复用后缺口", hint: "max(0, T − C − R)。" },
  { key: "max_new_qualified", label: "单轮新采上限", hint: "策略给出的单轮新采上限。" },
  { key: "suggested_new_qualified_count", label: "建议新采数量", hint: "min(单轮上限, 复用后缺口)；只是建议，目标由人填写。" },
  { key: "remaining_gap", label: "采纳建议后仍欠", hint: "采纳建议后仍未满足的覆盖量。" },
];

/** 预览读取的固定文件种类 → 说明（只列服务端实际给出的种类）。 */
export const kEvidenceKind: Record<string, string> = {
  recollection_input: "训练回传索引",
  registered_feedback: "已登记报告固定文件",
  evaluation_feedback: "已登记评估报告",
  evaluation_cases: "逐案例评估",
  evaluation_case_evidence: "逐案例证据",
  evaluation_members: "验证名单",
  evaluation_config: "评估配置",
  classification: "分类字典与映射",
  training_run: "训练运行",
  training_usage: "训练消费记录",
  window_usage: "消费窗口附件",
};

/** 库存范围状态 → 文案；与页面 kGroupStatus 逐字一致，另加预览专有状态。 */
export const kInventoryStatus: Record<string, string> = {
  complete: "范围内完整",
  inventory_scope_incomplete: "库存范围不完整",
  isolation_scope_incomplete: "隔离名单不完整",
  both_scopes_incomplete: "库存与隔离范围不完整",
  actual_use_scope_incomplete: "训练使用范围不完整",
  duplicate_group_request: "任务/场景重复",
  invalid_group_request: "分组请求无效",
  unknown_status: "状态未知",
  missing: "库存里没有这个任务×场景",
  recollection_work_unavailable: "在途复采工作读取不可用",
};

/** 报告来源与用途文案；与页面 kFrame / kRole 逐字一致。 */
export const kFrame: Record<string, string> = {
  offline_validation: "离线验证",
  robot_validation: "真机验证",
  online_feedback: "线上反馈",
};

export const kRole: Record<string, string> = {
  validation: "验证",
  diagnostic: "诊断",
  independent_test: "独立测试",
};

/** 预览与承接路径可能返回的业务码 → 人能照做的动作。 */
export const kPreviewCodeHint: Record<string, string> = {
  invalid_request: "请求内容不完整或超出范围（例如缺少记录序号或复核原因）。",
  invalid_policy: "复采分析策略文件不是受支持的 v1 格式，或分组字段缺失、越界、重复。",
  invalid_evidence: "固定文件内容不满足所需字段。",
  invalid_artifact: "固定引用不完整：需要包、版本、清单摘要、路径、文件摘要五项。",
  preview_evidence_limit: "预览读取的固定证据超过上限；请拆分或减少引用后重试。",
  evidence_changed: "证据在生成后已变化。重新读取并建立新版本。",
  evidence_unavailable: "证据当前不可读。补齐文件后再试。",
  not_found: "记录不存在或无权查看。",
  forbidden: "当前项目没有此权限或登录状态已改变。",
  project_required: "需要先选择当前项目。",
  cluster_version_too_old: "集群尚未全部支持该能力。",
  database_unavailable: "元数据尚未跟上主节点，请稍后重试。",
  recollection_conflict: "该任务×场景的复采承诺或采集工作尚未处置；先处置或合并，不重复分配同一缺口。",
  recollection_quota_exceeded: "同一承诺下的累计分配量已超过计划复采目标。",
};

export const kHashPattern = /^[0-9a-f]{64}$/;
export const kPlanIdPattern = /^[a-f0-9]{32}$/;

/** 采集任务状态 → 文案；与采集任务页 `kTaskStatusText` 逐字一致，未知码原样显示。 */
export const kWorkTaskStatus: Record<string, string> = {
  draft: "草稿",
  confirmed: "已确认",
  in_progress: "进行中",
  completed: "已结项",
  cancelled: "已取消",
  pending_acceptance: "待验收",
};

/** 采集任务状态 → 徽标色调；颜色只作辅助，文字永远表意。 */
export const kWorkTaskTone: Record<string, Tone> = {
  draft: "gray",
  confirmed: "blue",
  in_progress: "blue",
  completed: "green",
  cancelled: "gray",
  pending_acceptance: "orange",
};

/**
 * 复采结算方式 → 文案。
 *
 * 只映射服务端实际写入的三种方式；未知码原样显示，不猜成某种已知方式。
 */
export const kSettlementMode: Record<string, string> = {
  cancel: "取消并释放额度",
  partial_close: "缺额结项（只释放可证明未填补的额度）",
  full_close: "足额结项（不释放额度）",
};

/** 结项计数里本页展示的几项；口径与采集任务页的结项记录逐字一致。 */
export const kClosureCountRows: { key: string; label: string }[] = [
  { key: "qualified_count", label: "合格" },
  { key: "target_count", label: "目标" },
  { key: "shortfall", label: "缺口" },
  { key: "pending_count", label: "待处理" },
  { key: "delivered_count", label: "交付" },
];

// ---- 纯函数 ----

/** 服务端返回的字段不一定存在；只读访问统一走这里，避免渲染时抛错。 */
export function obj(v: unknown): Record<string, unknown> {
  return v !== null && typeof v === "object" && !Array.isArray(v) ? (v as Record<string, unknown>) : {};
}

export function num(v: unknown): number | null {
  if (typeof v === "number" && Number.isFinite(v)) return v;
  if (typeof v === "string" && /^-?\d+(?:\.\d+)?$/.test(v.trim())) return Number(v);
  return null;
}

export function text(v: unknown): string {
  return typeof v === "string" ? v : "";
}

export function shortId(strValue: string): string {
  return strValue.length > 8 ? `${strValue.slice(0, 8)}…` : strValue;
}

export function formatTime(strValue: string | undefined): string {
  if (!strValue) return "—";
  const d = new Date(strValue);
  return Number.isNaN(d.getTime()) ? strValue : d.toLocaleString("zh-CN", { hour12: false });
}

/**
 * 读一个计数字段；缺失、`null` 或非数字都返回 null（显示「未知」）。
 *
 * 绝不退回旧别名或目标值冒充这些口径。
 */
export function countOrNull(v: unknown): number | null {
  const n = num(v);
  return n !== null && n >= 0 ? n : null;
}

/** 计数显示：未知只写「未知」，不写 0。 */
export function countText(v: unknown): string {
  const n = countOrNull(v);
  return n === null ? "未知" : String(n);
}

/** 万分比 → 百分比文案；非数字一律「未知」。 */
export function bpsText(v: unknown): string {
  const n = countOrNull(v);
  return n === null ? "未知" : `${(n / 100).toFixed(2)}%`;
}

/** 采集任务状态文案：空值写「状态未知」，未知码原样显示。 */
export function workTaskStatusText(v: unknown): string {
  const strValue = text(v);
  if (strValue === "") return "状态未知";
  return kWorkTaskStatus[strValue] ?? strValue;
}

/** 采集任务状态色调：未知码一律灰色，不猜成某个已知状态的颜色。 */
export function workTaskTone(v: unknown): Tone {
  return kWorkTaskTone[text(v)] ?? "gray";
}

/** 结算方式文案：空值写「未知方式」，未知码原样显示。 */
export function settlementModeText(v: unknown): string {
  const strValue = text(v);
  if (strValue === "") return "未知方式";
  return kSettlementMode[strValue] ?? strValue;
}

/**
 * 结项是否达标：只认服务端给出的布尔值。
 *
 * 缺失或非布尔一律「未知」，不按计数（合格 ≥ 目标）自行推算达标。
 */
export function targetMetText(v: unknown): string {
  if (v === true) return "达标";
  if (v === false) return "未达标";
  return "未知";
}

/** 采集工作摘要的状态是否明确可用；`unavailable` 与未知码都不算可用。 */
export function workItemsAvailable(v: unknown): boolean {
  return text(obj(v).status) === "available";
}

/** 摘要里的任务明细；不是数组时返回 null（未知），与「空数组」（确实没有任务）区分。 */
export function workItemList(v: unknown): RecollectionWorkItem[] | null {
  const arrItems = obj(v).items;
  if (!Array.isArray(arrItems)) return null;
  return arrItems.filter((item): item is RecollectionWorkItem =>
    item !== null && typeof item === "object" && !Array.isArray(item));
}

/** 结项计数：不是对象时返回 null（未知），与「空对象」区分。 */
export function closureCounts(v: unknown): Record<string, unknown> | null {
  if (v === null || v === undefined) return null;
  return typeof v === "object" && !Array.isArray(v) ? (v as Record<string, unknown>) : null;
}

/** 原因码 → 说明；未知码保留原码并按前缀归类，不臆造含义。 */
export function reasonText(strCode: string): string {
  const strKnown = kReasonCode[strCode];
  if (strKnown !== undefined) return `${strKnown}（${strCode}）`;
  const strCategory = kReasonCategory[strCode.split("_")[0]];
  return strCategory !== undefined ? `${strCategory}（${strCode}）` : strCode;
}

/** 决策 → 文案；服务端给出未知决策码时原样显示，不归入任何已知类别。 */
export function decisionInfo(strDecision: string): { label: string; tone: Tone; next: string } {
  const opt = kDecision[strDecision];
  if (opt !== undefined) return opt;
  return {
    label: strDecision === "" ? "未知决策" : strDecision,
    tone: "gray",
    next: "服务端给出了本页未认识的决策码：请以原码为准，平台不据此生成复采请求。",
  };
}

/**
 * 该分组的计数是否结构性不可用。
 *
 * 证据或策略里没有这个分组时，服务端各项计数只能是 0；那不是「实际为 0」，
 * 按未知显示，避免把缺证据读成没有缺口。
 */
export function previewCountsUnavailable(g: PreviewGroup): boolean {
  const arrCodes = Array.isArray(g.reason_codes) ? g.reason_codes : [];
  return arrCodes.includes("evidence_group_missing") || arrCodes.includes("policy_group_missing");
}

/** 库存范围状态 → 文案；空值写「未知」。 */
export function inventoryStatusText(strStatus: string): string {
  if (strStatus === "") return "未知";
  return kInventoryStatus[strStatus] ?? strStatus;
}

/** 生产方声明的条目摘要：只读原样字段，缺字段写「未知」。 */
export function declaredItemText(item: unknown, keys: string[]): string {
  const m = obj(item);
  return keys.map((k) => {
    const v = m[k];
    if (v === undefined || v === null) return `${k} 未知`;
    if (Array.isArray(v)) {
      return `${k} ${v.length === 0 ? "无" : v.map((x) => (typeof x === "string" ? x : JSON.stringify(x))).join("、")}`;
    }
    return `${k} ${typeof v === "string" ? v : String(v)}`;
  }).join(" · ");
}

/**
 * 引擎的不透明 ID：非空、≤128 字节、无 `/` 与控制字符。
 *
 * 这些 ID 不是十六进制（例如 `validation-1`），不能拿计划编号的形式去校验。
 */
export function isOpaqueId(strValue: string): boolean {
  if (strValue === "" || new TextEncoder().encode(strValue).length > 128) return false;
  for (let i = 0; i < strValue.length; i += 1) {
    const nCode = strValue.charCodeAt(i);
    if (nCode < 0x20 || nCode === 0x7f) return false;
    if (strValue[i] === "/") return false;
  }
  return true;
}

/**
 * 拆分报告身份键 `feedback_id|revision`：按最后一个 `|` 切分。
 *
 * `feedback_id` 是引擎的不透明 ID（可含 `|`），只有末尾的版本号是数字。
 */
export function parseRefKey(strKey: string): { feedback_id: string; revision: number } {
  const nCut = strKey.lastIndexOf("|");
  if (nCut < 0) return { feedback_id: strKey, revision: Number.NaN };
  return { feedback_id: strKey.slice(0, nCut), revision: Number(strKey.slice(nCut + 1)) };
}

/** 粘贴一个固定引用：只接受服务端要求的五项，其余字段视而不见。 */
export function parseArtifact(strRaw: string): { value?: PreviewArtifact; error?: string } {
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

/** 错误详情里逐条原因（blockers/conflicts/gap 列表）。 */
function detailList(v: unknown): string[] {
  if (!Array.isArray(v)) return [];
  const out: string[] = [];
  for (const item of v.slice(0, 12)) {
    if (typeof item === "string") out.push(item === "" ? "（未注明）" : item);
    else if (item !== null && typeof item === "object") {
      const m = obj(item);
      const label = [m.task_id, m.scene_id].map(text).filter((s) => s !== "").join(" / ");
      const rest = [m.reason, m.reserved_by_plan_id ? `被计划 ${text(m.reserved_by_plan_id).slice(0, 8)} 占用` : ""].filter((s) => s !== "");
      out.push([label, rest[0] ?? "", rest[1] ?? ""].filter((s) => s !== "").join(" · ") || "（无说明）");
    }
  }
  return out;
}

/** 预览失败 → 可读说明；`details.details` 是服务端 `error.details`。 */
export function describePreviewFailure(err: unknown): PanelError {
  if (err instanceof SpApiError) {
    const extra = obj(obj(err.details).details);
    return {
      message: `${err.status} ${err.code}：${err.message}${err.requestId ? `（请求 ${err.requestId.slice(0, 8)}）` : ""}`,
      hint: kPreviewCodeHint[err.code] ?? "",
      items: [
        ...detailList(extra.conflicts),
        ...detailList(extra.blockers),
        ...detailList(extra.gaps),
      ],
    };
  }
  return { message: describeApiError(err), hint: "", items: [] };
}
