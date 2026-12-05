/**
 * 采集任务管理的共享传输类型与纯逻辑（首版人工流程）。
 *
 * 契约见 docs/collection-task-management-design.md §7 与联合验收规范；本文件只放：
 * - 服务端响应的类型（字段可能缺失，读取一律走 obj/num/text，不假设必填）；
 * - 表单校验、请求体拼装、固定引用解析、幂等与状态刷新判据等**不依赖 React/DOM** 的函数，
 *   供页面与 node 契约测试（web/test_collection_task_model.mjs）共用。
 *
 * 边界（与设计文档一致）：
 * - 只做平台侧任务/执行单登记与验收展示：不排班、不预约设备、不控制机器人、不自动补采，
 *   也不驱动离线传输或主动学习联动。执行单的两个处置只是人工记录，不是远端机器人当前状态。
 * - 计数一律取服务端最近一次观察（observed_at），页面不按目标或当前列表推算缺口。
 * - 任务/执行单的固定引用必须可复制，且不含任何凭据。
 */

/** 能力响应：只认 `enabled === true`，其余（缺字段、请求成功）都不展示写入口。 */
export interface CollectionTaskCapability {
  enabled: boolean;
  /** 离线交接与回流能力；独立于 `enabled`，只认显式 `true`。 */
  handover_enabled?: boolean;
  /** 不可变修订能力；独立于 `enabled`，只认显式 `true`。 */
  revisions_enabled?: boolean;
  /** 执行单替换/取消生命周期能力；独立于 `enabled`，只认显式 `true`。 */
  order_lifecycle_enabled?: boolean;
  /** 采集任务选择主动学习计划来源；独立于 `enabled`，只认显式 `true`。 */
  plan_source_enabled?: boolean;
  /** 结项闭包的计划反馈模板/回执/提交；独立于 `enabled`，只认显式 `true`。 */
  plan_feedback_enabled?: boolean;
  /** 归属差异审计列表/记录；独立于 `enabled`，只认显式 `true`。 */
  attribution_enabled?: boolean;
  /** 归属 resolve/credit 是否开放；false 时保持 hold/no_credit 审计流。 */
  attribution_resolve_enabled?: boolean;
  /** 回执 item 的 resolve 是否开放；独立增量门控，缺省时保持原审计流。 */
  attribution_receipt_resolve_enabled?: boolean;
  /** 待验收/返回进行中/取消任务能力；独立于 `enabled`，只认显式 `true`。 */
  task_lifecycle_enabled?: boolean;
  /** 返回包 `pending_reference` 的重试能力；独立于主能力，只认显式 `true`。 */
  pending_returns_enabled?: boolean;
  /** 当前观察证据导出能力；独立于主能力，只认显式 `true`。 */
  observation_export_enabled?: boolean;
}

/** 分页结果；`next_cursor` 为非空字符串才继续翻页。 */
export interface CollectionTaskPage<T> {
  items: T[];
  next_cursor?: string | null;
}

/**
 * 固定引用（§2.1、§6.2）：平台在确认任务/建立执行单时生成。
 *
 * - 任务：`{collection_task_id, revision, sha256}`；执行单：`{execution_order_id, revision, sha256}`。
 * - `sha256` 是要求正文的摘要，episode 绑定与离线证据都必须引用完整对象，只写 `id@rN` 标签不够。
 * - 草稿任务还没有固定引用，服务端给 `null`；此时不能假装可绑定。
 */
export interface FixedRef {
  collection_task_id?: string;
  execution_order_id?: string;
  revision: number;
  sha256: string;
}


/** 固定文件引用：包、版本、清单摘要、路径与文件摘要五项齐全。 */
export interface FixedArtifact {
  package_id: string;
  version: number;
  manifest_digest: string;
  path: string;
  sha256: string;
}

/** 主动学习计划修订的权威固定引用；`sha256` 必须来自计划 GET 的 `.plan_ref`。 */
export interface PlanRef {
  plan_id: string;
  revision: number;
  sha256: string;
}

/** 采集任务来源计划中的真实分组；不把多个分组的目标相加。 */
export interface PlanSourceGroup {
  task_id: string;
  scene_id: string;
  recollection_target: number;
}

/** 任务详情里的来源：只接受 active_learning；group 由服务端按 task/scene 解析。 */
export interface CollectionTaskSource {
  kind: string;
  plan_ref?: PlanRef | null;
  group?: PlanSourceGroup | null;
}

