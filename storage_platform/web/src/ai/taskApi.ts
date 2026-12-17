/**
 * AI 标注任务的生产 HTTP seam 与结果投影。
 *
 * 只调用已落地的真实端点：
 * - GET  `/v1/ai/capability`
 * - POST `/v1/ai-tasks`
 * - GET  `/v1/ai-tasks/{task_id}/result`
 *
 * 不伪造能力/ready，不调用模型，不保存密钥。GET 结果的 `suggestion_id` 是稳定投影 ID，
 * 不是正式 `event_id`；正式 event_id 按设计 `sha256(JCS({project_id,package_id,
 * episode_id,suggestion_id}))` 前 32hex 派生（与 docs/ai-annotation-qc-design.md §10
 * 的正式导入公式一致），并允许调用方注入摘要实现做测试。
 */

import type { AnnotationEvent, AnnotationLabel } from "../api/client";
import { seg } from "../api/keys";
import {
  buildAiDraftTimeline, toAiDraftItems,
  type AiDraftDismissal, type AiDraftItem, type AiDraftProvenance, type AiDraftTimeline,
} from "./draftTimeline";
import { kSegmentQcConclusionText } from "./segmentQc";
import type { SegmentQcConclusion, SegmentQcEvidence } from "./segmentQc";
import type { AiSegmentQcPanelRow } from "./AiSegmentQcPanel";

export type AiTaskModality = "action" | "image" | "state" | "text";

/** GET /v1/ai/capability；可选字段是生产 readiness 所需的后端投影扩展。 */
export interface AiCapability {
  enabled: boolean;
  profile_enabled: boolean;
  annotation_enabled: boolean;
  qc_enabled: boolean;
  command_version: number;
  protocols: string[];
  output_modes: string[];
  limits: Record<string, unknown>;
  /** 当前 OpenAI 配置 revision；缺失时不能创建任务。 */
  config_revision?: number;
  /** 服务端当前命名端点/模型；用于授权文案，不参与请求。 */
  base_url?: string | null;
  model?: string | null;
  /** 服务端支持的输入模态代码；缺失时不能臆造创建请求。 */
  modalities?: AiTaskModality[];
  /** 后端权威单窗上限（µs）；缺失时不假装可运行。 */
  max_window_us?: number;
  /** 后端权威单窗候选上限；仅展示/防御。 */
  max_items?: number;
  /**
   * 生产 QC 激活元数据（CV35）：缺失时按 legacy 夹具路径处理（固定 start=0 的单窗），
   * 存在时创建请求必须原样带上，并按 QC 自己的窗口/条数上限规划。
   */
  qc_activation_policy_digest?: string | null;
  qc_activation_generation?: string | null;
  qc_camera_key?: string | null;
  /** 三路同步整集授权列出的相机（按冻结顺序）。旧单路授权没有该字段。 */
  qc_camera_keys?: string[] | null;
  qc_max_window_us?: number;
  /** 整集模式的任务协议容量；整集始终用实际已发布段落，不以此挑选或截取。 */
  qc_max_items?: number;
  /**
   * `"episode"` 为旧单路整集，`"episode_sync"` 为三路同步整集；两者都不提供窗口选择。
   */
  qc_scope?: string | null;
  /**
   * 服务端是否已开放“按稳定 suggestion_id 原子导入草稿”的生产路径。
   * 只有后端显式返回 true 时才调用 ai-import；缺失/false 时保持既有本地 overlay。
   */
  draft_import_enabled?: boolean;
  activation_policy_digest?: string;
  activation_generation?: string;
  camera_key?: string;
}

export interface AiTaskCreateInput {
  package_id: string;
  source_version: number;
  source_manifest_digest: string;
  episode_index: number;
  task_kind: "ANNOTATION_CANDIDATE" | "QC_ADVISORY";
  start_us: number;
  end_us: number;
  modalities: AiTaskModality[];
  config_revision: number;
  outbound_consent: true;
  /** 只在界面明确确认三路同步整集范围后发送。 */
  qc_scope?: "episode_sync";
  activation_policy_digest?: string;
  activation_generation?: string;
  /** 生产 QC 的固定审核基线；服务端据此拒绝跨 submission/round/qc_ref 的结果。 */
  qc_target?: {
    submission_id: string;
    round: number;
    annotation_digest: string;
    qc_ref_sha256: string;
  };
  /** 生产 QC 必须带当前审核租约；服务端复核权限与租约。 */
  lease_token?: string;
}

