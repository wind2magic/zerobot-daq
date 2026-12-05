/**
 * 采集任务归属差异（Phase 4/5）的纯逻辑：
 * - 只读 difference event / 分页水位的安全解析；
 * - registered episode pin / receipt item subject 构造与校验；
 * - hold / no_credit 审计请求体（`assignment-differences`）；
 * - `attribution_resolve_enabled` 开启时组装 `attribution-corrections`：
 *   resolve 三枚固定引用全部必填（原始任务/原始执行单/当前生效修订）；
 *   已 resolved 覆盖的 hold/no_credit 用最新覆盖记录作为 predecessor；
 *   本模块不生成 actual、资格结论、计数覆盖或自填 support pin。
 *
 * 边界：
 * - `affects_counts` 只按服务端原值展示，不由页面推断；
 * - 页面不声称 qualification/credit，也不把差异记录当作补派/改派建议；
 * - 分页水位不一致时必须重新读取第一页，不能把旧页拼进新 scope。
 */

import { type FixedRef, byteLength, kMaxTextBytes, num, obj, text } from "./model";
import { readFixedRef } from "./revisions";
import { isTransferId } from "./transferId";

/** 归属 record_id：1–128 位字母、数字、`-`、`_`、`.` 或 `:`。 */
export function isAttributionRecordId(v: unknown): v is string {
  if (typeof v !== "string" || v === "" || v.length > 128) return false;
  for (let i = 0; i < v.length; i += 1) {
    const ch = v[i];
    const bAlnum = (ch >= "0" && ch <= "9") || (ch >= "A" && ch <= "Z") || (ch >= "a" && ch <= "z");
    if (!bAlnum && ch !== "-" && ch !== "_" && ch !== "." && ch !== ":") return false;
  }
  return true;
}

function isSha256(v: unknown): v is string {
  return typeof v === "string" && /^[0-9a-f]{64}$/.test(v);
}

function isEpisodeId(v: unknown): v is string {
  if (typeof v !== "string" || v === "" || byteLength(v) > 512) return false;
  for (let i = 0; i < v.length; i += 1) {
    const nCode = v.charCodeAt(i);
    if (nCode < 0x20 || nCode === 0x7f) return false;
  }
  return true;
}

function isTaskId(v: string): boolean {
  return /^[0-9a-f]{32}$/.test(v);
}

function isOrderId(v: string): boolean {
  return /^[0-9a-f]{32}$/.test(v);
}

/**
 * 只读取服务端不可变 GET 返回的任务固定引用。
 *
 * 不接受调用方自填摘要或另一种身份字段：resolve/credit 引用必须逐字段来自
 * `/revisions` 或 `GET ...?revision=N`，页面只负责选择，不构造。
 */
export function readExactTaskRef(v: unknown): FixedRef | null {
  const ref = readFixedRef(v);
  if (ref === null) return null;
  const strTaskId = text(ref.collection_task_id);
  const strOrderId = text(ref.execution_order_id);
  if (!isTaskId(strTaskId) || strOrderId !== "") return null;
  return { collection_task_id: strTaskId, revision: ref.revision, sha256: ref.sha256 };
}

/** 只读取服务端不可变 GET 返回的执行单固定引用；不接受任务引用或自填摘要。 */
export function readExactOrderRef(v: unknown): FixedRef | null {
  const ref = readFixedRef(v);
  if (ref === null) return null;
  const strTaskId = text(ref.collection_task_id);
  const strOrderId = text(ref.execution_order_id);
  if (!isOrderId(strOrderId) || strTaskId !== "") return null;
  return { execution_order_id: strOrderId, revision: ref.revision, sha256: ref.sha256 };
}

export function isExactTaskRef(v: unknown): v is FixedRef {
  return readExactTaskRef(v) !== null;
}

export function isExactOrderRef(v: unknown): v is FixedRef {
  return readExactOrderRef(v) !== null;
}

/** 不可变 subject；两种 kind 的字段互斥。 */
export interface AttributionSubject {
  kind: string;
  episode_id: string;
  source_group_id: string;
  transfer_id: string;
  item_sha256: string;
}