/** 执行单：一次人工分工的固定版本。 */
export interface CollectionOrder {
  execution_order_id: string;
  /** 建立执行单时生成的固定引用；旧数据或异常时可能为空。 */
  ref: FixedRef | null;
  operator_id: string;
  robot_id: string;
  allocated_count: number;
  status: string;
  created_at: string;
  planned_start_at?: string | null;
  planned_end_at?: string | null;
  /** 人工处置：`reported_done` / `cancel_unconfirmed`，不是远端机器人当前状态。 */
  disposition?: string | null;
  disposition_reason?: string | null;
  disposed_at?: string | null;
  /** 平台观察到的尝试数；缺失/旧数据为 null，不能推算。 */
  observed_attempt_count?: number | null;
  /** 执行方报告的尝试数；外部报告，缺失为 null。 */
  reported_attempt_count?: number | null;
  /** 执行方报告的保存数；外部报告，缺失为 null。 */
  reported_saved_count?: number | null;
  /** 执行方报告的覆盖范围；缺失为 null。 */
  coverage?: string | null;
  /** 执行方报告的固定时间；缺失为 null。 */
  reported_at?: string | null;
  /** 执行方报告的记录身份；缺失为 null。 */
  report_record_id?: string | null;
  /** 平台计算的剩余分配额度；缺失为 null。 */
  remaining_allocated_count?: number | null;
}

/** 逐 episode 的平台验收结论（qualified/pending/rejected/excluded）与固定证据。 */
export interface CollectionEpisode {
  episode_id: string;
  execution_order_id?: string;
  recording_status?: string;
  delivered: boolean;
  qualification: string;
  reason_codes: string[];
  artifact?: FixedArtifact | null;
  /** 原始执行固定引用；只有服务端显式返回时可用，页面不得自行构造。 */
  collection_task_ref?: FixedRef | null;
  execution_order_ref?: FixedRef | null;
  /** 当前 episode 是否由 resolved 覆盖投影而来；缺失按未知处理。 */
  attribution_overlay?: boolean;
  /** 最新 resolved 覆盖记录；只在 attribution_overlay === true 时作为撤销前驱。 */
  credit_record_id?: string;
  /** 服务端当前归属投影：null 表示无覆盖；record_id/status 用于撤销前驱。 */
  attribution_current?: {
    record_id?: string;
    status?: string;
    decision?: string;
    credit_task_ref?: FixedRef | null;
    affects_counts?: boolean;
  } | null;
  /** 当前修订下该决定是否仍计入及原因码。 */
  attribution_effective?: {
    credited?: boolean;
    status?: string;
    reason_codes?: string[];
    credit_task_ref?: FixedRef | null;
  } | null;
  /** 该 episode 所属任务修订；旧形状缺失时按当前修订处理。 */
  task_revision?: number;
  /** 证据核验状态（`verified` / `unavailable`），缺失时按未知处理。 */
  observation_status?: string | null;
  observed_at?: string | null;
  last_observation_attempt_at?: string | null;
  observation_error?: string | null;
}

/**
 * 服务端核算的计数快照（§4.2）。
 *
 * 可选字段：旧后端或未到观察时缺字段一律显示「未知」，不能拿 0 或目标值顶替。
 */
export interface CollectionCounts {
  target_count?: number | null;
  assigned_quota?: number | null;
  /** 执行方报告汇总；只有所有当前适用执行单都有签名报告时才为数值，否则 null。 */
  reported_attempt_count?: number | null;
  /** 执行方报告保存汇总；只有所有当前适用执行单都有签名报告时才为数值，否则 null。 */
  reported_saved_count?: number | null;
  /** 执行方报告覆盖：complete/partial/unknown；缺失按未知处理。 */
  coverage?: string | null;
  registered_attempt_count?: number | null;
  saved_count?: number | null;
  not_saved_count?: number | null;
  delivered_count?: number | null;
  delivery_pending_count?: number | null;
  qualified_count?: number | null;
  pending_count?: number | null;
  rejected_count?: number | null;
  excluded_count?: number | null;
  shortfall?: number | null;
  surplus?: number | null;
}

/**
 * 结项记录（只追加）。字段与 src/engine/engine_collection_tasks.cpp 的结项写入一致：
 * `closure_seq` 排序、`kind="closure"`、保存当时的 counts/orders/episodes 与剩余执行单处置。
 * 重新开启不写 closure（只在审计里留原因），因此不能用它判断「最近一次开启」。
 */
export interface CollectionClosure {
  closure_id?: string;
  closure_seq?: number;
  kind?: string;
  reason?: string;
  by?: string;
  at?: string;
  observed_at?: string;
  state_version?: number;
  target_met?: boolean;
  counts?: CollectionCounts | null;
  remaining_order_dispositions?: { execution_order_id?: string; status?: string; disposition?: string | null; reason?: string | null }[];
}

