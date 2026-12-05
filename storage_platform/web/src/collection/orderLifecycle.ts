/**
 * 执行单生命周期（Phase 2B）的纯逻辑：
 * - `GET /v1/collection-tasks/{id}/orders/{order_id}/revisions` 的替换链解析；
 * - 替换执行单、取消请求、取消确认的请求体与校验；
 * - 真实 `cancel_received` 回执事件的可用性判定（旧回执缺 `cancel_request_id` 不可确认）。
 *
 * 边界：
 * - 替换/取消只改变平台记录；取消确认不是机器人停止证明。
 * - 旧执行单仍按精确 pin 展示与处置；不伪造自动补全或“已停止”状态。
 */

import {
  type FixedRef, byteLength, isCode, isPosCount, kMaxTextBytes, num, obj,
  orderStatusLabel, text,
} from "./model";
import { readFixedRef } from "./revisions";
import type { ReturnExecutionEvent, ReturnReceipt } from "./handover";
import { isTransferId } from "./transferId";

export { defaultTransferId as defaultCancelRequestId, isTransferId, reuseOrNewTransferId as reuseOrNewCancelRequestId } from "./transferId";

/** 执行单身份：与后端 validateId/ctIsTaskId 同为 32 位小写十六进制。 */
export function isOrderId(v: unknown): v is string {
  return typeof v === "string" && /^[a-f0-9]{32}$/.test(v);
}

const kTimestampRe = /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}(?::\d{2})?(?:\.\d+)?(?:Z|[+-]\d{2}:\d{2})$/;

/** 取消状态 → 文案；`requested` 且缺 request_id 时明确不能确认。 */
export const kCancelStatusText: Record<string, string> = {
  none: "无取消请求",
  requested: "待确认取消",
  confirmed: "取消已确认",
};

export function cancelStatusLabel(strStatus: string, strRequestId?: string): string {
  if (strStatus === "") return "取消状态未知";
  if (strStatus === "requested" && (strRequestId ?? "").trim() === "") {
    return "待确认取消（缺少 request_id，不能确认）";
  }
  return kCancelStatusText[strStatus] ?? strStatus;
}

export function cancelStatusTone(strStatus: string): "gray" | "blue" | "orange" | "green" | "red" {
  if (strStatus === "requested") return "orange";
  if (strStatus === "confirmed") return "blue";
  return "gray";
}

/** 生命周期表里的执行单状态：优先表达取消状态，避免 confirmed 取消被显示成待确认。 */
export function orderLifecycleStatusLabel(item: Pick<OrderRevisionItem, "status" | "disposition" | "cancel_status" | "cancel_request_id">): string {
  if (item.cancel_status === "confirmed" || item.disposition === "cancel_confirmed") return "取消已确认";
  if (item.cancel_status === "requested") return cancelStatusLabel(item.cancel_status, item.cancel_request_id);
  return orderStatusLabel(item.status);
}

export function orderLifecycleStatusTone(item: Pick<OrderRevisionItem, "status" | "disposition" | "cancel_status">): "gray" | "blue" | "orange" | "green" | "red" {
  if (item.cancel_status === "confirmed" || item.disposition === "cancel_confirmed") return "blue";
  if (item.cancel_status === "requested") return "orange";
  return item.status === "open" ? "blue" : "gray";
}

/**
 * 执行单自身状态（与取消状态分开显示）。
 *
 * - `cancelled` + `cancel_confirmed` 是已确认取消后的执行单状态，显示“已取消”；
 * - 旧人工 `cancel_unconfirmed` 仍是“待确认取消”；
 * - 取消请求/确认作为独立徽标，不能覆盖 closed/open 的真实状态。
 */
export function orderBaseStatusLabel(item: Pick<OrderRevisionItem, "status" | "disposition">): string {
  if (item.status === "cancelled" && item.disposition === "cancel_confirmed") return "已取消";
  return orderStatusLabel(item.status);
}