export function readAttributionSubject(v: unknown): AttributionSubject | null {
  const js = obj(v);
  const strKind = text(js.kind);
  if (strKind !== "registered_episode_pin" && strKind !== "receipt_item") return null;
  return {
    kind: strKind,
    episode_id: text(js.episode_id),
    source_group_id: text(js.source_group_id),
    transfer_id: text(js.transfer_id),
    item_sha256: text(js.item_sha256),
  };
}

/** 人工评审：history 可能含 resolve/credit；本页只在能力开启时创建 resolve。 */
export interface AttributionReview {
  decision: string;
  reason: string;
  resolved_task_ref: FixedRef | null;
  resolved_order_ref: FixedRef | null;
  credit_task_ref: FixedRef | null;
}

export function readAttributionReview(v: unknown): AttributionReview {
  const js = obj(v);
  return {
    decision: text(js.decision),
    reason: text(js.reason),
    resolved_task_ref: readExactTaskRef(js.resolved_task_ref),
    resolved_order_ref: readExactOrderRef(js.resolved_order_ref),
    credit_task_ref: readExactTaskRef(js.credit_task_ref),
  };
}

/** 一条 append-only 差异事件；`raw` 保留原始审计字段。 */
export interface AssignmentDifference {
  record_id: string;
  episode_id: string;
  supersedes_record_id: string;
  content_sha256: string;
  actor: string;
  decided_at: string;
  subject: AttributionSubject | null;
  review: AttributionReview;
  raw: Record<string, unknown>;
}

export function readAssignmentDifference(v: unknown): AssignmentDifference | null {
  const js = obj(v);
  const strRecordId = text(js.record_id);
  if (!isAttributionRecordId(strRecordId)) return null;
  return {
    record_id: strRecordId,
    episode_id: text(js.episode_id),
    supersedes_record_id: text(js.supersedes_record_id),
    content_sha256: text(js.content_sha256),
    actor: text(js.actor),
    decided_at: text(js.decided_at),
    subject: readAttributionSubject(js.subject),
    review: readAttributionReview(js.review),
    raw: js,
  };
}

/** GET/POST 分页响应；watermark 只是本次读取复核水位，不是快照一致性证明。 */
export interface AssignmentDifferencePage {
  items: AssignmentDifference[];
  next_cursor: string;
  has_more: boolean;
  authoritative_watermark: string;
  issuer: string;
  raw: Record<string, unknown>;
}

export function readAssignmentDifferencePage(v: unknown): AssignmentDifferencePage {
  const js = obj(v);
  const arrRaw = Array.isArray(js.items) ? js.items : [];
  const arrItems: AssignmentDifference[] = [];
  for (const rawItem of arrRaw) {
    const item = readAssignmentDifference(rawItem);
    if (item !== null) arrItems.push(item);
  }
  const nWatermark = num(js.authoritative_watermark);
  return {
    items: arrItems,
    next_cursor: text(js.next_cursor),
    has_more: js.has_more === true,
    authoritative_watermark: text(js.authoritative_watermark) ||
      (nWatermark !== null ? String(nWatermark) : ""),
    issuer: text(js.issuer),
    raw: js,
  };
}

/** POST 响应；`affects_counts` 缺失为 null，原样展示，不推断。 */
export interface RecordDifferenceResponse {
  status: string;
  event: AssignmentDifference | null;
  state_version: number | null;
  affects_counts: boolean | null;
  raw: Record<string, unknown>;
}

export function readRecordDifferenceResponse(v: unknown): RecordDifferenceResponse {
  const js = obj(v);
  const nStateVersion = num(js.state_version);
  return {
    status: text(js.status),
    event: readAssignmentDifference(js.event),
    state_version: nStateVersion !== null && Number.isSafeInteger(nStateVersion) && nStateVersion >= 1
      ? nStateVersion : null,
    affects_counts: typeof js.affects_counts === "boolean" ? js.affects_counts : null,
    raw: js,
  };
}

/** 服务端 stale 水位错误（HTTP 409）→ 调用方必须重读第一页，不能拼接旧页。 */
export function isStaleWatermarkFailure(status: number): boolean {
  return status === 409;
}