export interface AiTaskCreateResponse {
  task_id: string;
  window_id: string;
  revision: number;
  state: string;
  replayed: boolean;
  execution_supported?: boolean;
  admission?: string;
}

export interface AiTaskResultEvidenceRef {
  evidence_id: string;
  sha256: string;
  time_us: number;
  locator?: Record<string, unknown>;
  source?: Record<string, unknown>;
}

export interface AiTaskResultItem {
  ordinal: number;
  suggestion_id: string;
  status: string;
  kind: "interval" | "point";
  // 标签可缺省：此时片段标签由 `note` 承载（服务端要求 note 非空）。
  label_id?: string;
  label_name?: string | null;
  note?: string | null;
  source?: { task_id?: string; window_id?: string; suggestion_id?: string; result_ref?: string };
  start_us: number | null;
  end_us: number | null;
  edge_truncated?: boolean;
  attrs?: { arm?: "left" | "right" | "both" | null; object_id?: string | null } | null;
  rationale?: string | null;
  confidence?: number | null;
  evidence_refs?: AiTaskResultEvidenceRef[];
}

export interface AiTaskResultResponse {
  task_id: string;
  project_id: string;
  window_id: string;
  kind: string;
  task_state: string;
  window_state?: string | null;
  result_ref?: { task_id?: string; window_id?: string; result_digest?: string; result_key?: string } | null;
  result_digest?: string;
  result: Record<string, unknown> | null;
  items?: AiTaskResultItem[];
  limitations?: string[];
  applicable: boolean;
  stale: boolean;
  stale_reason?: string | null;
}

/** QC 成功结果的 GET 投影 item（QC_SEGMENT_REVIEW v2）。 */
export interface AiQcResultEvidenceRef {
  evidence_id: string;
  sha256: string;
  time_us: number;
  locator?: Record<string, unknown>;
  source?: Record<string, unknown>;
}

export interface AiQcResultItem {
  ordinal: number;
  finding_id?: string;
  event_id: string;
  status: "SUPPORTED" | "PROBLEM" | "INSUFFICIENT_EVIDENCE";
  conclusion: string;
  recommendation?: string | null;
  confidence?: number | null;
  start_us?: number | null;
  end_us?: number | null;
  source?: Record<string, unknown>;
  evidence_refs?: AiQcResultEvidenceRef[];
}

export interface AiQcTaskResultResponse extends Omit<AiTaskResultResponse, "items" | "result"> {
  result: Record<string, unknown> | null;
  items?: AiQcResultItem[];
}

export interface AiTaskRequestSender {
  send<T>(strMethod: string, strPath: string, jsOptions?: {
    json?: unknown; idempotencyKey?: string; signal?: AbortSignal;
  }): Promise<T>;
}

export class AiTaskApi {
  constructor(private readonly api: AiTaskRequestSender) {}

  capability(signal?: AbortSignal): Promise<AiCapability> {
    return this.api.send("GET", "/v1/ai/capability", { signal });
  }

  async create(input: AiTaskCreateInput, idempotencyKey: string, signal?: AbortSignal): Promise<AiTaskCreateResponse> {
    if (idempotencyKey.trim() === "") throw new TypeError("Idempotency-Key 不能为空");
    const response = await this.api.send<AiTaskCreateResponse>("POST", "/v1/ai-tasks", {
      json: input, idempotencyKey, signal,
    });
    // 隔离试验可验证任务入队，但后端明确不支持执行时，不能把 201 当成会有结果。
    if (response.execution_supported === false) {
      throw new Error("AI 任务已登记，但当前环境未开放执行，不会产生结果。");
    }
    return response;
  }

  result<T = AiTaskResultResponse>(taskId: string, signal?: AbortSignal): Promise<T> {
    return this.api.send("GET", `/v1/ai-tasks/${seg(taskId)}/result`, { signal });
  }
}