export function orderBaseStatusTone(item: Pick<OrderRevisionItem, "status" | "disposition">): "gray" | "blue" | "orange" | "green" | "red" {
  if (item.status === "open") return "blue";
  if (item.status === "cancelled" && item.disposition !== "cancel_confirmed") return "orange";
  return "gray";
}

/** 替换链中的一张执行单（服务端 `order-revision-list` 条目）。 */
export interface OrderRevisionItem {
  execution_order_id: string;
  ref: FixedRef | null;
  task_revision: number | null;
  status: string;
  /** 是否已被后续替换单取代；真实旧状态仍保留。 */
  superseded: boolean;
  cancel_status: string;
  cancel_request_id: string;
  operator_id: string;
  robot_id: string;
  allocated_count: number | null;
  planned_start_at: string;
  planned_end_at: string;
  created_at: string;
  supersedes: FixedRef | null;
  supersedes_order_id: string;
  change_reason: string;
  /** 旧处置字段（手工 reported_done / cancel_unconfirmed / cancel_confirmed）。 */
  disposition: string;
  state_version: number | null;
  /** 可选的平台观察/执行方报告事实；缺失为 null，不推算现场工作。 */
  observed_attempt_count: number | null;
  reported_attempt_count: number | null;
  reported_saved_count: number | null;
  coverage: string;
  reported_at: string;
  report_record_id: string;
  remaining_allocated_count: number | null;
}

/** `GET .../orders/{order_id}/revisions` 的形状。 */
export interface OrderRevisionList {
  collection_task_id: string;
  execution_order_id: string;
  items: OrderRevisionItem[];
}

/** 读单张执行单；字段缺失安全，不伪造取消/替换状态。 */
export function readOrderRevisionItem(rawItem: unknown): OrderRevisionItem {
  const js = obj(rawItem);
  const nRevision = num(js.task_revision);
  const nStateVersion = num(js.state_version);
  const nAllocated = num(js.allocated_count);
  const nObserved = num(js.observed_attempt_count);
  const nReported = num(js.reported_attempt_count);
  const nReportedSaved = num(js.reported_saved_count);
  const nRemaining = num(js.remaining_allocated_count);
  return {
    execution_order_id: text(js.execution_order_id),
    ref: readFixedRef(js.ref),
    task_revision: nRevision !== null && Number.isSafeInteger(nRevision) && nRevision >= 1 ? nRevision : null,
    status: text(js.status),
    superseded: js.superseded === true,
    cancel_status: text(js.cancel_status),
    cancel_request_id: text(js.cancel_request_id),
    operator_id: text(js.operator_id),
    robot_id: text(js.robot_id),
    allocated_count: nAllocated !== null && nAllocated >= 0 ? nAllocated : null,
    planned_start_at: text(js.planned_start_at),
    planned_end_at: text(js.planned_end_at),
    created_at: text(js.created_at),
    supersedes: readFixedRef(js.supersedes),
    supersedes_order_id: text(js.supersedes_order_id),
    change_reason: text(js.change_reason),
    disposition: text(js.disposition),
    state_version: nStateVersion !== null && Number.isSafeInteger(nStateVersion) && nStateVersion >= 1 ? nStateVersion : null,
    observed_attempt_count: nObserved !== null && Number.isSafeInteger(nObserved) && nObserved >= 0 ? nObserved : null,
    reported_attempt_count: nReported !== null && Number.isSafeInteger(nReported) && nReported >= 0 ? nReported : null,
    reported_saved_count: nReportedSaved !== null && Number.isSafeInteger(nReportedSaved) && nReportedSaved >= 0 ? nReportedSaved : null,
    coverage: text(js.coverage),
    reported_at: text(js.reported_at),
    report_record_id: text(js.report_record_id),
    remaining_allocated_count: nRemaining !== null && Number.isSafeInteger(nRemaining) && nRemaining >= 0 ? nRemaining : null,
  };
}

/** 读替换链；保留服务端顺序（通常 oldest → newest）。 */
export function readOrderRevisionList(v: unknown): OrderRevisionList {
  const js = obj(v);
  const arrRaw = Array.isArray(js.items) ? js.items : [];
  return {
    collection_task_id: text(js.collection_task_id),
    execution_order_id: text(js.execution_order_id),
    items: arrRaw.map(readOrderRevisionItem).filter((item) => item.execution_order_id !== ""),
  };
}