/** 已登记 episode 的稳定 pin；source_group_id 可选。 */
export function registeredEpisodeSubject(strEpisodeId: string, strSourceGroupId = ""): AttributionSubject | null {
  if (!isEpisodeId(strEpisodeId)) return null;
  if (strSourceGroupId !== "" && !isSha256(strSourceGroupId)) return null;
  return {
    kind: "registered_episode_pin",
    episode_id: strEpisodeId,
    source_group_id: strSourceGroupId,
    transfer_id: "",
    item_sha256: "",
  };
}

/** 已读取返回回执中的真实 item；使用账面 transfer_id 与 item SHA 构造 subject。 */
export function receiptItemSubject(
  strTransferId: string,
  jsItem: { episode_id: string; sha256: string },
): AttributionSubject | null {
  if (!isTransferId(strTransferId) || !isEpisodeId(jsItem.episode_id) || !isSha256(jsItem.sha256)) return null;
  return {
    kind: "receipt_item",
    episode_id: jsItem.episode_id,
    source_group_id: "",
    transfer_id: strTransferId,
    item_sha256: jsItem.sha256,
  };
}

export function validateAttributionSubject(subject: AttributionSubject | null): string {
  if (subject === null) return "选择已登记 episode 或真实返回回执条目。";
  if (subject.kind === "registered_episode_pin") {
    if (!isEpisodeId(subject.episode_id)) return "episode_id 无效。";
    if (subject.transfer_id !== "" || subject.item_sha256 !== "") {
      return "registered_episode_pin 不能携带 transfer/item 字段。";
    }
    if (subject.source_group_id !== "" && !isSha256(subject.source_group_id)) {
      return "source_group_id 必须是 64 位小写十六进制。";
    }
    return "";
  }
  if (subject.kind === "receipt_item") {
    if (!isTransferId(subject.transfer_id)) return "transfer_id 无效。";
    if (!isEpisodeId(subject.episode_id)) return "episode_id 无效。";
    if (!isSha256(subject.item_sha256)) return "item_sha256 必须是 64 位小写十六进制。";
    if (subject.source_group_id !== "") return "receipt_item 不能携带 source_group_id。";
    return "";
  }
  return "subject.kind 只支持 registered_episode_pin / receipt_item。";
}

/** 审计记录决定；resolve 仅在能力开启时由独立表单生成。 */
export type DifferenceDecision = "hold" | "no_credit";

export interface DifferenceRecordForm {
  record_id: string;
  supersedes_record_id: string;
  decision: string;
  reason: string;
}

export function decisionLabel(strDecision: string): string {
  if (strDecision === "hold") return "暂缓核对";
  if (strDecision === "no_credit") return "不纳入本次归因";
  if (strDecision === "resolve") return "人工纠正归属";
  return strDecision || "决定未知";
}

export function decisionTone(strDecision: string): "gray" | "blue" | "orange" | "green" | "red" {
  if (strDecision === "hold") return "orange";
  if (strDecision === "no_credit") return "gray";
  if (strDecision === "resolve") return "blue";
  return "gray";
}

export function subjectSummary(subject: AttributionSubject | null): string {
  if (subject === null) return "未选择 subject";
  if (subject.kind === "registered_episode_pin") {
    return `registered episode ${subject.episode_id}`;
  }
  if (subject.kind === "receipt_item") {
    return `receipt ${subject.transfer_id} / ${subject.episode_id}`;
  }
  return subject.kind || "未知 subject";
}

/** 请求体只发送该 kind 的固定字段；不把空字符串/另一变体字段带入。 */
export type AttributionSubjectPayload =
  | { kind: "registered_episode_pin"; episode_id: string; source_group_id?: string }
  | { kind: "receipt_item"; transfer_id: string; episode_id: string; item_sha256: string };

export function subjectPayload(subject: AttributionSubject): AttributionSubjectPayload {
  if (subject.kind === "registered_episode_pin") {
    return {
      kind: "registered_episode_pin",
      episode_id: subject.episode_id,
      ...(subject.source_group_id !== "" ? { source_group_id: subject.source_group_id } : {}),
    };
  }
  return {
    kind: "receipt_item",
    transfer_id: subject.transfer_id,
    episode_id: subject.episode_id,
    item_sha256: subject.item_sha256,
  };
}