/** JCS 风格的键序稳定 JSON；只用于派生 event_id。 */
function canonicalJson(value: unknown): string {
  if (Array.isArray(value)) return `[${value.map(canonicalJson).join(",")}]`;
  if (value !== null && typeof value === "object") {
    const record = value as Record<string, unknown>;
    return `{${Object.keys(record).sort().map((key) =>
      `${JSON.stringify(key)}:${canonicalJson(record[key])}`).join(",")}}`;
  }
  return JSON.stringify(value);
}

/** 默认派生：与正式导入公式同形；hash-wasm 不依赖安全上下文。 */
export async function deriveAiEventId(
  strProjectId: string,
  strPackageId: string,
  strEpisodeId: string,
  strSuggestionId: string,
): Promise<string> {
  if (!/^[0-9a-f]{32}$/.test(strSuggestionId)) {
    throw new TypeError("suggestion_id 必须是 32 位小写十六进制");
  }
  const { createSHA256 } = await import("hash-wasm");
  const hasher = await createSHA256();
  hasher.init();
  hasher.update(new TextEncoder().encode(canonicalJson({
    project_id: strProjectId,
    package_id: strPackageId,
    episode_id: strEpisodeId,
    suggestion_id: strSuggestionId,
  })));
  return hasher.digest("hex").slice(0, 32);
}

export interface AiResultProjectionContext {
  projectId: string;
  packageId: string;
  episode: number;
  durationUs: number;
  labels: readonly AnnotationLabel[];
  existingEvents: readonly AnnotationEvent[];
  dismissed: readonly AiDraftDismissal[];
}

export interface ProjectedAiResult {
  addedEvents: AnnotationEvent[];
  provenance: AiDraftProvenance[];
  items: AiDraftItem[];
  ignoredCount: number;
  timeline: AiDraftTimeline;
}

export type DeriveAiEventId = (
  projectId: string, packageId: string, episodeId: string, suggestionId: string,
) => Promise<string>;

/**
 * 把 GET result 的稳定投影转成可编辑草稿盒子。
 *
 * - 只接受 ANNOTATION_CANDIDATE、episode 匹配、非 stale 的调用方前置条件。
 * - 无时间/窗口边缘候选不自动插入（需人工补齐/确认），计入 ignored。
 * - rationale/confidence/evidence 不写进正式事件；来源只放 provenance。
 * - 任一条结构非法则整批抛错，调用方不得插入部分结果。
 */