/**
 * 旧迁移单的已知“未确认取消”组合：执行单已标记 cancelled，但处置仍是
 * cancel_unconfirmed。它既不是可派单的 open，也不是已确认取消；允许继续补登记
 * 取消请求，等执行方 cancel_received 后再确认。
 */
export function isLegacyUnconfirmedCancellation(
  item: Pick<OrderRevisionItem, "status" | "disposition"> | null | undefined,
): boolean {
  return item !== null && item !== undefined &&
    item.status === "cancelled" && item.disposition === "cancel_unconfirmed";
}

/** 未确认取消的迁移旧单继续登记请求时的固定说明；不声称设备已停止。 */
export const kLegacyCancelContinuationNotice =
  "该旧单处于未确认取消（cancelled + cancel_unconfirmed）；这里继续补登记取消请求，" +
  "等待执行方 cancel_received 回执，不代表机器人已停止，也不是取消已确认。";

export interface CancelRequestGate {
  allowed: boolean;
  /** 该单是迁移遗留的未确认取消，本次是继续补登记请求。 */
  continuation: boolean;
  /** 不允许时的简短原因；允许时为空串。 */
  reason: string;
}

/**
 * 取消请求闸门：只允许 `open` 或已知迁移组合
 * `cancelled + cancel_unconfirmed`，且两者都必须 `cancel_status=none`、
 * 已有精确固定引用，并处于可写状态。已确认取消、其他 closed 单一律不允许。
 *
 * 调用方仍必须使用该条目自己的固定引用提交；本函数不生成或改写 pin。
 */
export function cancelRequestGate(
  item: Pick<OrderRevisionItem, "status" | "disposition" | "cancel_status" | "ref"> | null | undefined,
  bWrite: boolean,
): CancelRequestGate {
  if (!bWrite) return { allowed: false, continuation: false, reason: "当前不可写。" };
  if (item === null || item === undefined) {
    return { allowed: false, continuation: false, reason: "未选择执行单。" };
  }
  if (item.ref === null || item.ref === undefined) {
    return { allowed: false, continuation: false, reason: "缺少执行单固定引用。" };
  }
  if (item.cancel_status !== "none") {
    return {
      allowed: false,
      continuation: false,
      reason: item.cancel_status === "requested"
        ? "该单已有取消请求，等待确认。"
        : item.cancel_status === "confirmed"
          ? "该单取消已确认，不能重复请求。"
          : "取消状态未知，不能登记请求。",
    };
  }
  if (item.status === "open") {
    return { allowed: true, continuation: false, reason: "" };
  }
  if (isLegacyUnconfirmedCancellation(item)) {
    return { allowed: true, continuation: true, reason: "" };
  }
  if (item.status === "cancelled" && item.disposition === "cancel_confirmed") {
    return { allowed: false, continuation: false, reason: "该单取消已确认，不能重复请求。" };
  }
  return {
    allowed: false,
    continuation: false,
    reason: "只有开放式执行单或未确认取消的迁移旧单可以登记取消请求。",
  };
}

// ---- 替换执行单 ----

export interface OrderReviseForm {
  operator_id: string;
  robot_id: string;
  allocated_count: number | "";
  planned_start_at: string;
  planned_end_at: string;
  reason: string;
}

/** 从真实旧执行单预填替换表单；用户可以逐项修改，仍必须显式确认。 */
export function orderReviseFormFrom(item: OrderRevisionItem): OrderReviseForm {
  return {
    operator_id: item.operator_id,
    robot_id: item.robot_id,
    allocated_count: item.allocated_count ?? "",
    planned_start_at: item.planned_start_at,
    planned_end_at: item.planned_end_at,
    reason: "",
  };
}