/** assignment-differences POST 只接受审计决定。 */
export interface DifferenceAuditInput {
  expected_state_version: number;
  record_id: string;
  supersedes_record_id?: string;
  subject: AttributionSubjectPayload;
  review: { decision: DifferenceDecision; reason: string };
}

/** 兼容旧调用名：审计-only 输入。 */
export type RecordDifferenceInput = DifferenceAuditInput;

/** resolve/credit 纠正：三枚固定引用全部必填，且只允许原始/当前语义。 */
export interface AttributionCorrectionResolveInput {
  expected_state_version: number;
  record_id: string;
  supersedes_record_id?: string;
  subject: AttributionSubjectPayload;
  review: {
    decision: "resolve";
    reason: string;
    resolved_task_ref: FixedRef;
    resolved_order_ref: FixedRef;
    credit_task_ref: FixedRef;
  };
}

/** hold/no_credit 纠正：必须指向最新 resolved 覆盖记录，才能撤销投影。 */
export interface AttributionCorrectionDeclineInput {
  expected_state_version: number;
  record_id: string;
  supersedes_record_id: string;
  subject: AttributionSubjectPayload;
  review: { decision: "hold" | "no_credit"; reason: string };
}

export type AttributionCorrectionInput =
  | AttributionCorrectionResolveInput
  | AttributionCorrectionDeclineInput;

/** resolve 引用只能来自不可变 GET / 已存回执；所有字段都可能尚未选择。 */
export interface ResolveDifferenceForm {
  record_id: string;
  supersedes_record_id: string;
  reason: string;
  resolved_task_ref: FixedRef | null;
  resolved_order_ref: FixedRef | null;
  credit_task_ref: FixedRef | null;
}

/** 已 resolved 覆盖的 hold/no_credit 撤销表单；supersedes 由最新覆盖记录固定。 */
export interface DeclineCorrectionForm {
  record_id: string;
  decision: "hold" | "no_credit";
  reason: string;
}

/** 能力闸门：只有服务端显式同时开启归属与 resolve 才出现纠正入口。 */
export function isAttributionResolveEnabled(
  cap: { attribution_enabled?: boolean; attribution_resolve_enabled?: boolean } | null | undefined,
): boolean {
  return cap?.attribution_enabled === true && cap?.attribution_resolve_enabled === true;
}

/**
 * 回执 resolve 闸门：`attribution_receipt_resolve_enabled` 是 cv21 之外的增量能力。
 *
 * 旧服务没有该键时必须保持原有 hold/no_credit 审计流，不能用
 * `attribution_resolve_enabled` 冒充回执能力。
 */
export function isAttributionReceiptResolveEnabled(
  cap:
    | { attribution_enabled?: boolean; attribution_receipt_resolve_enabled?: boolean }
    | null
    | undefined,
): boolean {
  return cap?.attribution_enabled === true &&
    cap?.attribution_receipt_resolve_enabled === true;
}

/** 固定引用逐字段相等；用于确认 credit 目标就是当前生效修订。 */
export function sameFixedRef(a: FixedRef | null, b: FixedRef | null): boolean {
  if (a === null || b === null) return false;
  return text(a.collection_task_id) === text(b.collection_task_id) &&
    text(a.execution_order_id) === text(b.execution_order_id) &&
    a.revision === b.revision &&
    a.sha256 === b.sha256;
}

function taskRefPayload(ref: FixedRef): FixedRef {
  return {
    collection_task_id: text(ref.collection_task_id),
    revision: ref.revision,
    sha256: ref.sha256,
  };
}

function orderRefPayload(ref: FixedRef): FixedRef {
  return {
    execution_order_id: text(ref.execution_order_id),
    revision: ref.revision,
    sha256: ref.sha256,
  };
}

function baseRecordFields(f: { record_id: string; supersedes_record_id: string }): Record<string, string> {
  const fields: Record<string, string> = {};
  if (!isAttributionRecordId(f.record_id.trim())) {
    fields.record_id = "record_id 需为 1–128 位字母、数字、-、_、. 或 :。";
  }
  if (f.supersedes_record_id.trim() !== "") {
    if (!isAttributionRecordId(f.supersedes_record_id.trim())) {
      fields.supersedes_record_id = "supersedes_record_id 形状无效。";
    } else if (f.supersedes_record_id.trim() === f.record_id.trim()) {
      fields.supersedes_record_id = "supersedes_record_id 不能等于 record_id。";
    }
  }
  return fields;
}

