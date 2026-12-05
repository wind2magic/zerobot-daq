/**
 * 采集任务修订（immutable revision）的纯逻辑：修订单解析、状态文案与起草表单。
 *
 * 契约（Phase 2A）：
 * - `GET /v1/collection-tasks/{id}?revision=N` 返回该精确修订的只读详情；
 * - `GET /v1/collection-tasks/{id}/revisions` 返回 `{active_revision, items}`；
 * - `POST .../revisions` 以 `{expected_state_version, reason, 任意子集字段}` 起草新修订；
 * - `POST .../revisions/{n}/activate|discard` 以 `{expected_state_version, reason}` 显式处置草稿。
 *
 * 页面约束：
 * - 新修订草稿只填写本次要改的字段；**不**从当前版本复制任何数量（尤其是 target_count）。
 * - 修订只改变任务要求，不会自动结项、不会停止设备，也不撤销已登记数据。
 */

import {
  type FixedRef, byteLength, isCode, isPosCount, kMaxTextBytes, num, obj, text,
} from "./model";

/** 修订列表中的一项；`ref` 仅在服务端已冻结该版本时存在。 */
export interface CollectionRevisionItem {
  revision: number;
  status: string;
  ref: FixedRef | null;
  change_reason: string;
}

/** `GET /v1/collection-tasks/{id}/revisions` 的形状。 */
export interface CollectionRevisionList {
  active_revision: number | null;
  items: CollectionRevisionItem[];
}

/** 修订状态 → 文案；未知码原样显示，不猜成当前版本。 */
export const kRevisionStatusText: Record<string, string> = {
  draft: "草稿",
  active: "当前版本",
  confirmed: "已确认",
  superseded: "已被替代",
  discarded: "已丢弃",
};

/** 修订状态 → 徽标色调；未知保持灰色。 */
export function revisionStatusLabel(strStatus: string): string {
  if (strStatus === "") return "状态未知";
  return kRevisionStatusText[strStatus] ?? strStatus;
}

export function revisionStatusTone(strStatus: string): "gray" | "blue" | "orange" | "green" | "red" {
  if (strStatus === "active") return "green";
  if (strStatus === "confirmed") return "blue";
  if (strStatus === "draft") return "orange";
  if (strStatus === "discarded") return "red";
  return "gray";
}

/** 修订原因文案：服务端初始版本用 `initial`，其余原样显示。 */
export function revisionChangeReasonText(strReason: string): string {
  if (strReason === "initial") return "初始版本";
  return strReason;
}

/** 只读取服务端固定引用；字段不全时返回 null，不伪造。 */
export function readFixedRef(v: unknown): FixedRef | null {
  const js = obj(v);
  const strTaskId = text(js.collection_task_id);
  const strOrderId = text(js.execution_order_id);
  const nRevision = num(js.revision);
  const strSha = text(js.sha256);
  if (strTaskId === "" && strOrderId === "") return null;
  if (nRevision === null || !Number.isSafeInteger(nRevision) || nRevision < 1) return null;
  if (!/^[0-9a-f]{64}$/.test(strSha)) return null;
  const jsOut: FixedRef = { revision: nRevision, sha256: strSha };
  if (strTaskId !== "") jsOut.collection_task_id = strTaskId;
  else jsOut.execution_order_id = strOrderId;
  return jsOut;
}

/**
 * 读修订列表；字段缺失/非法条目安全丢弃，绝不抛错。
 *
 * @param v 服务端 `/revisions` 响应。
 * @returns 按 revision 升序的列表；`active_revision` 缺失时为 null。
 */
export function readRevisionList(v: unknown): CollectionRevisionList {
  const js = obj(v);
  const nActive = num(js.active_revision);
  const arrRaw = Array.isArray(js.items) ? js.items : [];
  const items: CollectionRevisionItem[] = [];
  for (const rawItem of arrRaw) {
    const jsItem = obj(rawItem);
    const nRevision = num(jsItem.revision);
    if (nRevision === null || !Number.isSafeInteger(nRevision) || nRevision < 1) continue;
    items.push({
      revision: nRevision,
      status: text(jsItem.status),
      ref: readFixedRef(jsItem.ref),
      change_reason: text(jsItem.change_reason),
    });
  }
  items.sort((a, b) => a.revision - b.revision);
  return {
    active_revision: nActive !== null && Number.isSafeInteger(nActive) && nActive >= 1 ? nActive : null,
    items,
  };
}