export function validateOrderReviseForm(f: OrderReviseForm): { ok: boolean; fields: Record<string, string> } {
  const fields: Record<string, string> = {};
  if (!isCode(f.operator_id.trim())) fields.operator_id = "填写操作员账号：不含空格与「/」。";
  if (!isCode(f.robot_id.trim())) fields.robot_id = "填写机器人编号：不含空格与「/」。";
  if (!isPosCount(f.allocated_count)) fields.allocated_count = "分配数量必须是正整数。";
  if (f.planned_start_at.trim() !== "" && !kTimestampRe.test(f.planned_start_at.trim())) {
    fields.planned_start_at = "计划开始需带时区，例如 2026-10-16T13:00+08:00 或 ...Z。";
  }
  if (f.planned_end_at.trim() !== "" && !kTimestampRe.test(f.planned_end_at.trim())) {
    fields.planned_end_at = "计划结束需带时区，或留空表示未定。";
  }
  if (fields.planned_start_at === undefined && fields.planned_end_at === undefined &&
      f.planned_start_at.trim() !== "" && f.planned_end_at.trim() !== "" &&
      Date.parse(f.planned_end_at) <= Date.parse(f.planned_start_at)) {
    fields.planned_end_at = "计划结束时间必须晚于开始时间。";
  }
  if (f.reason.trim() === "") fields.reason = "填写替换原因。";
  else if (byteLength(f.reason) > kMaxTextBytes) fields.reason = `替换原因超过 ${kMaxTextBytes} 字节。`;
  return { ok: Object.keys(fields).length === 0, fields };
}

/** `POST .../orders/{order_id}/revisions` 的请求体；执行单身份只走路径。 */
export interface OrderReviseInput {
  expected_state_version: number;
  execution_order_ref: FixedRef;
  operator_id: string;
  robot_id: string;
  allocated_count: number;
  planned_start_at?: string;
  planned_end_at?: string;
  reason: string;
}

export function buildOrderReviseBody(ref: FixedRef, f: OrderReviseForm,
                                    nStateVersion: number): OrderReviseInput {
  const jsOut: OrderReviseInput = {
    expected_state_version: nStateVersion,
    execution_order_ref: ref,
    operator_id: f.operator_id.trim(),
    robot_id: f.robot_id.trim(),
    allocated_count: Number(f.allocated_count),
    reason: f.reason.trim(),
  };
  if (f.planned_start_at.trim() !== "") jsOut.planned_start_at = f.planned_start_at.trim();
  if (f.planned_end_at.trim() !== "") jsOut.planned_end_at = f.planned_end_at.trim();
  return jsOut;
}

// ---- 取消请求 ----

export interface CancelRequestForm {
  request_id: string;
  reason: string;
}

export function emptyCancelRequestForm(strRequestId: string): CancelRequestForm {
  return { request_id: strRequestId, reason: "" };
}

export function validateCancelRequestForm(f: CancelRequestForm): { ok: boolean; fields: Record<string, string> } {
  const fields: Record<string, string> = {};
  if (!isTransferId(f.request_id.trim())) {
    fields.request_id = "request_id 需为 1–64 位字母、数字、- 或 _，且以字母或数字开头。";
  }
  if (f.reason.trim() === "") fields.reason = "填写取消请求原因。";
  else if (byteLength(f.reason) > kMaxTextBytes) fields.reason = `取消原因超过 ${kMaxTextBytes} 字节。`;
  return { ok: Object.keys(fields).length === 0, fields };
}

export interface CancelRequestInput {
  expected_state_version: number;
  execution_order_ref: FixedRef;
  request_id: string;
  reason: string;
}

export function buildCancelRequestBody(ref: FixedRef, f: CancelRequestForm,
                                      nStateVersion: number): CancelRequestInput {
  return {
    expected_state_version: nStateVersion,
    execution_order_ref: ref,
    request_id: f.request_id.trim(),
    reason: f.reason.trim(),
  };
}

// ---- 取消确认 ----

export interface CancelConfirmForm {
  cancel_record_id: string;
  producer_component: string;
  producer_version: string;
  occurred_at: string;
  reason: string;
}