/**
 * 校验 resolve 表单。
 *
 * - `resolved_task_ref` / `resolved_order_ref` 是**原始执行**固定引用，只能来自
 *   已存回执或任务详情的原执行字段，不由用户选择任意历史修订。
 * - `credit_task_ref` 必须精确等于**当前生效修订**引用；不提供 arbitrary later/same 选择。
 * - 不要求用户自证实际 QC 结论或附件摘要；这些由服务端独立核验。
 */
export function validateResolveDifferenceForm(
  f: ResolveDifferenceForm,
  subject: AttributionSubject | null,
  strAuthenticatedTaskId: string,
  currentTaskRef: FixedRef | null,
): { ok: boolean; fields: Record<string, string> } {
  const fields = baseRecordFields(f);
  if (f.reason.trim() === "") fields.reason = "填写评审原因。";
  else if (byteLength(f.reason) > kMaxTextBytes) fields.reason = `评审原因超过 ${kMaxTextBytes} 字节。`;
  if (f.resolved_task_ref === null) {
    fields.resolved_task_ref = "缺少原始执行任务固定引用；不能手填或选择任意修订。";
  } else if (!isExactTaskRef(f.resolved_task_ref)) {
    fields.resolved_task_ref = "resolved 任务引用必须是完整固定引用。";
  } else if (text(f.resolved_task_ref.collection_task_id) !== strAuthenticatedTaskId) {
    fields.resolved_task_ref = "resolved 任务必须属于当前认证任务。";
  }
  if (f.resolved_order_ref === null) {
    fields.resolved_order_ref = "缺少原始执行单固定引用；不能手填或选择任意执行单。";
  } else if (!isExactOrderRef(f.resolved_order_ref)) {
    fields.resolved_order_ref = "resolved 执行单引用必须是完整固定引用。";
  }
  if (f.credit_task_ref === null) {
    fields.credit_task_ref = "缺少当前生效修订固定引用。";
  } else if (!isExactTaskRef(f.credit_task_ref)) {
    fields.credit_task_ref = "credit 目标必须是完整任务固定引用。";
  } else if (text(f.credit_task_ref.collection_task_id) !== strAuthenticatedTaskId) {
    fields.credit_task_ref = "credit 目标必须属于当前认证任务。";
  } else if (currentTaskRef === null || !sameFixedRef(f.credit_task_ref, currentTaskRef)) {
    fields.credit_task_ref = "credit 目标必须精确等于当前生效修订引用；不能选择其他 later/same 修订。";
  }
  const strSubjectError = validateAttributionSubject(subject);
  if (strSubjectError !== "") fields._subject = strSubjectError;
  return { ok: Object.keys(fields).length === 0, fields };
}

/**
 * 组装 resolve 纠正请求体（`attribution-corrections`）。
 *
 * 三枚固定引用全部必填；不发送 `actual`、资格结论、计数或自填 support pin。
 */
export function buildResolveCorrectionBody(
  f: ResolveDifferenceForm,
  subject: AttributionSubject,
  nStateVersion: number,
): AttributionCorrectionResolveInput | null {
  if (!isAttributionRecordId(f.record_id.trim()) || f.reason.trim() === "") return null;
  if (!isExactTaskRef(f.resolved_task_ref) ||
      !isExactOrderRef(f.resolved_order_ref) ||
      !isExactTaskRef(f.credit_task_ref)) {
    return null;
  }
  const jsOut: AttributionCorrectionResolveInput = {
    expected_state_version: nStateVersion,
    record_id: f.record_id.trim(),
    subject: subjectPayload(subject),
    review: {
      decision: "resolve",
      reason: f.reason.trim(),
      resolved_task_ref: taskRefPayload(f.resolved_task_ref),
      resolved_order_ref: orderRefPayload(f.resolved_order_ref),
      credit_task_ref: taskRefPayload(f.credit_task_ref),
    },
  };
  if (f.supersedes_record_id.trim() !== "") {
    jsOut.supersedes_record_id = f.supersedes_record_id.trim();
  }
  return jsOut;
}