export async function projectAnnotationResult(
  response: AiTaskResultResponse,
  context: AiResultProjectionContext,
  fnDeriveEventId: DeriveAiEventId = deriveAiEventId,
): Promise<ProjectedAiResult> {
  if (response.kind !== "ANNOTATION_CANDIDATE") {
    throw new TypeError("结果不是标注候选任务");
  }
  if (response.project_id !== context.projectId) {
    throw new TypeError("结果项目与当前项目不一致");
  }
  if (!response.result) throw new TypeError("结果正文缺失");
  if (response.result.task_kind !== "ANNOTATION_CANDIDATE") {
    throw new TypeError("结果正文 task_kind 非标注候选");
  }
  const strEpisodeId = String(response.result.episode_id ?? "");
  if (strEpisodeId !== String(context.episode)) {
    throw new TypeError("结果 episode 与当前集不一致");
  }
  const strResultRef = response.result_ref?.result_key ?? response.result_digest ?? "";
  if (strResultRef === "") throw new TypeError("结果缺少固定引用/摘要");
  const items = Array.isArray(response.items) ? response.items : [];
  let nIgnored = 0;
  const candidates: AnnotationEvent[] = [];
  const provenance: AiDraftProvenance[] = [];

  for (const item of items) {
    const strSuggestion = item.source?.suggestion_id ?? item.suggestion_id;
    if (!/^[0-9a-f]{32}$/.test(strSuggestion)) {
      throw new TypeError(`候选 ${item.ordinal} 缺少稳定 suggestion_id`);
    }
    if (item.start_us === null || item.end_us === null || item.edge_truncated === true) {
      nIgnored += 1;
      continue;
    }
    if (item.kind !== "interval" && item.kind !== "point") {
      throw new TypeError(`候选 ${item.ordinal} kind 非法`);
    }
    const strEventId = await fnDeriveEventId(
      response.project_id, context.packageId, strEpisodeId, strSuggestion);
    if (!/^[0-9a-f]{32}$/.test(strEventId)) {
      throw new TypeError("派生 event_id 非 32 位小写十六进制");
    }
    const jsAttrs: { arm?: "left" | "right" | "both"; object_id?: string } = {};
    if (item.attrs?.arm === "left" || item.attrs?.arm === "right" ||
        item.attrs?.arm === "both") {
      jsAttrs.arm = item.attrs.arm;
    }
    if (typeof item.attrs?.object_id === "string" && item.attrs.object_id !== "") {
      jsAttrs.object_id = item.attrs.object_id;
    }
    const strLabelId = typeof item.label_id === "string" ? item.label_id : "";
    const strNote = typeof item.note === "string" ? item.note : "";
    if (strLabelId === "" && strNote.trim() === "") {
      // 无项目标签时 note 就是片段标签；空 note 无法在提交前提升为标签。
      throw new TypeError(`候选 ${item.ordinal} 缺少 label_id 且没有非空 note`);
    }
    candidates.push({
      event_id: strEventId,
      kind: item.kind,
      ...(strLabelId !== "" ? { label_id: strLabelId } : {}),
      ...(typeof item.label_name === "string" ? { label_name: item.label_name } : {}),
      start_us: item.start_us,
      end_us: item.end_us,
      ...(strNote !== "" ? { note: strNote } : {}),
      ...(Object.keys(jsAttrs).length > 0 ? { attrs: jsAttrs } : {}),
    });
    provenance.push({
      event_id: strEventId,
      task_id: response.task_id,
      window_id: response.window_id,
      suggestion_id: strSuggestion,
      result_ref: strResultRef,
      import_action: item.status === "ADJUST" ? "ADJUST" : "ACCEPT",
    });
  }

  const timeline = buildAiDraftTimeline({
    task_id: response.task_id,
    candidates,
    provenance,
    existing_events: context.existingEvents,
    dismissed: context.dismissed,
    labels: context.labels,
    duration_us: context.durationUs,
  });
  const addedIds = new Set(timeline.provenance.map((row) => row.event_id));
  const addedEvents = timeline.events.filter((event) => addedIds.has(event.event_id));
  return {
    addedEvents,
    provenance: timeline.provenance,
    items: toAiDraftItems(timeline),
    ignoredCount: nIgnored + timeline.skipped.length,
    timeline,
  };
}

/** 单窗 QC 规划：只纳入完全落在安全边界内的段落，避免截断事件。 */
export interface QcWindowPlan {
  start_us: number;
  end_us: number;
  included: AnnotationEvent[];
  not_checked_count: number;
  bSafe: boolean;
}

/**
 * 规划一个不裁剪任何事件、且不超过 maxWindowUs / maxSegments 的 QC 窗口。
 *
 * - 起点固定 0；终点只取 maxEnd 或事件 start/end 边界，确保没有事件跨边界。
 * - crossing 事件会使该边界不安全；继续尝试更小的安全边界。
 * - 无法找到包含至少一段的安全边界时 bSafe=false，调用方不得创建任务或声称已检查。
 */
export function planQcWindow(
  segments: readonly AnnotationEvent[],
  durationUs: number,
  maxWindowUs: number,
  maxSegments = 200,
): QcWindowPlan {
  const vValid = segments.filter((event) =>
    Number.isSafeInteger(event.start_us) && Number.isSafeInteger(event.end_us) &&
    event.start_us >= 0 && event.end_us >= event.start_us &&
    event.end_us <= durationUs);
  if (!Number.isSafeInteger(durationUs) || durationUs <= 0 ||
      !Number.isSafeInteger(maxWindowUs) || maxWindowUs <= 0 ||
      !Number.isSafeInteger(maxSegments) || maxSegments <= 0) {
    return { start_us: 0, end_us: 0, included: [], not_checked_count: segments.length, bSafe: false };
  }
  const nMaxEnd = Math.min(durationUs, maxWindowUs);
  const setBoundaries = new Set<number>([nMaxEnd]);
  for (const event of vValid) {
    if (event.start_us > 0 && event.start_us <= nMaxEnd) setBoundaries.add(event.start_us);
    if (event.end_us > 0 && event.end_us <= nMaxEnd) setBoundaries.add(event.end_us);
  }
  for (const nEnd of [...setBoundaries].sort((a, b) => b - a)) {
    if (nEnd <= 0) continue;
    const bNoClip = vValid.every((event) => event.end_us <= nEnd || event.start_us >= nEnd);
    if (!bNoClip) continue;
    const included = vValid.filter((event) => event.end_us <= nEnd);
    if (included.length === 0 || included.length > maxSegments) continue;
    return {
      start_us: 0,
      end_us: nEnd,
      included,
      not_checked_count: segments.length - included.length,
      bSafe: true,
    };
  }
  return { start_us: 0, end_us: 0, included: [], not_checked_count: segments.length, bSafe: false };
}