/** 任务详情（GET /v1/collection-tasks/{id}）。 */
export interface CollectionTaskDetail {
  collection_task_id: string;
  revision: number;
  /** 确认后生成的固定引用；草稿为 null，不能用于绑定 episode。 */
  ref?: FixedRef | null;
  state_version: number;
  status: string;
  task_id: string;
  scene_id: string;
  instruction: string;
  owner_id: string;
  target_count: number;
  reason: string;
  /** 可选的主动学习计划来源；只展示服务端返回的固定引用与分组。 */
  source?: CollectionTaskSource | null;
  confirmed_at?: string | null;
  orders?: CollectionOrder[];
  episodes?: CollectionEpisode[];
  counts?: CollectionCounts | null;
  target_met?: boolean | null;
  /** 最近一次全量核验时间（服务端 `last_full_observed_at`）；逐条登记不会更新它。 */
  observed_at?: string | null;
  observation_complete?: boolean | null;
  observation_status?: string | null;
  closures?: CollectionClosure[];
  /** 按 `?revision=N` 查询时，该修订的生命周期状态（active/draft/superseded/discarded）。 */
  revision_status?: string;
  /** 按 `?revision=N` 查询时，当前活动修订号。 */
  active_revision?: number;
}

/** 列表项：详情字段的子集，页面只用它渲染看板行。 */
export type CollectionTaskListItem = Partial<CollectionTaskDetail> & {
  collection_task_id: string;
  status: string;
};

// ---- 常量与文案 ----

/** 任务状态 → 文案；未知状态照实显示原码，不猜成某个已知状态。 */
export const kTaskStatusText: Record<string, string> = {
  draft: "草稿",
  confirmed: "已确认",
  in_progress: "进行中",
  completed: "已结项",
  cancelled: "已取消",
  pending_acceptance: "待验收",
};

/** 执行单状态：open/closed/cancelled。只描述平台记录，不等同远端机器人状态。 */
export const kOrderStatusText: Record<string, string> = {
  open: "待处理",
  closed: "已报告结束",
  cancelled: "待确认取消",
};

/** 人工处置（`orders[].disposition`）→ 文案；与状态分开显示，取消一律带「未确认」。 */
export const kDispositionText: Record<string, string> = {
  reported_done: "报告本轮结束",
  cancel_unconfirmed: "取消（未确认）",
  cancel_confirmed: "取消已确认",
};

/** 处置文案：未知码原样显示，不猜成某个已知处置。 */
export function dispositionLabel(strDisposition: string | null | undefined): string {
  const strValue = text(strDisposition);
  if (strValue === "") return "";
  return kDispositionText[strValue] ?? strValue;
}

/** 逐 episode 验收结论 → 文案与徽标色调。 */
export const kQualification: Record<string, { label: string; tone: "gray" | "blue" | "orange" | "green" | "red" }> = {
  qualified: { label: "合格", tone: "green" },
  pending: { label: "待处理", tone: "orange" },
  rejected: { label: "拒绝", tone: "red" },
  excluded: { label: "排除", tone: "gray" },
};

/** 执行单处置：仅记录人工判断，不代表远端机器人当前状态。 */
export const kDispositions: { value: "reported_done" | "cancel_unconfirmed"; label: string; hint: string }[] = [
  { value: "reported_done", label: kDispositionText.reported_done, hint: "记录执行方报告本轮已结束；不代表平台已验收或已核对远端设备。" },
  { value: "cancel_unconfirmed", label: kDispositionText.cancel_unconfirmed, hint: "只记录人工取消意图；远端是否已停止尚未确认，不能据此声称已停采。" },
];

/** 计数行的展示顺序与口径说明（数值一律取服务端快照）。 */
export const kCountRows: { key: keyof CollectionCounts; label: string; hint: string }[] = [
  { key: "target_count", label: "目标合格数", hint: "当前确认任务版本要求的合格示范数。" },
  { key: "assigned_quota", label: "已分配额度", hint: "各执行单分配数量之和；不与合格缺口简单相减。" },
  { key: "registered_attempt_count", label: "已登记尝试", hint: "已接收并绑定此任务的尝试（含未保存）。" },
  { key: "saved_count", label: "保存", hint: "已登记尝试中正常保存的数量；保存声明不代表文件已收到。" },
  { key: "not_saved_count", label: "未保存", hint: "已登记但未保存的尝试，只保留摘要与日志。" },
  { key: "delivered_count", label: "完整交付", hint: "原始文件校验并入库成功的唯一 episode 数。" },
  { key: "delivery_pending_count", label: "交付待补", hint: "已声明保存、但完整原始数据尚未校验入库的数量。" },
  { key: "qualified_count", label: "合格", hint: "QC 与审核通过、按同源唯一计数的示范。" },
  { key: "pending_count", label: "待处理", hint: "交付名单中仍需转换、质检或审核的条目。" },
  { key: "rejected_count", label: "拒绝", hint: "QC 或人工审核拒绝的条目。" },
  { key: "excluded_count", label: "排除", hint: "失败、错任务/场景、旧数据或同源重复等被排除的条目。" },
  { key: "shortfall", label: "缺口", hint: "max(目标 - 合格, 0)；待处理在途数据可能补上。" },
  { key: "surplus", label: "超出", hint: "max(合格 - 目标, 0)。" },
];