/** 组装 hold/no_credit 纠正请求体；必须替代最新 resolved 覆盖记录。 */
export function buildDeclineCorrectionBody(
  f: DeclineCorrectionForm,
  subject: AttributionSubject,
  nStateVersion: number,
  strPriorResolvedRecordId: string,
): AttributionCorrectionDeclineInput | null {
  if (!isAttributionRecordId(f.record_id.trim()) ||
      !isAttributionRecordId(strPriorResolvedRecordId) ||
      strPriorResolvedRecordId === f.record_id.trim() ||
      f.reason.trim() === "" ||
      (f.decision !== "hold" && f.decision !== "no_credit")) {
    return null;
  }
  return {
    expected_state_version: nStateVersion,
    record_id: f.record_id.trim(),
    supersedes_record_id: strPriorResolvedRecordId,
    subject: subjectPayload(subject),
    review: { decision: f.decision, reason: f.reason.trim() },
  };
}

/** 服务端可见的最新归属覆盖；unknown 表示当前读取不足以安全路由。 */
export type LatestAttributionOverlay =
  | { status: "none" }
  | { status: "resolved"; record_id: string }
  | { status: "unknown"; reason: string };

export type DifferenceWriteRoute =
  | { route: "audit"; prior_resolved_record_id: "" }
  | { route: "correction"; prior_resolved_record_id: string }
  | { route: "blocked"; prior_resolved_record_id: ""; reason: string };

/**
 * 选择写入端点：
 * - resolve 只走 correction；
 * - hold/no_credit 只在确认存在最新 resolved 覆盖时走 correction；
 * - 明确无覆盖时走 audit；
 * - 覆盖未知/不完整时阻塞，**不**推断为 audit。
 */
export function selectDifferenceWriteRoute(
  strDecision: string,
  overlay: LatestAttributionOverlay | null,
  bUnknownAudit = false,
): DifferenceWriteRoute {
  if (strDecision === "resolve") {
    return { route: "correction", prior_resolved_record_id: "" };
  }
  if (strDecision !== "hold" && strDecision !== "no_credit") {
    return {
      route: "blocked",
      prior_resolved_record_id: "",
      reason: "未知决定；不能选择写入端点。",
    };
  }
  if (overlay === null || overlay.status === "unknown") {
    // 回执 item 在缺少服务端投影时仍允许发起 hold/no_credit 审计；不猜测存在
    // resolved 覆盖或 predecessor，服务端会按 current pointer 校验。
    if (bUnknownAudit) return { route: "audit", prior_resolved_record_id: "" };
    return {
      route: "blocked",
      prior_resolved_record_id: "",
      reason: overlay?.status === "unknown" && overlay.reason !== ""
        ? overlay.reason
        : "无法确认该 episode 的最新归属覆盖记录；不能安全选择审计或纠正端点。",
    };
  }
  if (overlay.status === "resolved") {
    if (!isAttributionRecordId(overlay.record_id)) {
      return {
        route: "blocked",
        prior_resolved_record_id: "",
        reason: "最新 resolved 覆盖记录 ID 无效；不能安全撤销投影。",
      };
    }
    return { route: "correction", prior_resolved_record_id: overlay.record_id };
  }
  return { route: "audit", prior_resolved_record_id: "" };
}

/**
 * 从任务详情 episode 读取最新覆盖。
 *
 * 只有服务端显式给出 `attribution_overlay` 才判定；缺失时返回 unknown，
 * 不用 reason_codes/qualification/时间等间接字段推断。
 */