/**
 * 后端窗口归属规则：严格交集 `end > startBound && start < endBound`。
 * 边界上的点事件（start==end==bound）不属于任何一侧，必须由调用方避开。
 */
export function qcWindowContains(
  event: AnnotationEvent,
  nStartBound: number,
  nEndBound: number,
): boolean {
  return event.end_us > nStartBound && event.start_us < nEndBound;
}

/** 段落被窗口完整包含（不裁剪）：区间需 start>=s 且 end<=e；点需严格落在内部。 */
function fullyInsideWindow(
  event: AnnotationEvent,
  nStartBound: number,
  nEndBound: number,
): boolean {
  if (event.start_us === event.end_us) {
    return event.start_us > nStartBound && event.start_us < nEndBound;
  }
  return event.start_us >= nStartBound && event.end_us <= nEndBound;
}

/**
 * 边界是否安全：落在某个区间内部会把它裁成两半；压在点事件上会让它两侧都收不到。
 */
function isSafeQcBoundary(nBound: number, vEvents: readonly AnnotationEvent[]): boolean {
  for (const event of vEvents) {
    if (event.start_us < nBound && nBound < event.end_us) return false;
    if (event.start_us === event.end_us && event.start_us === nBound) return false;
  }
  return true;
}

function isValidQcSegment(event: AnnotationEvent, nDurationUs: number): boolean {
  return Number.isSafeInteger(event.start_us) && Number.isSafeInteger(event.end_us) &&
    event.start_us >= 0 && event.end_us >= event.start_us &&
    event.end_us <= nDurationUs;
}

/** 一个可选择的 QC 窗口：后端按严格交集只会收到 `included`，且全部完整包含。 */
export interface QcWindowCandidate {
  /** 确定性 ID（同一基线下稳定），用于选择与 pin/consent 冻结。 */
  window_id: string;
  start_us: number;
  end_us: number;
  included: AnnotationEvent[];
}

export interface QcWindowsPlan {
  windows: QcWindowCandidate[];
  /** 结构非法或无法无裁剪覆盖的段落；调用方必须按未检查展示，不得声称已检查。 */
  uncheckable: AnnotationEvent[];
  total_segments: number;
}

/**
 * 把已提交段落确定性地划分成若干可运行窗口（生产 QC 多窗路径）。
 *
 * - 边界只取安全边界（不落在任何区间内部、不压在点事件上），因此后端严格交集
 *   收到的段落必然全部完整包含，绝不裁剪。
 * - 后端在窗口起点与终点都排除点事件：点事件用 ±1µs 的安全边界垫进窗口内部；
 *   垫不进去（例如点在 0 或会突破权威上限）就进入 `uncheckable`，不声称覆盖。
 * - 每个窗口满足 `end-start <= maxWindowUs` 且 `included.length <= maxItems`。
 * - 贪心从最左未分配段落开始，取“覆盖最多未分配段落、其次更远”的终点；同一段落
 *   只属于一个窗口（真正的分区，不重复计费）。
 * - 任何无法无裁剪覆盖的段落进入 `uncheckable`，调用方按 NOT_CHECKED 展示。
 */