const kHashRe = /^[0-9a-f]{64}$/;

/** 执行方报告汇总：与平台观察分列；缺报告显示未知，不按 0 或平台计数推算。 */
export const kReportedCountRows: { key: keyof CollectionCounts; label: string; hint: string }[] = [
  { key: "reported_attempt_count", label: "执行方报告尝试", hint: "只有所有当前适用执行单都有签名报告时才汇总；否则未知。" },
  { key: "reported_saved_count", label: "执行方报告保存", hint: "执行方声明的保存数；独立于平台已登记/完整交付事实。" },
];

/**
 * 执行方报告覆盖文案。
 *
 * 只映射服务端 `coverage`；未知码原样显示，不把缺失当成 complete。
 */
export function coverageText(strCoverage: string | null | undefined): string {
  const strValue = text(strCoverage);
  if (strValue === "") return "未知";
  if (strValue === "complete") return "完整（所有适用执行单均已报告）";
  if (strValue === "partial") return "部分（有执行单缺报告或覆盖不完整）";
  if (strValue === "unknown") return "未知（执行方未给出可靠覆盖）";
  return strValue;
}

// ---- 读取工具（服务端字段可能缺失，绝不抛错） ----

/** 只读对象访问；非对象返回空对象。 */
export function obj(v: unknown): Record<string, unknown> {
  return v !== null && typeof v === "object" && !Array.isArray(v) ? (v as Record<string, unknown>) : {};
}

/** 读数字：接受有限数字或十进制字符串，其余为 null。 */
export function num(v: unknown): number | null {
  if (typeof v === "number" && Number.isFinite(v)) return v;
  if (typeof v === "string" && /^-?\d+$/.test(v.trim())) return Number(v);
  return null;
}

/** 读非空字符串，其余为 ""。 */
export function text(v: unknown): string {
  return typeof v === "string" ? v : "";
}

/** 状态文案：已知码用中文，未知码原样显示，空值写「状态未知」。 */
export function statusLabel(status: string): string {
  return status === "" ? "状态未知" : kTaskStatusText[status] ?? status;
}

/** 执行单状态文案。 */
export function orderStatusLabel(status: string): string {
  return status === "" ? "状态未知" : kOrderStatusText[status] ?? status;
}

/** 计数展示：缺失或负数写「未知」，不写 0。 */
export function countText(v: unknown): string {
  const n = num(v);
  return n !== null && n >= 0 ? String(n) : "未知";
}

/** 时间展示：无效值原样显示，缺值写「—」。 */
export function formatTime(strValue: string | undefined | null): string {
  if (!strValue) return "—";
  const d = new Date(strValue);
  return Number.isNaN(d.getTime()) ? strValue : d.toLocaleString("zh-CN", { hour12: false });
}

/** 任务固定引用 `collection_task_id@r<revision>`（**只是标签**；绑定用完整 JSON，见 {@link refJson}）。 */
export function formatTaskRef(strId: string, nRevision: number): string {
  return `${strId}@r${nRevision}`;
}

/** 执行单固定引用 `execution_order_id@r<revision>`（**只是标签**；绑定用完整 JSON）。 */
export function formatOrderRef(strId: string, nRevision?: number | null): string {
  return nRevision !== null && nRevision !== undefined && nRevision >= 1
    ? `${strId}@r${nRevision}`
    : strId;
}

/**
 * 固定引用的完整 JSON：episode 绑定与离线证据引用的是这个对象，而不是 `id@rN` 标签。
 *
 * - 服务端给的字段顺序固定为「身份 → revision → sha256」，这里按同一顺序重建，
 *   保证复制出来的文本与平台文件一致，可被逐字节比对。
 * - `ref` 缺失或字段不全时返回 null：草稿任务没有固定引用，不能伪造。
 *
 * @param ref 服务端返回的固定引用（任务或执行单）。
 * @returns 两空格缩进的 JSON 文本；不可用时为 null。
 */
export function refJson(ref: FixedRef | null | undefined): string | null {
  if (ref === null || ref === undefined) return null;
  const strId = text(ref.collection_task_id) || text(ref.execution_order_id);
  const nRevision = num(ref.revision);
  const strSha = text(ref.sha256);
  if (strId === "" || nRevision === null || !Number.isSafeInteger(nRevision) || nRevision < 1) return null;
  if (!/^[0-9a-f]{64}$/.test(strSha)) return null;
  const jsOut: Record<string, unknown> = {};
  if (text(ref.collection_task_id) !== "") jsOut.collection_task_id = strId;
  else jsOut.execution_order_id = strId;
  jsOut.revision = nRevision;
  jsOut.sha256 = strSha;
  return JSON.stringify(jsOut, null, 2);
}

