/**
 * AI 标注候选的时间轴视图模型（纯逻辑，不依赖 React/网络）。
 *
 * 设计约束（docs/ai-annotation-qc-design.md §8/§10）：
 * - 候选的 `event_id` 必须由服务端按稳定规则生成；本模块不生成 ID，也不接受
 *   客户端自造 ID。来源信息放在独立 `provenance` 映射里，不塞进正式事件字段。
 * - 只把已通过严格校验的候选加入可编辑草稿；任一条非法（时间、点/区间、标签、
 *   属性、未知字段或来源）都使整批失败，不返回部分结果。
 * - 人工事件永远原样保留；同 event_id 的候选不覆盖已有事件，也不重复加入。
 * - 同一任务重放时，已删除/拒绝的 AI 事件按 `(task_id,event_id)` 跳过；其他任务
 *   的同 ID 候选不受影响。
 * - 初始授权后，校验通过的草稿项直接可编辑（`bRequiresSecondConfirmation=false`），
 *   但永远不是正式事件（`bFormal=false`），也不会自动发布。
 * - 删除/编辑返回不可变的新时间轴与撤销令牌；撤销恢复上一份视图，不依赖浏览器
 *   撤销栈作为唯一来源。
 */

import type {
  AnnotationEvent,
  AnnotationEventAttrs,
  AnnotationLabel,
} from "../api/client";
import { cloneEvents, noteValidationError, sortEvents, validateEvents } from "../annotation/model";

/** 服务端稳定 event_id 形状（32 位小写十六进制）。 */
const kStableEventId = /^[0-9a-f]{32}$/;

const kEventKeys = new Set([
  "event_id", "kind", "label_id", "label_name", "start_us", "end_us", "note", "attrs",
]);

const kProvenanceKeys = new Set([
  "event_id", "task_id", "window_id", "suggestion_id", "result_ref", "import_action",
]);

const kDismissalKeys = new Set(["event_id", "task_id", "suggestion_id"]);

/** 候选来源映射；不写入正式事件对象。 */
export interface AiDraftProvenance {
  event_id: string;
  task_id: string;
  window_id: string;
  suggestion_id: string;
  result_ref: string;
  import_action: "ACCEPT" | "ADJUST";
}

/** 人工删除/拒绝记录；按 task_id 隔离，同一任务重放不得复活。 */
export interface AiDraftDismissal {
  event_id: string;
  task_id: string;
  suggestion_id?: string;
}

/** 被跳过的候选及原因；用于界面/日志说明，不伪装成已加入。 */
export type AiDraftSkipReason = "existing_event" | "dismissed_same_task";

export interface AiDraftSkip {
  event_id: string;
  task_id: string;
  suggestion_id: string;
  reason: AiDraftSkipReason;
}

/** 合并后的时间轴：正式事件保持原样，AI 草稿事件带独立来源映射。 */
export interface AiDraftTimeline {
  events: AnnotationEvent[];
  provenance: AiDraftProvenance[];
  dismissed: AiDraftDismissal[];
  skipped: AiDraftSkip[];
}

export interface AiDraftBuildInput {
  task_id: string;
  candidates: readonly AnnotationEvent[];
  /** 仅对应 `candidates` 的来源；每条候选必须恰好一条。 */
  provenance: readonly AiDraftProvenance[];
  existing_events?: readonly AnnotationEvent[];
  /** 已有 AI 事件的来源映射；event_id 必须存在于 existing_events。 */
  existing_provenance?: readonly AiDraftProvenance[];
  dismissed?: readonly AiDraftDismissal[];
  /** 当前有效标签（至少含 active 与 label_id）。 */
  labels: readonly AnnotationLabel[];
  /** episode 时长（µs）；0 表示未知、不校上界。 */
  duration_us: number;
}

/** 直接展示的可编辑草稿项；不包含正式采纳/发布字段。 */
export interface AiDraftItem {
  event_id: string;
  event: AnnotationEvent;
  source: AiDraftProvenance;
  bEditable: true;
  /** 初始授权后无需二次确认；只有校验失败才不进入本列表。 */
  bRequiresSecondConfirmation: false;
  /** 永远不是正式事件；正式提交仍走既有草稿/提交路径。 */
  bFormal: false;
}

/** 编辑允许的字段；不允许改稳定 event_id。 */
export type AiDraftEditPatch = Partial<Omit<AnnotationEvent, "event_id">>;

export interface AiDraftUndo {
  readonly previous: AiDraftTimeline;
}

export interface AiDraftActionResult {
  timeline: AiDraftTimeline;
  undo: AiDraftUndo;
}