export function readLatestOverlayFromEpisode(v: unknown): LatestAttributionOverlay {
  const js = obj(v);
  if (Object.prototype.hasOwnProperty.call(js, "attribution_current")) {
    const jsCurrent = js.attribution_current;
    if (jsCurrent === null) return { status: "none" };
    const jsProjection = obj(jsCurrent);
    const strStatus = text(jsProjection.status);
    if (strStatus === "resolved") {
      const strRecordId = text(jsProjection.record_id);
      return isAttributionRecordId(strRecordId)
        ? { status: "resolved", record_id: strRecordId }
        : {
          status: "unknown",
          reason: "resolved 覆盖缺少有效 record_id；不能安全路由 no_credit。",
        };
    }
    if (strStatus === "hold" || strStatus === "no_credit") return { status: "none" };
    if (strStatus !== "") {
      return {
        status: "unknown",
        reason: `最新归属覆盖状态 ${strStatus} 无法映射到 resolved/none；不能安全路由 no_credit。`,
      };
    }
  }
  if (js.attribution_overlay === true) {
    const strRecordId = text(js.credit_record_id);
    return isAttributionRecordId(strRecordId)
      ? { status: "resolved", record_id: strRecordId }
      : { status: "unknown", reason: "resolved 覆盖缺少有效 credit_record_id；不能安全路由 no_credit。" };
  }
  if (js.attribution_overlay === false) return { status: "none" };
  return { status: "unknown", reason: "服务端未提供该 episode 的归属覆盖投影；不能安全路由 no_credit。" };
}

/**
 * 服务端当前归属指针（任意决定）。
 *
 * 追加新事件时 `supersedes_record_id` 必须精确指向该 episode 的当前记录，
 * 包括 prior hold/no_credit 审计；不能只看是否 resolved。
 */
export interface AttributionCurrentPointer {
  status: string;
  record_id: string;
}

export function readAttributionCurrentPointer(v: unknown): AttributionCurrentPointer | null {
  const js = obj(v);
  if (Object.prototype.hasOwnProperty.call(js, "attribution_current")) {
    const jsCurrent = js.attribution_current;
    if (jsCurrent === null) return null;
    const jsProjection = obj(jsCurrent);
    const strRecordId = text(jsProjection.record_id);
    if (!isAttributionRecordId(strRecordId)) return null;
    return { status: text(jsProjection.status), record_id: strRecordId };
  }
  if (js.attribution_overlay === true) {
    const strRecordId = text(js.credit_record_id);
    if (!isAttributionRecordId(strRecordId)) return null;
    return { status: "resolved", record_id: strRecordId };
  }
  return null;
}

/**
 * 选择最新归属覆盖。
 *
 * 服务端显式 `attribution_current` 字段存在时（包括 null）必须优先；session 中
 * 本会话刚写入的 resolved 记录只在 active detail 尚无该 episode 投影的短暂窗口
 * 作为回退，不能覆盖其他操作者已经撤销/推进的服务端 current。
 */
export function selectLatestOverlay(
  projection: unknown,
  strSessionResolvedRecordId: string,
): LatestAttributionOverlay {
  const js = obj(projection);
  const bProjectionKnown = projection !== null &&
    Object.prototype.hasOwnProperty.call(js, "attribution_current");
  if (bProjectionKnown) return readLatestOverlayFromEpisode(projection);
  if (strSessionResolvedRecordId !== "") {
    return { status: "resolved", record_id: strSessionResolvedRecordId };
  }
  if (projection === null) {
    return {
      status: "unknown",
      reason: "所选 subject 没有可读的 episode 行，无法确认最新归属覆盖记录。",
    };
  }
  return readLatestOverlayFromEpisode(projection);
}

/**
 * 新追加事件的显式 predecessor。
 *
 * 已知服务端 current（含 hold/no_credit）时以它为准；只有在完全没有 active
 * 投影字段时才回退到本会话刚写入的 resolved 记录。列表顺序/时间不参与。
 */
export function selectRequiredSupersedes(
  projection: unknown,
  strSessionResolvedRecordId: string,
): string {
  const js = obj(projection);
  const bProjectionKnown = projection !== null &&
    Object.prototype.hasOwnProperty.call(js, "attribution_current");
  const pointer = projection === null ? null : readAttributionCurrentPointer(projection);
  if (pointer !== null) return pointer.record_id;
  return bProjectionKnown ? "" : strSessionResolvedRecordId;
}

/** 原始执行固定引用；只读 episode/回执的显式字段，不构造。 */
export interface OriginalAttributionRefs {
  task_ref: FixedRef | null;
  order_ref: FixedRef | null;
}

export function readOriginalRefsFromRecord(v: unknown): OriginalAttributionRefs {
  const js = obj(v);
  return {
    task_ref: readExactTaskRef(js.collection_task_ref),
    order_ref: readExactOrderRef(js.execution_order_ref),
  };
}