/** 固定引用是否可用于绑定（与 {@link refJson} 同一判据）。 */
export function isBindableRef(ref: FixedRef | null | undefined): boolean {
  return refJson(ref) !== null;
}

// ---- 表单校验（返回逐字段错误，按钮据此禁用或提示） ----

/** 必填文本长度上限（按 UTF-8 字节，与服务端 4096 一致）。 */
export const kMaxTextBytes = 4096;

/** 计数上限：服务端按已登记 episode 上限约束目标（512），客户端提前挡住明显非法的输入。 */
const kMaxCount = 512;

/** 字节长度（UTF-8）。 */
export function byteLength(strValue: string): number {
  return new TextEncoder().encode(strValue).length;
}

/** 身份码：非空、无空白与 `/`，用于 task_id/scene_id/owner_id 等人工编码。 */
export function isCode(strValue: string): boolean {
  if (strValue === "") return false;
  for (let i = 0; i < strValue.length; i += 1) {
    const nCode = strValue.charCodeAt(i);
    // 统计空白（含不换行空格、全角空格）也不能作为编号的一部分。
    if (nCode <= 0x20 || nCode === 0x7f || /\s/.test(strValue[i]) || strValue[i] === "/") return false;
  }
  return byteLength(strValue) <= 128;
}

/** 正整数（1..kMaxCount）。 */
export function isPosCount(v: number | "" | null | undefined): v is number {
  return typeof v === "number" && Number.isSafeInteger(v) && v >= 1 && v <= kMaxCount;
}

export interface CreateTaskForm {
  task_id: string;
  scene_id: string;
  instruction: string;
  target_count: number | "";
  owner_id: string;
  reason: string;
}

/** 新建任务表单：逐字段校验，`fields` 的键与表单字段同名。 */
export function validateCreateTask(f: CreateTaskForm): { ok: boolean; fields: Record<string, string> } {
  const fields: Record<string, string> = {};
  if (!isCode(f.task_id.trim())) fields.task_id = "填写任务编号：不含空格与「/」，最长 128 字节。";
  if (!isCode(f.scene_id.trim())) fields.scene_id = "填写场景编号：不含空格与「/」，最长 128 字节。";
  if (f.instruction.trim() === "") fields.instruction = "指令必填：这是采集方要照着执行的真实指令。";
  else if (byteLength(f.instruction) > kMaxTextBytes) fields.instruction = `指令超过 ${kMaxTextBytes} 字节。`;
  if (!isPosCount(f.target_count)) fields.target_count = "目标合格数必须是正整数。";
  if (!isCode(f.owner_id.trim())) fields.owner_id = "填写负责人账号：不含空格与「/」。";
  if (f.reason.trim() === "") fields.reason = "来源说明必填：写明这是主动学习确认需求还是人工提出。";
  else if (byteLength(f.reason) > kMaxTextBytes) fields.reason = `来源说明超过 ${kMaxTextBytes} 字节。`;
  return { ok: Object.keys(fields).length === 0, fields };
}

/** 新建任务请求体：只发送人工字段，状态与版本由服务端管理。 */
export function buildCreateTaskBody(f: CreateTaskForm): Record<string, unknown> {
  return {
    task_id: f.task_id.trim(),
    scene_id: f.scene_id.trim(),
    instruction: f.instruction.trim(),
    target_count: Number(f.target_count),
    owner_id: f.owner_id.trim(),
    reason: f.reason.trim(),
  };
}

export interface AssignOrderForm {
  operator_id: string;
  robot_id: string;
  allocated_count: number | "";
  planned_start_at: string;
  planned_end_at: string;
}

/** RFC 3339 带时区（Z 或 ±hh:mm）；空串表示未知，显式不填。 */
const kTimestampRe = /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}(?::\d{2})?(?:\.\d+)?(?:Z|[+-]\d{2}:\d{2})$/;