export function planQcWindows(
  segments: readonly AnnotationEvent[],
  durationUs: number,
  maxWindowUs: number,
  maxItems: number,
): QcWindowsPlan {
  const nTotal = segments.length;
  if (!Number.isSafeInteger(durationUs) || durationUs <= 0 ||
      !Number.isSafeInteger(maxWindowUs) || maxWindowUs <= 0 ||
      !Number.isSafeInteger(maxItems) || maxItems <= 0) {
    return { windows: [], uncheckable: [...segments], total_segments: nTotal };
  }
  const vValid = segments.filter((event) => isValidQcSegment(event, durationUs));
  const vInvalid = segments.filter((event) => !isValidQcSegment(event, durationUs));
  const vSorted = [...vValid].sort((a, b) =>
    a.start_us - b.start_us || a.end_us - b.end_us ||
    (a.event_id < b.event_id ? -1 : a.event_id > b.event_id ? 1 : 0));
  const setBounds = new Set<number>([0, durationUs]);
  for (const event of vSorted) {
    setBounds.add(event.start_us);
    setBounds.add(event.end_us);
    // 后端在窗口起点与终点都排除点事件：给点事件补 ±1µs 的候选边界，
    // 让它能严格落在窗口内部（仍受安全边界与权威上限约束）。
    if (event.start_us === event.end_us) {
      if (event.start_us - 1 >= 0) setBounds.add(event.start_us - 1);
      if (event.start_us + 1 <= durationUs) setBounds.add(event.start_us + 1);
    }
  }
  const vSafe = [...setBounds]
    .filter((nBound) => nBound >= 0 && nBound <= durationUs && isSafeQcBoundary(nBound, vSorted))
    .sort((a, b) => a - b);

  const setAssigned = new Set<string>();
  const vWindows: QcWindowCandidate[] = [];
  const vUncheckable: AnnotationEvent[] = [...vInvalid];
  for (const event of vSorted) {
    if (setAssigned.has(event.event_id)) continue;
    const bPoint = event.start_us === event.end_us;
    // 起点：不超过该段落起点的最大安全边界（点事件必须严格在其之前）。
    const vStarts = vSafe.filter((nBound) =>
      (bPoint ? nBound < event.start_us : nBound <= event.start_us));
    if (vStarts.length === 0) {
      setAssigned.add(event.event_id);
      vUncheckable.push(event);
      continue;
    }
    const nStart = vStarts[vStarts.length - 1];
    let jsBest: { nEnd: number; vMembers: AnnotationEvent[] } | null = null;
    for (const nEnd of vSafe) {
      if (nEnd <= nStart) continue;
      if (nEnd - nStart > maxWindowUs) break;
      const vMembers = vSorted.filter((item) => fullyInsideWindow(item, nStart, nEnd));
      if (vMembers.length === 0 || vMembers.length > maxItems) continue;
      if (!vMembers.includes(event)) continue;
      // 保持分区：已分配给更早窗口的段落不再重复覆盖。
      if (vMembers.some((item) => setAssigned.has(item.event_id))) continue;
      if (jsBest === null || vMembers.length > jsBest.vMembers.length) {
        jsBest = { nEnd, vMembers };
      }
    }
    if (jsBest === null) {
      setAssigned.add(event.event_id);
      vUncheckable.push(event);
      continue;
    }
    for (const item of jsBest.vMembers) setAssigned.add(item.event_id);
    vWindows.push({
      window_id: `qcw-${nStart}-${jsBest.nEnd}-${jsBest.vMembers.length}`,
      start_us: nStart,
      end_us: jsBest.nEnd,
      included: jsBest.vMembers,
    });
  }
  return { windows: vWindows, uncheckable: vUncheckable, total_segments: nTotal };
}

/** 整集模式（`qc_scope: "episode"`）的规划结果：要么整集一次发，要么明确拒绝。 */
export interface QcEpisodePlan {
  bSafe: boolean;
  start_us: number;
  end_us: number;
  included: AnnotationEvent[];
  /** 不能被检查的段落；整集模式不允许只发一部分，所以它们导致整体拒绝。 */
  blocked: AnnotationEvent[];
  strReason: string | null;
  total_segments: number;
}

function formatQcSeconds(nUs: number): string {
  return `${(nUs / 1_000_000).toFixed(3)} s`;
}

