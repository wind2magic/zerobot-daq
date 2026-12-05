/**
 * 结项闭包的计划反馈（Phase 3）纯逻辑：
 * - 模板/回执的安全读取；
 * - 固定闭包导出里的真实 batch 选择；
 * - 反馈固定文件引用与 reason 的表单校验/请求体拼装。
 *
 * 边界：
 * - 模板 `.artifact` 只是可下载、可发布的 AL JSON，平台不会自动发布或提交；
 * - 回执里的 AL 历史入账与 CT 任务计数分开显示，不把两者相加/替换。
 */

import {
  type FixedArtifact, type PlanRef, byteLength, kMaxTextBytes, num, obj, parseArtifact, text,
} from "./model";
import { readPlanRef } from "./planSource";

/** batch_id：网关要求非空、<=128 字节、无控制字符。 */
export function isBatchId(v: unknown): v is string {
  if (typeof v !== "string" || v === "" || byteLength(v) > 128) return false;
  for (let i = 0; i < v.length; i += 1) {
    const nCode = v.charCodeAt(i);
    if (nCode < 0x20 || nCode === 0x7f) return false;
  }
  return true;
}

/** 反馈模板响应；`artifact` 是冻结的 AL JSON 对象，不是已发布包的固定引用。 */
export interface PlanFeedbackTemplate {
  collection_task_id: string;
  closure_id: string;
  batch_id: string;
  plan_ref: PlanRef | null;
  artifact: unknown;
  raw: Record<string, unknown>;
}

export function readPlanFeedbackTemplate(v: unknown): PlanFeedbackTemplate | null {
  const js = obj(v);
  const strBatch = text(js.batch_id);
  if (!isBatchId(strBatch)) return null;
  return {
    collection_task_id: text(js.collection_task_id),
    closure_id: text(js.closure_id),
    batch_id: strBatch,
    plan_ref: readPlanRef(js.plan_ref),
    artifact: js.artifact,
    raw: js,
  };
}

/** AL 复采进度的一项；只照服务端字段展示，不跨组求和。 */
export interface PlanFeedbackProgress {
  task_id: string;
  scene_id: string;
  recollection_target: number | null;
  historical_qualified_count: number | null;
  historical_remaining_target: number | null;
  current_valid_count: number | null;
  current_invalid_count: number | null;
  current_unknown_count: number | null;
  qualified_count: number | null;
  remaining_target: number | null;
}

function optionalCount(v: unknown): number | null {
  const n = num(v);
  return n !== null && Number.isSafeInteger(n) ? n : null;
}

export function readPlanFeedbackProgress(v: unknown): PlanFeedbackProgress[] {
  if (!Array.isArray(v)) return [];
  const arrOut: PlanFeedbackProgress[] = [];
  for (const rawItem of v) {
    const js = obj(rawItem);
    arrOut.push({
      task_id: text(js.task_id),
      scene_id: text(js.scene_id),
      recollection_target: optionalCount(js.recollection_target),
      historical_qualified_count: optionalCount(js.historical_qualified_count),
      historical_remaining_target: optionalCount(js.historical_remaining_target),
      current_valid_count: optionalCount(js.current_valid_count),
      current_invalid_count: optionalCount(js.current_invalid_count),
      current_unknown_count: optionalCount(js.current_unknown_count),
      qualified_count: optionalCount(js.qualified_count),
      remaining_target: optionalCount(js.remaining_target),
    });
  }
  return arrOut;
}

/** 反馈回执；`record_seq` 是 AL 账本序号，不是 CT 任务计数。 */
export interface PlanFeedbackReceipt {
  record_seq: number | null;
  plan_id: string;
  revision: number | null;
  batch_id: string;
  closure_id: string;
  counts_toward_target: boolean | null;
  credited_count: number | null;
  unverified_count: number | null;
  progress: PlanFeedbackProgress[];
  raw: Record<string, unknown>;
}

export function readPlanFeedbackReceipt(v: unknown): PlanFeedbackReceipt | null {
  const js = obj(v);
  const nRecordSeq = num(js.record_seq);
  const nRevision = num(js.revision);
  const jsCredit = obj(js.credit);
  const arrCredited = Array.isArray(jsCredit.credited) ? jsCredit.credited : [];
  const arrUnverified = Array.isArray(jsCredit.unverified) ? jsCredit.unverified : [];
  const bCounts = typeof js.counts_toward_target === "boolean" ? js.counts_toward_target : null;
  return {
    record_seq: nRecordSeq !== null && Number.isSafeInteger(nRecordSeq) && nRecordSeq >= 1 ? nRecordSeq : null,
    plan_id: text(js.plan_id),
    revision: nRevision !== null && Number.isSafeInteger(nRevision) && nRevision >= 1 ? nRevision : null,
    batch_id: text(js.batch_id),
    closure_id: text(js.closure_id),
    counts_toward_target: bCounts,
    credited_count: Array.isArray(jsCredit.credited) ? arrCredited.length : null,
    unverified_count: Array.isArray(jsCredit.unverified) ? arrUnverified.length : null,
    progress: readPlanFeedbackProgress(js.recollection_progress),
    raw: js,
  };
}

/**
 * 从固定结项导出读取真实 batch_id。
 *
 * 只读取 `episodes[].collection_batch_id` 并去重；不生成候选、不从任务目标推算。
 */
export function readClosureBatchIds(v: unknown): string[] {
  const js = obj(v);
  const arrEpisodes = Array.isArray(js.episodes) ? js.episodes : [];
  const setIds = new Set<string>();
  const arrOut: string[] = [];
  for (const rawEpisode of arrEpisodes) {
    const strBatch = text(obj(rawEpisode).collection_batch_id);
    if (!isBatchId(strBatch) || setIds.has(strBatch)) continue;
    setIds.add(strBatch);
    arrOut.push(strBatch);
  }
  return arrOut;
}

export interface PlanFeedbackForm {
  batch_id: string;
  artifact_raw: string;
  reason: string;
}

/** 反馈有效载荷：发布后的固定包引用 + 原因；结项不可变，故无状态版本。 */
export interface PlanFeedbackInput {
  batch_id: string;
  artifact: FixedArtifact;
  reason: string;
}

export function validatePlanFeedbackForm(f: PlanFeedbackForm): {
  ok: boolean; fields: Record<string, string>; artifact?: FixedArtifact;
} {
  const fields: Record<string, string> = {};
  if (!isBatchId(f.batch_id.trim())) fields.batch_id = "batch_id 必须非空且不超过 128 字节。";
  const parsed = parseArtifact(f.artifact_raw);
  if (parsed.value === undefined) fields.artifact_raw = `固定引用无效：${parsed.error ?? ""}`;
  if (f.reason.trim() === "") fields.reason = "填写反馈原因。";
  else if (byteLength(f.reason) > kMaxTextBytes) fields.reason = `反馈原因超过 ${kMaxTextBytes} 字节。`;
  return { ok: Object.keys(fields).length === 0, fields, artifact: parsed.value };
}

export function buildPlanFeedbackBody(
  strBatchId: string,
  artifact: FixedArtifact,
  strReason: string,
): PlanFeedbackInput {
  return {
    batch_id: strBatchId.trim(),
    artifact,
    reason: strReason.trim(),
  };
}

/** 下载模板时使用安全文件名；batch 只作提示，不作为路径。 */
export function planFeedbackFileName(strClosureId: string): string {
  return `plan-feedback-${/^[a-f0-9]{32}$/.test(strClosureId) ? strClosureId : "unknown"}.json`;
}