export function validateAssignOrder(f: AssignOrderForm): { ok: boolean; fields: Record<string, string> } {
  const fields: Record<string, string> = {};
  if (!isCode(f.operator_id.trim())) fields.operator_id = "填写操作员账号：不含空格与「/」。";
  if (!isCode(f.robot_id.trim())) fields.robot_id = "填写机器人编号：不含空格与「/」。";
  if (!isPosCount(f.allocated_count)) fields.allocated_count = "分配数量必须是正整数。";
  if (f.planned_start_at.trim() !== "" && !kTimestampRe.test(f.planned_start_at.trim())) {
    fields.planned_start_at = "计划开始时间需带时区，例如 2026-10-16T13:00+08:00 或 ...Z。";
  }
  if (f.planned_end_at.trim() !== "" && !kTimestampRe.test(f.planned_end_at.trim())) {
    fields.planned_end_at = "计划结束时间需带时区，或留空表示未定。";
  }
  if (fields.planned_start_at === undefined && fields.planned_end_at === undefined &&
      f.planned_start_at.trim() !== "" && f.planned_end_at.trim() !== "" &&
      Date.parse(f.planned_end_at) <= Date.parse(f.planned_start_at)) {
    fields.planned_end_at = "计划结束时间必须晚于开始时间。";
  }
  return { ok: Object.keys(fields).length === 0, fields };
}

/** 分配执行单请求体：未知计划时间显式 null，不放设备预约占位。 */
export function buildAssignOrderBody(f: AssignOrderForm): Record<string, unknown> {
  return {
    operator_id: f.operator_id.trim(),
    robot_id: f.robot_id.trim(),
    allocated_count: Number(f.allocated_count),
    planned_start_at: f.planned_start_at.trim() === "" ? null : f.planned_start_at.trim(),
    planned_end_at: f.planned_end_at.trim() === "" ? null : f.planned_end_at.trim(),
  };
}

/** 固定引用解析：只接受服务端要求的五项，其余字段忽略。 */
export function parseArtifact(strRaw: string): { value?: FixedArtifact; error?: string } {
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
  if (!/^[a-f0-9]{32}$/.test(strPackage)) return { error: "package_id 必须是 32 位小写十六进制。" };
  if (nVersion === null || !Number.isInteger(nVersion) || nVersion < 1) return { error: "version 必须是正整数。" };
  if (!kHashRe.test(strManifest)) return { error: "manifest_digest 必须是 64 位小写十六进制。" };
  if (strPath === "" || byteLength(strPath) > kMaxTextBytes) return { error: "path 不能为空且不能超长。" };
  if (!kHashRe.test(strSha)) return { error: "sha256 必须是 64 位小写十六进制。" };
  return { value: { package_id: strPackage, version: nVersion, manifest_digest: strManifest, path: strPath, sha256: strSha } };
}

export interface RegisterEpisodeForm {
  execution_order_id: string;
  artifact_raw: string;
  reason: string;
}

export function validateRegisterEpisode(
  f: RegisterEpisodeForm,
  arrOrders: readonly string[],
): { ok: boolean; fields: Record<string, string>; artifact?: FixedArtifact } {
  const fields: Record<string, string> = {};
  if (!arrOrders.includes(f.execution_order_id)) fields.execution_order_id = "选择这张 episode 归属的执行单。";
  const parsed = parseArtifact(f.artifact_raw);
  if (parsed.value === undefined) fields.artifact_raw = `固定引用无效：${parsed.error ?? ""}`;
  return { ok: Object.keys(fields).length === 0, fields, artifact: parsed.value };
}

// ---- 状态与动作判据 ----

/** 状态版本以正整数读取；缺失时返回 null（不能拿 0 顶替）。 */
export function stateVersionOf(task: Pick<CollectionTaskDetail, "state_version"> | null): number | null {
  const n = num(task?.state_version);
  return n !== null && Number.isSafeInteger(n) && n >= 1 ? n : null;
}

/**
 * 动作可用性：任一动作都要求能力开启、写权限、已打开任务与可用的状态版本。
 *
 * - 刷新对齐设计 §7「验收查询与统计」：草稿还没有可核算的证据、已结项不应再改动计数快照，
 *   两者都不给刷新入口（结项时保存的计数才是该次结项依据）。
 */
export function actionGate(
  bEnabled: boolean,
  bCanWrite: boolean,
  optStateVersion: number | null,
  status: string,
): {
  confirm: boolean; assign: boolean; register: boolean; refresh: boolean;
  dispose: boolean; close: boolean; reopen: boolean;
  beginAcceptance: boolean; resume: boolean; cancel: boolean;
} {
  const bBase = bEnabled && bCanWrite && optStateVersion !== null;
  const bLive = status === "confirmed" || status === "in_progress";
  // 待验收仍可继续处理交付、转换、审核与结项；分配/签发交接/替换执行单要等返回进行中。
  const bAccepting = status === "pending_acceptance";
  return {
    confirm: bBase && status === "draft",
    assign: bBase && bLive,
    register: bBase && (bLive || bAccepting),
    refresh: bBase && (bLive || bAccepting),
    dispose: bBase && (status === "in_progress" || bAccepting || status === "completed"),
    close: bBase && (status === "in_progress" || bAccepting),
    reopen: bBase && status === "completed",
    beginAcceptance: bBase && status === "in_progress",
    resume: bBase && bAccepting,
    cancel: bBase && (status === "in_progress" || bAccepting),
  };
}