/**
 * 整集模式规划：窗口固定为 `0..durationUs`，要求**所有**已发布段落都能被检查。
 *
 * - 旧整集模式的严格交集排除两端的点事件；三路同步模式使用 [0, duration)，包含 0。
 *   无法覆盖的段落导致整体拒绝，不退回到部分窗口。
 * - 任何段落时间非法、整集时长超过授权 `maxWindowUs`、总量超过任务协议容量 `maxItems` 都拒绝，
 *   并给出具体原因；不做静默的部分发送。
 */
export function planEpisodeQcWindow(
  segments: readonly AnnotationEvent[],
  durationUs: number,
  maxWindowUs: number,
  maxItems: number,
  bAllowPointAtStart = false,
): QcEpisodePlan {
  const nTotal = segments.length;
  const nEnd = Number.isSafeInteger(durationUs) && durationUs > 0 ? durationUs : 0;
  const fail = (strReason: string, vBlocked: AnnotationEvent[]): QcEpisodePlan => ({
    bSafe: false, start_us: 0, end_us: nEnd, included: [], blocked: vBlocked,
    strReason, total_segments: nTotal,
  });
  if (nEnd === 0) {
    return fail("本集时长无效，无法按整集发送。", [...segments]);
  }
  if (!Number.isSafeInteger(maxWindowUs) || maxWindowUs <= 0 ||
      !Number.isSafeInteger(maxItems) || maxItems <= 0) {
    return fail("能力响应缺少权威 qc_max_window_us / qc_max_items，不能按整集发送。",
      [...segments]);
  }
  if (nTotal === 0) {
    return fail("本集没有可检查的已发布段落。", []);
  }
  const vInvalid = segments.filter((event) => !isValidQcSegment(event, durationUs) ||
    (bAllowPointAtStart && (event.kind === "point") !== (event.start_us === event.end_us)));
  if (vInvalid.length > 0) {
    return fail(
      `有 ${vInvalid.length} 个段落时间字段非法，无法检查；整集模式不会只发送一部分。`,
      vInvalid,
    );
  }
  const vEdgePoints = segments.filter((event) => event.start_us === event.end_us &&
    ((!bAllowPointAtStart && event.start_us === 0) || event.start_us >= durationUs));
  if (vEdgePoints.length > 0) {
    return fail(
      `有 ${vEdgePoints.length} 个点事件落在窗口${bAllowPointAtStart ? "" : "起点 0 或"}` +
      `终点 ${formatQcSeconds(durationUs)}；授权区间无法包含它们，未创建任务。`,
      vEdgePoints,
    );
  }
  if (durationUs > maxWindowUs) {
    return fail(
      `整集时长 ${formatQcSeconds(durationUs)} 超过授权单窗上限 ` +
      `${formatQcSeconds(maxWindowUs)}；整集模式不会退回到部分窗口。`,
      [],
    );
  }
  if (nTotal > maxItems) {
    return fail(
      `整集有 ${nTotal} 段，超过当前服务单次任务可处理的 ${maxItems} 段；不会截掉其余标注。`,
      [],
    );
  }
  return {
    bSafe: true, start_us: 0, end_us: durationUs, included: [...segments],
    blocked: [], strReason: null, total_segments: nTotal,
  };
}

function qcEvidenceLocator(ref: AiQcResultEvidenceRef): {
  time_us: number;
  camera_key?: string;
  frame_index?: number;
  stream?: string;
  record_index?: number;
} {
  const locator = ref.locator ?? {};
  if (!Number.isSafeInteger(ref.time_us) || ref.time_us < 0) {
    throw new TypeError("QC 证据缺少有效 time_us");
  }
  const jsOut: { time_us: number; camera_key?: string; frame_index?: number;
                 stream?: string; record_index?: number } = { time_us: ref.time_us };
  const strCamera = typeof locator.camera_key === "string" ? locator.camera_key
    : (typeof ref.source?.camera_key === "string" ? ref.source.camera_key : undefined);
  if (strCamera !== undefined) jsOut.camera_key = strCamera;
  if (typeof locator.frame_index === "number" && Number.isSafeInteger(locator.frame_index) &&
      locator.frame_index >= 0) jsOut.frame_index = locator.frame_index;
  if (typeof locator.stream === "string") jsOut.stream = locator.stream;
  if (typeof locator.record_index === "number" &&
      Number.isSafeInteger(locator.record_index) && locator.record_index >= 0) {
    jsOut.record_index = locator.record_index;
  }
  return jsOut;
}