/** 起草修订表单：所有字段初始为空，**不从当前版本复制数量或正文**。 */
export interface RevisionDraftForm {
  task_id: string;
  scene_id: string;
  instruction: string;
  target_count: number | "";
  owner_id: string;
  reason: string;
}

/** 空修订草稿；`target_count` 明确为空，而不是当前目标值。 */
export function emptyRevisionDraft(): RevisionDraftForm {
  return { task_id: "", scene_id: "", instruction: "", target_count: "", owner_id: "", reason: "" };
}

/** 至少填写一个要求字段（reason 只说明为什么改，不是要求字段本身）。 */
function hasRevisionField(f: RevisionDraftForm): boolean {
  return f.task_id.trim() !== "" || f.scene_id.trim() !== "" || f.instruction.trim() !== "" ||
    f.target_count !== "" || f.owner_id.trim() !== "";
}

/**
 * 校验修订草稿。
 *
 * @returns `fields` 的键与表单字段同名；`_form` 表示至少要改一个要求字段。
 */
export function validateRevisionDraft(f: RevisionDraftForm): { ok: boolean; fields: Record<string, string> } {
  const fields: Record<string, string> = {};
  const strReason = f.reason.trim();
  if (strReason === "") fields.reason = "填写修订原因：说明为什么需要新版本。";
  else if (byteLength(strReason) > kMaxTextBytes) fields.reason = `修订原因超过 ${kMaxTextBytes} 字节。`;
  if (!hasRevisionField(f)) {
    fields._form = "至少填写一个要修改的要求字段（任务/场景/指令/目标/负责人）；不会从旧版本自动复制数量。";
  }
  if (f.task_id !== "" && !isCode(f.task_id.trim())) fields.task_id = "任务编号不含空格与「/」，最长 128 字节。";
  if (f.scene_id !== "" && !isCode(f.scene_id.trim())) fields.scene_id = "场景编号不含空格与「/」，最长 128 字节。";
  if (f.owner_id !== "" && !isCode(f.owner_id.trim())) fields.owner_id = "负责人账号不含空格与「/」。";
  if (f.instruction !== "") {
    if (f.instruction.trim() === "") fields.instruction = "指令不能只包含空白。";
    else if (byteLength(f.instruction) > kMaxTextBytes) fields.instruction = `指令超过 ${kMaxTextBytes} 字节。`;
  }
  if (f.target_count !== "" && !isPosCount(f.target_count)) fields.target_count = "目标合格数必须是正整数。";
  return { ok: Object.keys(fields).length === 0, fields };
}

/** `POST .../revisions` 的请求体；只包含本次实际填写的字段。 */
export interface RevisionWriteInput {
  expected_state_version: number;
  reason: string;
  task_id?: string;
  scene_id?: string;
  instruction?: string;
  target_count?: number;
  owner_id?: string;
}

/**
 * 组装修订请求体：空字段不提交（any subset），数量只在用户实际填写时出现。
 *
 * @param f 表单。
 * @param nStateVersion 当前活动任务的状态版本（CAS 前置条件）。
 * @returns 服务端请求体。
 */
export function buildRevisionBody(f: RevisionDraftForm, nStateVersion: number): RevisionWriteInput {
  const jsOut: RevisionWriteInput = {
    expected_state_version: nStateVersion,
    reason: f.reason.trim(),
  };
  if (f.task_id.trim() !== "") jsOut.task_id = f.task_id.trim();
  if (f.scene_id.trim() !== "") jsOut.scene_id = f.scene_id.trim();
  if (f.instruction.trim() !== "") jsOut.instruction = f.instruction.trim();
  if (f.target_count !== "") jsOut.target_count = Number(f.target_count);
  if (f.owner_id.trim() !== "") jsOut.owner_id = f.owner_id.trim();
  return jsOut;
}

/** `POST .../revisions/{n}/activate|discard` 的请求体。 */
export interface RevisionActionInput {
  expected_state_version: number;
  reason: string;
}

/** 结项证据导出的 closure_id 形状（与引擎生成的 32 位小写十六进制一致）。 */
export function isClosureId(v: unknown): v is string {
  return typeof v === "string" && /^[a-f0-9]{32}$/.test(v);
}