/** 是否展示达标提示：只读服务端 target_met，不按计数本地判定结项。 */
/** 观察时间提示：全量计数是某一时点的快照，不是实时值。 */
export function observationText(observedAt: string | null | undefined): string {
  if (!observedAt) return "尚无全量计数快照：先核对并刷新，页面不展示推算值。";
  return `计数为 ${formatTime(observedAt)} 的观察结果，不是实时值。`;
}

/**
 * 计数快照口径（区分「全量核验完成」「部分核验」「只有逐条登记」）。
 *
 * 服务端事实（engine_collection_tasks.cpp）：
 * - `observed_at` 是最近一次「刷新计数」的时间戳，**每次刷新都会写**，哪怕是指定了
 *   `unavailable` 条目的部分核验。
 * - `observation_complete` 指出那次刷新是否全部 episode 都核验通过；
 *   `observation_status` 为 `complete` / `partial`。
 * - 逐条登记 episode（/episodes）只更新该条目的计数，不推进 `observed_at`。
 *
 * 因此文案要先看 `observation_complete`：partial 时明确说明有未核验条目，不能暗示实时总数。
 *
 * @param task 任务详情（只读字段）。
 * @returns 完整的一句话说明，供计数区、详情头与结项确认共用。
 */
export function countsBasisText(
  task: {
    observed_at?: string | null;
    observation_complete?: boolean | null;
    observation_status?: string | null;
    episodes?: readonly CollectionEpisode[];
  } | null,
): string {
  if (task === null) return "尚无计数快照：核对后点「刷新计数」，页面不展示推算值。";
  const nEpisodes = task.episodes?.length ?? 0;
  const strObserved = task.observed_at ?? null;
  const bPartial = task.observation_complete === false || task.observation_status === "partial";
  if (strObserved === null || strObserved === undefined) {
    if (nEpisodes > 0) {
      return `尚未全量核验：以下仅为已逐条登记的 ${nEpisodes} 条 episode 结果，不能视为实时或完整计数。`;
    }
    return "尚无计数快照：核对后点「刷新计数」，页面不展示推算值。";
  }
  if (bPartial) {
    const nUnavailable = task.episodes?.filter((ep) => text(ep.observation_status) === "unavailable").length ?? 0;
    return `部分核验（${formatTime(strObserved)}）：${nUnavailable > 0 ? `有 ${nUnavailable} 条证据暂不可核验，` : ""}` +
      "以下计数含未核验条目，不等于实时总数。";
  }
  return `全量核验完成（${formatTime(strObserved)}）：以下为最近一次核验结果，不是实时值。`;
}

/** 逐 episode 证据核验状态 → 文案；缺失或未知时原样显示，不猜成已验证。 */
export function observationLabel(strStatus: string | null | undefined): string {
  const strValue = text(strStatus);
  if (strValue === "verified") return "已核验";
  if (strValue === "unavailable") return "暂不可核验";
  if (strValue === "") return "未核验";
  return strValue;
}

/**
 * 是否显示达标提示：`target_met` 由服务端按最近一次核验计算，只作提示。
 *
 * 达标不会自动结项（结项另有 target_not_met / evidence_unavailable 等校验），
 * 所以进行中达标时明确写「仍需人工结项」。
 */
export function targetMetText(task: Pick<CollectionTaskDetail, "target_met" | "status"> | null): string | null {
  if (task === null || task.target_met !== true) return null;
  if (task.status === "completed") return "已结项：结项时合格数达标，人工已确认。";
  return "最近一次核验合格数已达标；任务仍需人工核对并结项，达标不等于已完成。";
}

/** 是否达到目标（仅用于提示，不改变动作可用性，也不自动结项）。 */
export function countReachedTarget(counts: CollectionCounts | null | undefined): boolean {
  const nTarget = num(counts?.target_count);
  const nQualified = num(counts?.qualified_count);
  return nTarget !== null && nQualified !== null && nTarget > 0 && nQualified >= nTarget;
}

/** 逐 episode 结论的归并桶。 */
export type EpisodeBucket = "qualified" | "pending" | "rejected" | "excluded" | "unknown";

/** 把服务端结论归入固定桶；未知码单列，不并入任何已知结论。 */
export function bucketOf(qualification: string): EpisodeBucket {
  if (qualification === "qualified" || qualification === "pending" ||
      qualification === "rejected" || qualification === "excluded") {
    return qualification;
  }
  return "unknown";
}

export interface OrderEpisodeRollup {
  /** 该执行单名下的 episode 总数（含未完整交付）。 */
  total: number;
  delivered: number;
  pendingDelivery: number;
  qualified: number;
  pending: number;
  rejected: number;
  excluded: number;
  unknown: number;
}