/** 从精确 revision 详情读取原始任务/执行单引用；订单按 episode 的执行单号匹配。 */
export function readOriginalRefsFromRevisionDetail(
  v: unknown,
  strExecutionOrderId: string,
): OriginalAttributionRefs {
  const js = obj(v);
  const task_ref = readExactTaskRef(js.ref);
  let order_ref: FixedRef | null = null;
  if (strExecutionOrderId !== "") {
    const arrOrders = Array.isArray(js.orders) ? js.orders : [];
    for (const rawOrder of arrOrders) {
      const jsOrder = obj(rawOrder);
      if (text(jsOrder.execution_order_id) !== strExecutionOrderId) continue;
      order_ref = readExactOrderRef(jsOrder.ref);
      break;
    }
  }
  return { task_ref, order_ref };
}

/**
 * 回执 item 的可选预选：所选 revision GET 中若存在该 episode 登记行，返回其
 * `execution_order_id`；否则返回空串，由用户从该 revision 的 orders 显式选择。
 *
 * 错误上报的迟到 attempt 可能被拒收、没有登记行；这里不把“没有行”当成不可
 * resolve，也不猜执行单。
 */
export function readReceiptEpisodeOrderId(v: unknown, strEpisodeId: string): string {
  if (strEpisodeId === "") return "";
  const js = obj(v);
  const arrEpisodes = Array.isArray(js.episodes) ? js.episodes : [];
  for (const rawEpisode of arrEpisodes) {
    const jsEpisode = obj(rawEpisode);
    if (text(jsEpisode.episode_id) !== strEpisodeId) continue;
    return text(jsEpisode.execution_order_id);
  }
  return "";
}

/**
 * 从已授权 revision GET 的 orders 读取候选原始执行单固定引用。
 *
 * 不要求 episode 登记行存在：receipt_item 允许外层上报写错，真实 pin 由服务端
 * 按 nested Episode/evidence 复核。这里只取服务端签发的 `ref`，不接受自填。
 */
export function readReceiptCandidateRefsFromRevisionDetail(
  v: unknown,
  strExecutionOrderId: string,
): OriginalAttributionRefs {
  return readOriginalRefsFromRevisionDetail(v, strExecutionOrderId);
}

export function validateDifferenceRecordForm(
  f: DifferenceRecordForm,
  subject: AttributionSubject | null,
): { ok: boolean; fields: Record<string, string> } {
  const fields: Record<string, string> = {};
  if (!isAttributionRecordId(f.record_id.trim())) {
    fields.record_id = "record_id 需为 1–128 位字母、数字、-、_、. 或 :。";
  }
  if (f.supersedes_record_id.trim() !== "") {
    if (!isAttributionRecordId(f.supersedes_record_id.trim())) {
      fields.supersedes_record_id = "supersedes_record_id 形状无效。";
    } else if (f.supersedes_record_id.trim() === f.record_id.trim()) {
      fields.supersedes_record_id = "supersedes_record_id 不能等于 record_id。";
    }
  }
  if (f.decision !== "hold" && f.decision !== "no_credit") {
    fields.decision = "此表单只接受 hold / no_credit；resolve 走独立的能力闸门与固定引用校验。";
  }
  if (f.reason.trim() === "") fields.reason = "填写评审原因。";
  else if (byteLength(f.reason) > kMaxTextBytes) fields.reason = `评审原因超过 ${kMaxTextBytes} 字节。`;
  const strSubjectError = validateAttributionSubject(subject);
  if (strSubjectError !== "") fields._subject = strSubjectError;
  return { ok: Object.keys(fields).length === 0, fields };
}

export function buildDifferenceRecordBody(
  f: DifferenceRecordForm,
  subject: AttributionSubject,
  nStateVersion: number,
): RecordDifferenceInput {
  const strDecision = f.decision === "no_credit" ? "no_credit" : "hold";
  const jsOut: RecordDifferenceInput = {
    expected_state_version: nStateVersion,
    record_id: f.record_id.trim(),
    subject: subjectPayload(subject),
    review: { decision: strDecision, reason: f.reason.trim() },
  };
  if (f.supersedes_record_id.trim() !== "") {
    jsOut.supersedes_record_id = f.supersedes_record_id.trim();
  }
  return jsOut;
}