/**
 * 把 QC GET 投影成面板行。
 *
 * - 固定 expected segments 是任务窗口内完整包含的段落；结果缺任何一段都显示
 *   NOT_CHECKED，绝不把缺失当成通过。
 * - 结果含外来 event_id 直接抛错，不展示未请求段落。
 * - stale 结果仍可展示原 status，但所有行 state=STALE；调用方还应显示 stale 提示。
 * - 只接受 SUPPORTED/PROBLEM/INSUFFICIENT_EVIDENCE，不推断 APPROVED/PASS/score。
 */
export function projectQcResult(
  response: AiQcTaskResultResponse,
  expectedSegments: readonly AnnotationEvent[],
): AiSegmentQcPanelRow[] {
  if (response.result === null) {
    if (!response.stale) throw new TypeError("QC 结果正文缺失");
    return expectedSegments.map((event) => ({
      event_id: event.event_id,
      event,
      state: "STALE" as const,
      conclusion: "NOT_CHECKED" as const,
      conclusion_text: kSegmentQcConclusionText.NOT_CHECKED,
      message: "结果已过期且没有可用正文，不能视为通过。",
      evidence: [],
      seek_us: null,
    }));
  }
  if (response.result.task_kind !== "QC_SEGMENT_REVIEW") {
    throw new TypeError("QC 结果 task_kind 非 QC_SEGMENT_REVIEW");
  }
  const mapItems = new Map<string, AiQcResultItem>();
  for (const item of response.items ?? []) {
    if (!/^[0-9a-f]{32}$/.test(item.event_id)) {
      throw new TypeError("QC 结果 event_id 非法");
    }
    if (mapItems.has(item.event_id)) throw new TypeError("QC 结果 event_id 重复");
    if (item.status !== "SUPPORTED" && item.status !== "PROBLEM" &&
        item.status !== "INSUFFICIENT_EVIDENCE") {
      throw new TypeError("QC 结果 status 非法");
    }
    mapItems.set(item.event_id, item);
  }
  const setExpected = new Set(expectedSegments.map((event) => event.event_id));
  for (const strId of mapItems.keys()) {
    if (!setExpected.has(strId)) throw new TypeError("QC 结果包含未请求的 event_id");
  }
  const bStale = response.stale === true;
  return expectedSegments.map((event) => {
    const item = mapItems.get(event.event_id);
    if (item === undefined) {
      return {
        event_id: event.event_id,
        event,
        state: bStale ? "STALE" : "CURRENT",
        conclusion: "NOT_CHECKED",
        conclusion_text: kSegmentQcConclusionText.NOT_CHECKED,
        message: bStale
          ? "结果已过期且未包含该段落，不能视为通过。"
          : "结果未包含该段落，不能视为通过。",
        evidence: [],
        seek_us: null,
      };
    }
    const evidence: SegmentQcEvidence[] = (item.evidence_refs ?? []).map((ref) => {
      if (typeof ref.evidence_id !== "string" || ref.evidence_id.trim() === "") {
        throw new TypeError("QC 证据缺少 evidence_id");
      }
      if (!/^[0-9a-f]{64}$/.test(ref.sha256)) {
        throw new TypeError("QC 证据 sha256 非法");
      }
      return {
        evidence_id: ref.evidence_id,
        sha256: ref.sha256,
        ...(typeof ref.locator?.path === "string" ? { path: ref.locator.path } : {}),
        locator: qcEvidenceLocator(ref),
      };
    });
    const strStatus = item.status as SegmentQcConclusion;
    return {
      event_id: event.event_id,
      event,
      state: bStale ? "STALE" : "CURRENT",
      conclusion: strStatus,
      conclusion_text: kSegmentQcConclusionText[strStatus],
      message: bStale ? "结果已过期，不能作为当前结论。" : (item.conclusion || "（无结论说明）"),
      recommendation: item.recommendation ?? undefined,
      evidence,
      seek_us: evidence.length > 0 ? evidence[0].locator.time_us : null,
    };
  });
}