export type AiDraftErrorCode =
  | "malformed_input"
  | "malformed_event"
  | "duplicate_event_id"
  | "malformed_provenance"
  | "malformed_dismissal"
  | "event_not_found"
  | "event_not_ai_draft";

/** 整批失败时抛出的错误；`index` 指向 candidates/provenance 的位置。 */
export class AiDraftError extends Error {
  constructor(
    public readonly code: AiDraftErrorCode,
    public readonly index: number | null,
    message: string,
  ) {
    super(message);
    this.name = "AiDraftError";
  }
}

function isObject(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

function isNonEmptyString(value: unknown): value is string {
  return typeof value === "string" && value.length > 0;
}

function isSafeUs(value: unknown): value is number {
  return typeof value === "number" && Number.isSafeInteger(value) && value >= 0;
}

function hasOnlyKeys(value: Record<string, unknown>, keys: Set<string>): string | null {
  for (const key of Object.keys(value)) {
    if (!keys.has(key)) return `含未知字段: ${key}`;
  }
  return null;
}

function activeLabelIds(labels: readonly AnnotationLabel[]): Set<string> {
  const set = new Set<string>();
  for (const label of labels) {
    if (label && label.active && typeof label.label_id === "string" &&
        kStableEventId.test(label.label_id)) {
      set.add(label.label_id);
    }
  }
  return set;
}

/**
 * 严格校验一条候选事件。
 *
 * 与 `validateEvents` 共用既有 attrs/备注规则，但额外要求：
 * - 服务端稳定 event_id（32 位小写十六进制）；
 * - 时间为非负安全整数；
 * - 标签属于当前 active 集合；没有 label_id 时候选必须带非空 note（片段标签 = note）；
 * - 只允许 AnnotationEvent 的正式字段，拒绝隐藏字段。
 */
function validateCandidate(
  value: unknown,
  activeLabels: Set<string>,
  durationUs: number,
): string | null {
  if (!isObject(value)) return "事件必须是对象";
  const strHidden = hasOnlyKeys(value, kEventKeys);
  if (strHidden !== null) return strHidden;
  if (!isNonEmptyString(value.event_id) || !kStableEventId.test(value.event_id)) {
    return "event_id 必须是服务端生成的 32 位小写十六进制";
  }
  if (value.kind !== "interval" && value.kind !== "point") {
    return "kind 只能是 interval 或 point";
  }
  if (value.label_id !== undefined && value.label_id !== null) {
    if (typeof value.label_id !== "string" || !kStableEventId.test(value.label_id)) {
      return "label_id 必须是 32 位十六进制";
    }
    if (!activeLabels.has(value.label_id)) return "label_id 不属于当前有效标签";
  } else if (typeof value.note !== "string" || value.note.trim() === "") {
    // 无项目标签时候选靠 note 承载片段标签；空 note 无法在提交前提升为标签。
    return "没有 label_id 的候选必须带非空 note";
  }
  if (!isSafeUs(value.start_us) || !isSafeUs(value.end_us)) {
    return "start_us/end_us 必须是非负安全整数微秒";
  }
  if (value.kind === "interval" && value.start_us >= value.end_us) {
    return "区间事件要求 start_us < end_us";
  }
  if (value.kind === "point" && value.start_us !== value.end_us) {
    return "瞬时事件要求 start_us == end_us";
  }
  if (durationUs > 0 && value.end_us > durationUs) return "事件时间超出 episode 时长";
  if (value.label_name !== undefined && typeof value.label_name !== "string") {
    return "label_name 必须是字符串";
  }
  if (value.note !== undefined && typeof value.note !== "string") {
    return "note 必须是字符串";
  }
  if (value.note !== undefined) {
    const strNoteError = noteValidationError(value.note);
    if (strNoteError !== null) return strNoteError;
  }
  if (value.attrs !== undefined && value.attrs !== null) {
    if (!isObject(value.attrs)) return "attrs 必须是对象或 null";
  }
  // 复用既有事件校验的 attrs/备注/kind/时间规则；服务端仍是最终裁决。
  const strExisting = validateEvents([value as unknown as AnnotationEvent], durationUs);
  if (strExisting !== null) return strExisting;
  return null;
}

function validateProvenance(
  value: unknown,
  taskId: string,
  candidateIds: Set<string>,
): string | null {
  if (!isObject(value)) return "来源必须是对象";
  const strHidden = hasOnlyKeys(value, kProvenanceKeys);
  if (strHidden !== null) return strHidden;
  if (!isNonEmptyString(value.event_id) || !kStableEventId.test(value.event_id)) {
    return "来源的 event_id 必须是 32 位小写十六进制";
  }
  if (!candidateIds.has(value.event_id)) return "来源指向不存在的候选 event_id";
  if (!isNonEmptyString(value.task_id)) return "task_id 不能为空";
  if (value.task_id !== taskId) return "来源 task_id 与本次任务不一致";
  if (!isNonEmptyString(value.window_id)) return "window_id 不能为空";
  if (!isNonEmptyString(value.suggestion_id) || !kStableEventId.test(value.suggestion_id)) {
    return "suggestion_id 必须是 32 位小写十六进制";
  }
  if (!isNonEmptyString(value.result_ref)) return "result_ref 不能为空";
  if (value.import_action !== "ACCEPT" && value.import_action !== "ADJUST") {
    return "import_action 只能是 ACCEPT 或 ADJUST";
  }
  return null;
}

function validateExistingProvenance(
  rows: readonly AiDraftProvenance[],
  existingIds: Set<string>,
): AiDraftProvenance[] {
  const seen = new Set<string>();
  const result: AiDraftProvenance[] = [];
  rows.forEach((row, index) => {
    if (!isObject(row)) throw new AiDraftError("malformed_provenance", index, "来源必须是对象");
    const strHidden = hasOnlyKeys(row, kProvenanceKeys);
    if (strHidden !== null) throw new AiDraftError("malformed_provenance", index, strHidden);
    if (!isNonEmptyString(row.event_id) || !kStableEventId.test(row.event_id)) {
      throw new AiDraftError("malformed_provenance", index, "来源的 event_id 必须是 32 位小写十六进制");
    }
    if (!existingIds.has(row.event_id)) {
      throw new AiDraftError("malformed_provenance", index, "已有来源指向不存在的 existing event_id");
    }
    if (seen.has(row.event_id)) {
      throw new AiDraftError("malformed_provenance", index, "同一 event_id 只能有一条来源");
    }
    if (!isNonEmptyString(row.task_id) || !isNonEmptyString(row.window_id) ||
        !isNonEmptyString(row.suggestion_id) || !kStableEventId.test(row.suggestion_id) ||
        !isNonEmptyString(row.result_ref) ||
        (row.import_action !== "ACCEPT" && row.import_action !== "ADJUST")) {
      throw new AiDraftError("malformed_provenance", index, "已有来源字段不完整");
    }
    seen.add(row.event_id);
    result.push({ ...row });
  });
  return result;
}

function normalizeDismissals(rows: readonly AiDraftDismissal[]): AiDraftDismissal[] {
  const seen = new Set<string>();
  const result: AiDraftDismissal[] = [];
  rows.forEach((row, index) => {
    if (!isObject(row)) throw new AiDraftError("malformed_dismissal", index, "删除记录必须是对象");
    const strHidden = hasOnlyKeys(row, kDismissalKeys);
    if (strHidden !== null) throw new AiDraftError("malformed_dismissal", index, strHidden);
    if (!isNonEmptyString(row.event_id) || !kStableEventId.test(row.event_id)) {
      throw new AiDraftError("malformed_dismissal", index, "删除记录的 event_id 必须是 32 位小写十六进制");
    }
    if (!isNonEmptyString(row.task_id)) {
      throw new AiDraftError("malformed_dismissal", index, "删除记录的 task_id 不能为空");
    }
    if (row.suggestion_id !== undefined &&
        (!isNonEmptyString(row.suggestion_id) || !kStableEventId.test(row.suggestion_id))) {
      throw new AiDraftError("malformed_dismissal", index, "删除记录的 suggestion_id 必须是 32 位小写十六进制");
    }
    const strKey = `${row.task_id}|${row.event_id}`;
    if (seen.has(strKey)) return;
    seen.add(strKey);
    result.push({ ...row });
  });
  return result;
}

/** 只保留正式事件字段；模型 attrs 中的 null 成员按设计省略。 */
function sanitizeEvent(value: AnnotationEvent): AnnotationEvent {
  const event: AnnotationEvent = {
    event_id: value.event_id,
    kind: value.kind,
    start_us: value.start_us,
    end_us: value.end_us,
  };
  if (typeof value.label_id === "string") event.label_id = value.label_id;
  if (value.label_name !== undefined) event.label_name = value.label_name;
  if (value.note !== undefined) event.note = value.note;
  const attrs: AnnotationEventAttrs = {};
  if (value.attrs?.arm !== undefined && value.attrs.arm !== null) attrs.arm = value.attrs.arm;
  if (value.attrs?.object_id !== undefined && value.attrs.object_id !== null) {
    attrs.object_id = value.attrs.object_id;
  }
  if (Object.keys(attrs).length > 0) event.attrs = attrs;
  return event;
}

/**
 * 构建 AI 草稿时间轴。
 *
 * 全部候选先校验；任一条非法即抛 `AiDraftError`，不返回部分结果。已有事件与已有
 * 来源原样保留；同 event_id 候选不覆盖已有事件；同任务已 dismiss 的候选跳过。
 *
 * @param jsInput 候选、来源、已有事件/来源、删除记录、当前标签与时长。
 * @returns 合并后的时间轴（事件按既有规则排序）。
 * @throws AiDraftError 输入或任一候选/来源/删除记录非法。
 */
export function buildAiDraftTimeline(jsInput: AiDraftBuildInput): AiDraftTimeline {
  if (!isObject(jsInput)) throw new AiDraftError("malformed_input", null, "输入必须是对象");
  if (!isNonEmptyString(jsInput.task_id) || jsInput.task_id.trim() === "") {
    throw new AiDraftError("malformed_input", null, "task_id 不能为空");
  }
  if (!Number.isSafeInteger(jsInput.duration_us) || jsInput.duration_us < 0) {
    throw new AiDraftError("malformed_input", null, "duration_us 必须是非负安全整数");
  }
  if (!Array.isArray(jsInput.candidates) || !Array.isArray(jsInput.provenance) ||
      !Array.isArray(jsInput.labels)) {
    throw new AiDraftError("malformed_input", null, "candidates/provenance/labels 必须是数组");
  }
  const vExisting = jsInput.existing_events ?? [];
  if (!Array.isArray(vExisting)) {
    throw new AiDraftError("malformed_input", null, "existing_events 必须是数组");
  }
  const activeLabels = activeLabelIds(jsInput.labels);
  const existingIds = new Set(vExisting.map((event) => event.event_id));

  const candidateIds = new Set<string>();
  jsInput.candidates.forEach((event, index) => {
    const strError = validateCandidate(event, activeLabels, jsInput.duration_us);
    if (strError !== null) throw new AiDraftError("malformed_event", index, strError);
    if (candidateIds.has(event.event_id)) {
      throw new AiDraftError("duplicate_event_id", index, "候选 event_id 在批次内重复");
    }
    candidateIds.add(event.event_id);
  });

  const mapProvenance = new Map<string, AiDraftProvenance>();
  jsInput.provenance.forEach((row, index) => {
    const strError = validateProvenance(row, jsInput.task_id, candidateIds);
    if (strError !== null) throw new AiDraftError("malformed_provenance", index, strError);
    if (mapProvenance.has(row.event_id)) {
      throw new AiDraftError("malformed_provenance", index, "同一候选 event_id 只能有一条来源");
    }
    mapProvenance.set(row.event_id, { ...row });
  });
  for (const strId of candidateIds) {
    if (!mapProvenance.has(strId)) {
      throw new AiDraftError("malformed_provenance", null, "每条候选都必须有来源映射");
    }
  }

  const vExistingProvenance = validateExistingProvenance(
    jsInput.existing_provenance ?? [], existingIds);
  const vDismissed = normalizeDismissals(jsInput.dismissed ?? []);
  const setDismissed = new Set(vDismissed.map((row) => `${row.task_id}|${row.event_id}`));

  const vAdded: AnnotationEvent[] = [];
  const vSkipped: AiDraftSkip[] = [];
  for (const event of jsInput.candidates) {
    const source = mapProvenance.get(event.event_id)!;
    if (existingIds.has(event.event_id)) {
      vSkipped.push({
        event_id: event.event_id,
        task_id: jsInput.task_id,
        suggestion_id: source.suggestion_id,
        reason: "existing_event",
      });
      continue;
    }
    if (setDismissed.has(`${jsInput.task_id}|${event.event_id}`)) {
      vSkipped.push({
        event_id: event.event_id,
        task_id: jsInput.task_id,
        suggestion_id: source.suggestion_id,
        reason: "dismissed_same_task",
      });
      continue;
    }
    vAdded.push(sanitizeEvent(event));
  }

  return {
    events: sortEvents([...cloneEvents([...vExisting]), ...vAdded]),
    provenance: [
      ...vExistingProvenance,
      ...vAdded.map((event) => ({ ...mapProvenance.get(event.event_id)! })),
    ],
    dismissed: vDismissed,
    skipped: vSkipped,
  };
}

/**
 * 把时间轴转成界面可直接渲染的 AI 草稿项。
 *
 * 仅返回带来源映射的事件；人工事件不会出现在这里。初始授权后即视为可编辑，
 * 无需第二次确认；`bFormal=false` 明确这些不是正式事件。
 */
export function toAiDraftItems(timeline: AiDraftTimeline): AiDraftItem[] {
  const mapSource = new Map(timeline.provenance.map((row) => [row.event_id, row]));
  const items: AiDraftItem[] = [];
  for (const event of timeline.events) {
    const source = mapSource.get(event.event_id);
    if (!source) continue;
    items.push({
      event_id: event.event_id,
      event,
      source,
      bEditable: true,
      bRequiresSecondConfirmation: false,
      bFormal: false,
    });
  }
  return items;
}

/**
 * 编辑一条 AI 草稿事件。
 *
 * 只允许编辑已有 AI 来源的事件；不允许改稳定 event_id，也不允许写正式采纳字段。
 * 编辑后仍做整条严格校验（标签/时间/属性）；失败时返回同一错误类型且不产生新视图。
 * 撤销令牌保存上一份不可变视图。
 */
export function editAiDraftEvent(
  timeline: AiDraftTimeline,
  strEventId: string,
  jsPatch: AiDraftEditPatch,
  labels: readonly AnnotationLabel[],
  durationUs: number,
): AiDraftActionResult {
  const nIndex = timeline.events.findIndex((event) => event.event_id === strEventId);
  if (nIndex < 0) throw new AiDraftError("event_not_found", nIndex, "找不到该事件");
  if (!timeline.provenance.some((row) => row.event_id === strEventId)) {
    throw new AiDraftError("event_not_ai_draft", nIndex, "人工事件不能通过 AI 草稿视图修改");
  }
  if (Object.prototype.hasOwnProperty.call(jsPatch, "event_id")) {
    throw new AiDraftError("malformed_event", nIndex, "不能修改稳定 event_id");
  }
  const activeLabels = activeLabelIds(labels);
  const jsNext: AnnotationEvent = { ...timeline.events[nIndex], ...jsPatch };
  if (jsPatch.label_id !== undefined && jsPatch.label_name === undefined) {
    const label = labels.find((item) => item.label_id === jsPatch.label_id && item.active);
    if (label !== undefined) jsNext.label_name = label.name;
    else delete jsNext.label_name;
  }
  const strError = validateCandidate(jsNext, activeLabels, durationUs);
  if (strError !== null) throw new AiDraftError("malformed_event", nIndex, strError);
  const vNext = timeline.events.map((event, index) =>
    index === nIndex ? sanitizeEvent(jsNext) : event);
  return {
    timeline: { ...timeline, events: sortEvents(vNext) },
    undo: { previous: timeline },
  };
}

/**
 * 删除一条 AI 草稿事件。
 *
 * 同时移除来源映射并追加同任务删除记录；同一任务重放不会复活。撤销恢复完整旧视图。
 * 人工事件不能通过本入口删除（避免误改人工字段/来源）。
 */
export function deleteAiDraftEvent(
  timeline: AiDraftTimeline,
  strEventId: string,
  strTaskId: string,
): AiDraftActionResult {
  const nIndex = timeline.events.findIndex((event) => event.event_id === strEventId);
  if (nIndex < 0) throw new AiDraftError("event_not_found", nIndex, "找不到该事件");
  const source = timeline.provenance.find((row) => row.event_id === strEventId);
  if (source === undefined) {
    throw new AiDraftError("event_not_ai_draft", nIndex, "人工事件不能通过 AI 草稿视图删除");
  }
  if (!isNonEmptyString(strTaskId)) {
    throw new AiDraftError("malformed_input", nIndex, "task_id 不能为空");
  }
  const bDismissed = timeline.dismissed.some((row) =>
    row.task_id === strTaskId && row.event_id === strEventId);
  const vDismissed = bDismissed
    ? timeline.dismissed
    : [...timeline.dismissed, {
        event_id: strEventId,
        task_id: strTaskId,
        suggestion_id: source.suggestion_id,
      }];
  const timelineNext: AiDraftTimeline = {
    ...timeline,
    events: timeline.events.filter((event) => event.event_id !== strEventId),
    provenance: timeline.provenance.filter((row) => row.event_id !== strEventId),
    dismissed: vDismissed,
  };
  return { timeline: timelineNext, undo: { previous: timeline } };
}

/** 撤销一次编辑/删除；返回动作发生前的不可变视图。 */
export function undoAiDraftAction(undo: AiDraftUndo): AiDraftTimeline {
  return undo.previous;
}
