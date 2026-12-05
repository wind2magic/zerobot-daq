/**
 * AI QC 分段结论视图模型（纯逻辑，不依赖 React/网络）。
 *
 * 设计约束（docs/ai-annotation-qc-design.md §8/§11）：
 * - 每个固定段落按服务端稳定 `event_id` 精确对齐；不按时间/标签猜测。
 * - 结果必须带产生时的 submission/round/annotation_digest/qc_ref 上下文；与当前
 *   上下文不一致的一律标记 STALE，不能当作当前结论。
 * - 计划中的结果枚举只有 SUPPORTED / PROBLEM / INSUFFICIENT_EVIDENCE；不假设更宽
 *   形状，也不从结果推导 PASS/分数/APPROVED。
 * - 没有结果、检查超时、证据不足是三种不同状态；`NOT_CHECKED`/`TIMEOUT` 不是
 *   AI 结果枚举，单独表达执行事实。
 * - 证据引用带实际 locator（time_us 等），可直接定位；消息做安全清洗与长度上限。
 * - 未匹配任何固定段落的结果单独列出，不静默丢弃、也不挂到别的段落下。
 */

import type { AnnotationEvent } from "../api/client";

/** Prompt 侧计划冻结的结果枚举；不擅自扩展。 */
export const kSegmentQcResultCodes = [
  "SUPPORTED", "PROBLEM", "INSUFFICIENT_EVIDENCE",
] as const;
export type SegmentQcResultCode = typeof kSegmentQcResultCodes[number];

/** 段落结论：三种 AI 结果 + 两种执行状态。 */
export type SegmentQcConclusion = SegmentQcResultCode | "NOT_CHECKED" | "TIMEOUT";
export type SegmentQcState = "CURRENT" | "STALE";

/** 紧凑显示文案；SUPPORTED 只表示“支持”，不是“通过/批准”。 */
export const kSegmentQcConclusionText: Record<SegmentQcConclusion, string> = {
  SUPPORTED: "支持",
  PROBLEM: "发现问题",
  INSUFFICIENT_EVIDENCE: "证据不足",
  NOT_CHECKED: "未检查",
  TIMEOUT: "检查超时",
};

/** 结果产生时的固定基准；四项任一变化都使结果过期。 */
export interface SegmentQcContext {
  submission_id: string;
  round: number;
  annotation_digest: string;
  qc_ref_sha256: string;
}

/** 可直接定位的证据 locator（time_us 为原 episode 绝对微秒）。 */
export interface SegmentQcEvidenceLocator {
  time_us: number;
  camera_key?: string;
  frame_index?: number;
  stream?: string;
  record_index?: number;
}

export interface SegmentQcEvidence {
  evidence_id: string;
  sha256: string;
  path?: string;
  locator: SegmentQcEvidenceLocator;
}

/** 一条 AI 分段结果；evidence 可空仅对 INSUFFICIENT_EVIDENCE 合法。 */
export interface SegmentQcResult {
  event_id: string;
  result: SegmentQcResultCode;
  message: string;
  evidence: readonly SegmentQcEvidence[];
  context: SegmentQcContext;
}

/** 固定段落 + 当前基准 + 结果 + 超时集合。 */
export interface SegmentQcInput {
  segments: readonly AnnotationEvent[];
  results: readonly SegmentQcResult[];
  timed_out_event_ids?: readonly string[];
  current_context: SegmentQcContext;
}

/** 一个段落的紧凑视图；不含 score/pass/approved 之类派生结论。 */
export interface SegmentQcRow {
  event_id: string;
  event: AnnotationEvent;
  state: SegmentQcState;
  conclusion: SegmentQcConclusion;
  conclusion_text: string;
  message: string;
  evidence: SegmentQcEvidence[];
  /** 首个证据的定位时间；无证据为 null。 */
  seek_us: number | null;
}

export interface SegmentQcView {
  rows: SegmentQcRow[];
  /** 结果里有、但当前固定段落中不存在的 event_id；不静默丢弃。 */
  unmatched_result_event_ids: string[];
}

export type SegmentQcErrorCode =
  | "malformed_input"
  | "malformed_segment"
  | "malformed_result"
  | "invalid_result"
  | "duplicate_result"
  | "result_requires_evidence"
  | "malformed_evidence"
  | "malformed_context";