/**
 * 按执行单汇总其 episode 的交付与结论。
 *
 * - 只按 `episode.execution_order_id` 精确匹配，没绑定执行单的 episode 不并入任何一单。
 * - 以已登记的 episode 为来源：这是「登记结果」视图，不能替代平台全量核算的 `counts`；
 *   两者口径不同，页面必须分开说明。
 * - `delivered` 取 episode 自身的交付事实（`delivered === true`）；`pendingDelivery` 是尚未完整交付的条数。
 *
 * @param episodes 任务下的全部 episode。
 * @param strOrderId 目标执行单编号。
 * @returns 该执行单的逐项汇总；没有对应 episode 时全为 0。
 */
export function rollupOrder(episodes: readonly CollectionEpisode[] | undefined, strOrderId: string): OrderEpisodeRollup {
  const arrMatch = (episodes ?? []).filter((ep) => text(ep.execution_order_id) === strOrderId);
  return summarizeEpisodes(arrMatch);
}

/** 直接汇总一组 episode（用于「未绑定执行单」等不按编号匹配的场景）。 */
export function summarizeEpisodes(arrEpisodes: readonly CollectionEpisode[]): OrderEpisodeRollup {
  const roll: OrderEpisodeRollup = {
    total: 0, delivered: 0, pendingDelivery: 0, qualified: 0, pending: 0, rejected: 0, excluded: 0, unknown: 0,
  };
  for (const ep of arrEpisodes) {
    roll.total += 1;
    if (ep.delivered === true) roll.delivered += 1;
    else roll.pendingDelivery += 1;
    roll[bucketOf(text(ep.qualification))] += 1;
  }
  return roll;
}

/** 按执行单分组的 episode 视图：保持任务给的单顺序，null 组收未绑定执行单的条目。 */
export interface EpisodeGroup {
  /** 执行单编号；`null` 表示未绑定任何执行单。 */
  executionOrderId: string | null;
  rollup: OrderEpisodeRollup;
  items: CollectionEpisode[];
}

/**
 * 把 episode 列表按执行单分组，供按单筛选查看。
 *
 * - 顺序：先按 `arrOrderIds` 给出的执行单顺序，最后是未绑定组。
 * - 未绑定组只在确实存在这类 episode 时出现，不伪造空组。
 *
 * @param episodes 任务下的全部 episode。
 * @param arrOrderIds 当前任务的执行单编号顺序。
 * @returns 分组数组（名称、汇总与条目）。
 */
export function groupEpisodesByOrder(
  episodes: readonly CollectionEpisode[] | undefined,
  arrOrderIds: readonly string[],
): EpisodeGroup[] {
  const mapItems = new Map<string | null, CollectionEpisode[]>();
  for (const strId of arrOrderIds) mapItems.set(strId, []);
  for (const ep of episodes ?? []) {
    const strOrder = text(ep.execution_order_id);
    const key: string | null = strOrder !== "" && arrOrderIds.includes(strOrder) ? strOrder : null;
    const arr = mapItems.get(key);
    if (arr !== undefined) arr.push(ep);
    else mapItems.set(key, [ep]);
  }
  const arrGroups: EpisodeGroup[] = [];
  for (const strId of arrOrderIds) {
    const items = mapItems.get(strId) ?? [];
    arrGroups.push({ executionOrderId: strId, rollup: rollupOrder(items, strId), items });
  }
  const arrOrphans = mapItems.get(null) ?? [];
  if (arrOrphans.length > 0) {
    arrGroups.push({ executionOrderId: null, rollup: summarizeEpisodes(arrOrphans), items: arrOrphans });
  }
  return arrGroups;
}

// ---- 写请求幂等 ----

/**
 * 意图幂等键：同一意图（路径 + 正文）复用同一个随机键，成功后由调用方释放。
 *
 * 与主动学习页同策略：网络失败重试不重复创建；改正文即新意图。
 *
 * @param mapKeys 意图 → 键的缓存（页面用 useRef 持有，切换项目时清空）。
 * @param strPath 写入路径。
 * @param jsBody 请求体。
 * @param fnNewKey 生成新键（生产为 crypto.randomUUID）。
 * @returns 该意图的幂等键。
 */
export function intentKey(
  mapKeys: Map<string, string>,
  strPath: string,
  jsBody: unknown,
  fnNewKey: () => string,
): { key: string; fingerprint: string } {
  const fingerprint = `${strPath}|${JSON.stringify(jsBody)}`;
  let key = mapKeys.get(fingerprint);
  if (key === undefined) {
    key = fnNewKey();
    mapKeys.set(fingerprint, key);
  }
  return { key, fingerprint };
}