export function emptyCancelConfirmForm(): CancelConfirmForm {
  return {
    cancel_record_id: "",
    producer_component: "",
    producer_version: "",
    occurred_at: "",
    reason: "",
  };
}

/** 只从真实回执事件填入；字段缺失保持空，不猜。 */
export function cancelConfirmFormFromEvent(event: ReturnExecutionEvent): CancelConfirmForm {
  return {
    cancel_record_id: event.recordId,
    producer_component: event.producerComponent,
    producer_version: event.producerVersion,
    occurred_at: event.at,
    reason: "",
  };
}

export function validateCancelConfirmForm(f: CancelConfirmForm): { ok: boolean; fields: Record<string, string> } {
  const fields: Record<string, string> = {};
  if (f.cancel_record_id.trim() === "") fields.cancel_record_id = "填写取消回执的 record_id。";
  else if (byteLength(f.cancel_record_id) > 256) fields.cancel_record_id = "record_id 超过 256 字节。";
  if (f.producer_component.trim() === "") fields.producer_component = "填写上报组件。";
  else if (byteLength(f.producer_component) > 128) fields.producer_component = "组件名超过 128 字节。";
  if (f.producer_version.trim() === "") fields.producer_version = "填写组件版本。";
  else if (byteLength(f.producer_version) > 64) fields.producer_version = "组件版本超过 64 字节。";
  if (!kTimestampRe.test(f.occurred_at.trim())) {
    fields.occurred_at = "发生时间需带时区，例如 2026-10-16T13:00+08:00 或 ...Z。";
  }
  if (f.reason.trim() === "") fields.reason = "填写取消确认原因。";
  else if (byteLength(f.reason) > kMaxTextBytes) fields.reason = `确认原因超过 ${kMaxTextBytes} 字节。`;
  return { ok: Object.keys(fields).length === 0, fields };
}

export interface CancelConfirmInput {
  expected_state_version: number;
  execution_order_ref: FixedRef;
  request_id: string;
  cancel_record_id: string;
  producer: { component: string; version: string };
  occurred_at: string;
  reason: string;
}

export function buildCancelConfirmBody(ref: FixedRef, strRequestId: string,
                                       f: CancelConfirmForm,
                                       nStateVersion: number): CancelConfirmInput {
  return {
    expected_state_version: nStateVersion,
    execution_order_ref: ref,
    request_id: strRequestId.trim(),
    cancel_record_id: f.cancel_record_id.trim(),
    producer: {
      component: f.producer_component.trim(),
      version: f.producer_version.trim(),
    },
    occurred_at: f.occurred_at.trim(),
    reason: f.reason.trim(),
  };
}

/** 真实回执里的 cancel_received 事件；只有持久化且字段齐全的事件可选。 */
export interface CancelReceivedChoice {
  event: ReturnExecutionEvent;
  requestId: string;
  usable: boolean;
  reason: string;
}

/**
 * 从返回回执中提取 cancel_received 事件。
 *
 * 旧回执缺少 `cancel_request_id`、组件/时间或事件未持久化时标记为不可用；
 * 页面只能展示这些真实条目，不生成候选或自动补全。
 */
export function cancelReceivedChoices(receipt: ReturnReceipt | null): CancelReceivedChoice[] {
  if (receipt === null) return [];
  return receipt.executionEvents
    .filter((event) => event.kind === "cancel_received")
    .map((event) => {
      let strReason = "";
      if (event.cancelRequestId === "") strReason = "缺少 cancel_request_id（旧回执不能确认）";
      else if (event.recordId === "") strReason = "缺少 record_id";
      else if (event.at === "") strReason = "缺少 occurred_at";
      else if (event.producerComponent === "" || event.producerVersion === "") strReason = "缺少 producer";
      else if (event.status !== "" && event.status !== "accepted" && event.status !== "already_received") {
        strReason = `事件状态为 ${event.status}，未持久化为可用回执`;
      }
      return {
        event,
        requestId: event.cancelRequestId,
        usable: strReason === "",
        reason: strReason,
      };
    });
}