export class SegmentQcError extends Error {
  constructor(
    public readonly code: SegmentQcErrorCode,
    public readonly index: number | null,
    message: string,
  ) {
    super(message);
    this.name = "SegmentQcError";
  }
}

const kSha256Hex = /^[0-9a-f]{64}$/;

const kResultKeys = new Set(["event_id", "result", "message", "evidence", "context"]);
const kContextKeys = new Set([
  "submission_id", "round", "annotation_digest", "qc_ref_sha256",
]);
const kEvidenceKeys = new Set(["evidence_id", "sha256", "path", "locator"]);
const kLocatorKeys = new Set([
  "time_us", "camera_key", "frame_index", "stream", "record_index",
]);

function isObject(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

function isNonEmptyString(value: unknown): value is string {
  return typeof value === "string" && value.length > 0;
}

function isSafeInt(value: unknown): value is number {
  return typeof value === "number" && Number.isSafeInteger(value) && value >= 0;
}

/** 事件身份沿用平台约束：1–64 字符、不含控制字符；AI 结果按原值精确匹配。 */
function isEventId(value: unknown): value is string {
  return typeof value === "string" && value.length > 0 && value.length <= 64 &&
    !/[\u0000-\u001f\u007f]/.test(value);
}

function hasOnlyKeys(value: Record<string, unknown>, keys: Set<string>): string | null {
  for (const key of Object.keys(value)) {
    if (!keys.has(key)) return `含未知字段: ${key}`;
  }
  return null;
}

function sameContext(a: SegmentQcContext, b: SegmentQcContext): boolean {
  return a.submission_id === b.submission_id &&
    a.round === b.round &&
    a.annotation_digest === b.annotation_digest &&
    a.qc_ref_sha256 === b.qc_ref_sha256;
}

function validateContext(value: unknown, index: number): SegmentQcContext {
  if (!isObject(value)) throw new SegmentQcError("malformed_context", index, "上下文必须是对象");
  const strHidden = hasOnlyKeys(value, kContextKeys);
  if (strHidden !== null) throw new SegmentQcError("malformed_context", index, strHidden);
  if (!isNonEmptyString(value.submission_id)) {
    throw new SegmentQcError("malformed_context", index, "submission_id 不能为空");
  }
  if (!isSafeInt(value.round)) {
    throw new SegmentQcError("malformed_context", index, "round 必须是非负安全整数");
  }
  if (!isNonEmptyString(value.annotation_digest) || !kSha256Hex.test(value.annotation_digest)) {
    throw new SegmentQcError("malformed_context", index, "annotation_digest 必须是 64 位小写十六进制");
  }
  if (!isNonEmptyString(value.qc_ref_sha256) || !kSha256Hex.test(value.qc_ref_sha256)) {
    throw new SegmentQcError("malformed_context", index, "qc_ref_sha256 必须是 64 位小写十六进制");
  }
  return {
    submission_id: value.submission_id,
    round: value.round,
    annotation_digest: value.annotation_digest,
    qc_ref_sha256: value.qc_ref_sha256,
  };
}

function validateSegments(segments: readonly AnnotationEvent[]): Set<string> {
  const ids = new Set<string>();
  segments.forEach((event, index) => {
    if (!isObject(event)) {
      throw new SegmentQcError("malformed_segment", index, "固定段落必须是对象");
    }
    if (!isEventId(event.event_id)) {
      throw new SegmentQcError("malformed_segment", index, "固定段落缺少合法 event_id");
    }
    if (ids.has(event.event_id)) {
      throw new SegmentQcError("malformed_segment", index, "固定段落 event_id 重复");
    }
    if (event.kind !== "interval" && event.kind !== "point") {
      throw new SegmentQcError("malformed_segment", index, "固定段落 kind 只能是 interval 或 point");
    }
    if (!isSafeInt(event.start_us) || !isSafeInt(event.end_us)) {
      throw new SegmentQcError("malformed_segment", index, "固定段落时间必须是非负安全整数微秒");
    }
    if (event.kind === "interval" && event.start_us >= event.end_us) {
      throw new SegmentQcError("malformed_segment", index, "区间段落要求 start_us < end_us");
    }
    if (event.kind === "point" && event.start_us !== event.end_us) {
      throw new SegmentQcError("malformed_segment", index, "瞬时段落要求 start_us == end_us");
    }
    ids.add(event.event_id);
  });
  return ids;
}

function validateLocator(value: unknown, index: number): SegmentQcEvidenceLocator {
  if (!isObject(value)) {
    throw new SegmentQcError("malformed_evidence", index, "证据 locator 必须是对象");
  }
  const strHidden = hasOnlyKeys(value, kLocatorKeys);
  if (strHidden !== null) throw new SegmentQcError("malformed_evidence", index, strHidden);
  if (!isSafeInt(value.time_us)) {
    throw new SegmentQcError("malformed_evidence", index, "证据 locator.time_us 必须是非负安全整数");
  }
  if (value.camera_key !== undefined && typeof value.camera_key !== "string") {
    throw new SegmentQcError("malformed_evidence", index, "camera_key 必须是字符串");
  }
  if (value.frame_index !== undefined && !isSafeInt(value.frame_index)) {
    throw new SegmentQcError("malformed_evidence", index, "frame_index 必须是非负安全整数");
  }
  if (value.stream !== undefined && typeof value.stream !== "string") {
    throw new SegmentQcError("malformed_evidence", index, "stream 必须是字符串");
  }
  if (value.record_index !== undefined && !isSafeInt(value.record_index)) {
    throw new SegmentQcError("malformed_evidence", index, "record_index 必须是非负安全整数");
  }
  const locator: SegmentQcEvidenceLocator = { time_us: value.time_us };
  if (value.camera_key !== undefined) locator.camera_key = value.camera_key;
  if (value.frame_index !== undefined) locator.frame_index = value.frame_index;
  if (value.stream !== undefined) locator.stream = value.stream;
  if (value.record_index !== undefined) locator.record_index = value.record_index;
  return locator;
}

function validateEvidence(value: unknown, index: number): SegmentQcEvidence {
  if (!isObject(value)) {
    throw new SegmentQcError("malformed_evidence", index, "证据必须是对象");
  }
  const strHidden = hasOnlyKeys(value, kEvidenceKeys);
  if (strHidden !== null) throw new SegmentQcError("malformed_evidence", index, strHidden);
  if (!isNonEmptyString(value.evidence_id)) {
    throw new SegmentQcError("malformed_evidence", index, "evidence_id 不能为空");
  }
  if (!isNonEmptyString(value.sha256) || !kSha256Hex.test(value.sha256)) {
    throw new SegmentQcError("malformed_evidence", index, "证据 sha256 必须是 64 位小写十六进制");
  }
  if (value.path !== undefined && typeof value.path !== "string") {
    throw new SegmentQcError("malformed_evidence", index, "path 必须是字符串");
  }
  const locator = validateLocator(value.locator, index);
  const evidence: SegmentQcEvidence = {
    evidence_id: value.evidence_id,
    sha256: value.sha256,
    locator,
  };
  if (value.path !== undefined) evidence.path = value.path;
  return evidence;
}

/** 安全清洗：去控制字符、合并空白、截断到 512 字符；空串回落到固定文案。 */
function safeMessage(value: unknown, fallback: string): string {
  if (typeof value !== "string") return fallback;
  const strClean = value
    .replace(/[\u0000-\u001f\u007f]+/g, " ")
    .replace(/\s+/g, " ")
    .trim();
  if (strClean === "") return fallback;
  return strClean.length > 512 ? `${strClean.slice(0, 511)}…` : strClean;
}

const kDefaultResultMessage: Record<SegmentQcResultCode, string> = {
  SUPPORTED: "AI 结论：支持该段落；不代表正式通过。",
  PROBLEM: "AI 结论：发现可能需要处理的问题。",
  INSUFFICIENT_EVIDENCE: "AI 结论：证据不足，无法形成有效结论。",
};
const kNotCheckedMessage = "该段落尚未检查；没有 AI 结论。";
const kTimeoutMessage = "该段落的 AI 检查超时；没有 AI 结论。";
const kStaleMessage = "结果来自旧 submission/round/digest，已过期；不能作为当前结论。";

function validateResult(value: unknown, index: number): SegmentQcResult {
  if (!isObject(value)) {
    throw new SegmentQcError("malformed_result", index, "结果必须是对象");
  }
  const strHidden = hasOnlyKeys(value, kResultKeys);
  if (strHidden !== null) throw new SegmentQcError("malformed_result", index, strHidden);
  if (!isEventId(value.event_id)) {
    throw new SegmentQcError("malformed_result", index, "结果缺少合法 event_id");
  }
  if (typeof value.result !== "string" ||
      !(kSegmentQcResultCodes as readonly string[]).includes(value.result)) {
    throw new SegmentQcError(
      "invalid_result", index,
      "result 只能是 SUPPORTED/PROBLEM/INSUFFICIENT_EVIDENCE",
    );
  }
  const result = value.result as SegmentQcResultCode;
  if (typeof value.message !== "string") {
    throw new SegmentQcError("malformed_result", index, "message 必须是字符串");
  }
  if (!Array.isArray(value.evidence)) {
    throw new SegmentQcError("malformed_result", index, "evidence 必须是数组");
  }
  const evidence = value.evidence.map((item, i) => validateEvidence(item, i));
  if ((result === "SUPPORTED" || result === "PROBLEM") && evidence.length === 0) {
    throw new SegmentQcError(
      "result_requires_evidence", index,
      `${result} 结果必须带至少一条可定位证据`,
    );
  }
  const context = validateContext(value.context, index);
  return {
    event_id: value.event_id,
    result,
    message: safeMessage(value.message, kDefaultResultMessage[result]),
    evidence,
    context,
  };
}

/**
 * 构建逐个固定段落的 AI QC 视图。
 *
 * 每个输入段落恰好一行：有结果则按精确 event_id 对齐并判断 CURRENT/STALE；
 * 无结果但已超时 → TIMEOUT；其余 → NOT_CHECKED。未匹配结果单独列出。
 *
 * @param jsInput 固定段落、结果、超时集合与当前固定基准。
 * @returns 紧凑结论与可定位证据链接。
 * @throws SegmentQcError 输入/上下文/结果/证据不合法。
 */
export function buildSegmentQcView(jsInput: SegmentQcInput): SegmentQcView {
  if (!isObject(jsInput)) {
    throw new SegmentQcError("malformed_input", null, "输入必须是对象");
  }
  if (!Array.isArray(jsInput.segments) || !Array.isArray(jsInput.results)) {
    throw new SegmentQcError("malformed_input", null, "segments/results 必须是数组");
  }
  const current = validateContext(jsInput.current_context, 0);
  const segmentIds = validateSegments(jsInput.segments);
  const setTimedOut = new Set<string>();
  (jsInput.timed_out_event_ids ?? []).forEach((strId, index) => {
    if (!isEventId(strId)) {
      throw new SegmentQcError("malformed_input", index, "timed_out_event_ids 必须是合法 event_id");
    }
    setTimedOut.add(strId);
  });

  const mapResults = new Map<string, SegmentQcResult>();
  jsInput.results.forEach((value, index) => {
    const result = validateResult(value, index);
    if (mapResults.has(result.event_id)) {
      throw new SegmentQcError("duplicate_result", index, "同一 event_id 只能有一条 QC 结果");
    }
    mapResults.set(result.event_id, result);
  });

  const rows: SegmentQcRow[] = [];
  for (const event of jsInput.segments) {
    const result = mapResults.get(event.event_id);
    if (result !== undefined) {
      const bStale = !sameContext(result.context, current);
      const evidence = result.evidence.map((item) => ({
        ...item,
        locator: { ...item.locator },
      }));
      rows.push({
        event_id: event.event_id,
        event,
        state: bStale ? "STALE" : "CURRENT",
        conclusion: result.result,
        conclusion_text: kSegmentQcConclusionText[result.result],
        message: bStale ? kStaleMessage : result.message,
        evidence,
        seek_us: evidence.length > 0 ? evidence[0].locator.time_us : null,
      });
      continue;
    }
    if (setTimedOut.has(event.event_id)) {
      rows.push({
        event_id: event.event_id,
        event,
        state: "CURRENT",
        conclusion: "TIMEOUT",
        conclusion_text: kSegmentQcConclusionText.TIMEOUT,
        message: kTimeoutMessage,
        evidence: [],
        seek_us: null,
      });
      continue;
    }
    rows.push({
      event_id: event.event_id,
      event,
      state: "CURRENT",
      conclusion: "NOT_CHECKED",
      conclusion_text: kSegmentQcConclusionText.NOT_CHECKED,
      message: kNotCheckedMessage,
      evidence: [],
      seek_us: null,
    });
  }

  const vUnmatched: string[] = [];
  for (const strId of mapResults.keys()) {
    if (!segmentIds.has(strId)) vUnmatched.push(strId);
  }

  return { rows, unmatched_result_event_ids: vUnmatched };
}
