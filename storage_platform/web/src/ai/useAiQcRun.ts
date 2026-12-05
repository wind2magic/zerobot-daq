/**
 * AI 分段 QC 的生产运行 hook。
 *
 * - 固定当前 flow 的 submission/round/annotation_digest/qc_ref/generation 基线与路由；
 *   任一变化即作废旧轮询，迟到结果不展示为当前结论。
 * - 生产 QC 用固定已发布事件。整集授权仅允许一次发送完整集；旧窗口授权才提供分窗。
 * - legacy 夹具（capability 无 qc_activation_*）：保持既有单窗行为（固定 start=0）。
 * - 同一审核基线下跨窗口保留已校验的当前行；未运行/无法覆盖的段落一律显示
 *   NOT_CHECKED，绝不声称整集已检查。
 * - 不提供批准动作；规则 QC 与人工审核按钮仍由既有 QcPanel/WorkflowEpisodePanel 负责。
 */

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import type { AnnotationEvent, ApiClient } from "../api/client";
import { describeApiError } from "../api/client";
import type { QualityFlow } from "../api/workflow";
import { stableQcRefText } from "../quality/actionPayload";
import {
  kEpisodeSyncCameraCount,
  sameAiQcRunScope,
  type AiQcRunProfile,
  type AiQcRunReadiness,
  type AiQcWindowOption,
  type AiSegmentQcPanelRow,
} from "./AiSegmentQcPanel";
import {
  AiTaskApi,
  planEpisodeQcWindow,
  planQcWindow,
  planQcWindows,
  projectQcResult,
  type AiCapability,
  type AiQcTaskResultResponse,
  type AiTaskCreateInput,
  type AiTaskModality,
  type QcWindowCandidate,
} from "./taskApi";
import { kSegmentQcConclusionText, kSegmentQcResultCodes } from "./segmentQc";
import { makeEventId } from "../annotation/model";

export interface AiQcRunOptions {
  api: ApiClient;
  packageId: string;
  version: number;
  episode: number;
  durationUs: number;
  flow: QualityFlow | null;
  /** 当前 flow 的已提交事件；只把窗口内完整包含的段落发给任务。 */
  segments: readonly AnnotationEvent[];
  leaseToken: string | null;
  bHasLease: boolean;
  bCanRun: boolean;
  pollIntervalMs?: number;
  /** 轮询总时限；超过即停止轮询并如实说明未产生结论（不重试创建）。 */
  pollTimeoutMs?: number;
  readinessTimeoutMs?: number;
  fnSleep?: (ms: number) => Promise<void>;
}

export interface AiQcRunResult {
  bFeatureAvailable: boolean;
  readiness: AiQcRunReadiness;
  rows: AiSegmentQcPanelRow[];
  loading: boolean;
  error: string | null;
  staleNotice: string | null;
  scopeNote: string | null;
  authorizeRun: (scope: Readonly<AiQcRunProfile>) => Promise<void>;
  /** 可选择的窗口（确定性划分；每个都满足权威范围与条数上限，绝不裁剪）。 */
  windows: AiQcWindowOption[];
  selectedWindowId: string | null;
  selectWindow: (strWindowId: string) => void;
  /** 已运行覆盖说明；没有运行过任何窗口时为 null，避免暗示未达成的覆盖。 */
  coverageNote: string | null;
  /** 运行中/等待结果时的状态文案；不轮询时为 null（避免无限等待却没有状态）。 */
  statusNote: string | null;
  /** 新一次尝试失败时：保留的旧结论必须标为“上一轮”，不得当成新结论。 */
  previousNotice: string | null;
}

type AiQcRunState =
  | { kind: "idle" }
  | { kind: "running"; message?: string }
  | { kind: "failed"; message: string }
  | { kind: "result"; staleNotice: string | null; taskId: string; windowId: string };

/** 同一审核基线下跨窗口累积的已校验行；基线变化即整体作废。 */
interface AiQcRowsState {
  strBaseline: string;
  map: Map<string, AiSegmentQcPanelRow>;
  bAnyRun: boolean;
  staleNotice: string | null;
}

const kEmptyRows: AiQcRowsState = {
  strBaseline: "", map: new Map(), bAnyRun: false, staleNotice: null,
};

const kDefaultPollMs = 2000;
const kDefaultReadinessTimeoutMs = 15_000;
/** 轮询总时限：队列有界（≤30 分钟），超过即停止并如实说明，不无限等待。 */
const kDefaultPollTimeoutMs = 30 * 60 * 1000;
const kBackendMaxSegments = 200;

function withTimeout<T>(
  promise: Promise<T>,
  nMs: number,
  strMessage: string,
  fnAbort?: () => void,
): Promise<T> {
  if (!Number.isSafeInteger(nMs) || nMs <= 0) return promise;
  return new Promise<T>((resolve, reject) => {
    const nTimer = setTimeout(() => {
      fnAbort?.();
      reject(new Error(strMessage));
    }, nMs);
    promise.then(
      (value) => { clearTimeout(nTimer); resolve(value); },
      (err) => { clearTimeout(nTimer); reject(err); },
    );
  });
}

function safeError(err: unknown): string {
  return describeApiError(err);
}

function isPositiveInt(value: unknown): value is number {
  return typeof value === "number" && Number.isSafeInteger(value) && value > 0;
}

function isSha256(value: unknown): value is string {
  return typeof value === "string" && /^[0-9a-f]{64}$/.test(value);
}

function formatUs(value: number): string {
  if (!Number.isSafeInteger(value) || value < 0) return "未知";
  return `${(value / 1_000_000).toFixed(3)} s`;
}

function isNonEmptyString(value: unknown): value is string {
  return typeof value === "string" && value.trim() !== "";
}

function readSyncQcCameraKeys(value: unknown): string[] | null {
  if (!Array.isArray(value) || value.length !== kEpisodeSyncCameraCount ||
      !value.every((key) => isNonEmptyString(key) && key === key.trim()) ||
      new Set(value).size !== kEpisodeSyncCameraCount) return null;
  return [...value];
}

/** 未运行/无法覆盖的段落：与投影里的缺失段落同构，绝不当作通过。 */
function notCheckedRow(event: AnnotationEvent, strMessage: string): AiSegmentQcPanelRow {
  return {
    event_id: event.event_id,
    event,
    state: "CURRENT",
    conclusion: "NOT_CHECKED",
    conclusion_text: kSegmentQcConclusionText.NOT_CHECKED,
    message: strMessage,
    evidence: [],
    seek_us: null,
  };
}

function toWindowOption(jsWindow: QcWindowCandidate): AiQcWindowOption {
  return {
    window_id: jsWindow.window_id,
    start_us: jsWindow.start_us,
    end_us: jsWindow.end_us,
    segment_count: jsWindow.included.length,
    event_ids: jsWindow.included.map((event) => event.event_id),
  };
}

/** 固定已发布版本的单集视图（只用到 events；不引入新的客户端契约）。 */
interface PinnedEpisodeView {
  events?: unknown;
}

/**
 * 把固定版本的事件规范化成 QC 段落。
 *
 * - 缺稳定 `event_id` 的条目既无法对齐也无法展示：计入 `nUnusable`，调用方据此
 *   fail readiness，绝不静默丢弃，也绝不回退到工作台草稿事件。
 * - 时间字段不合法的条目保留（规划器把它算作无法覆盖 → 未检查）。
 */
function normalizePinnedEvents(vEvents: readonly unknown[]): {
  vSegments: AnnotationEvent[];
  nUnusable: number;
} {
  const vSegments: AnnotationEvent[] = [];
  let nUnusable = 0;
  for (const item of vEvents) {
    if (item === null || typeof item !== "object") { nUnusable += 1; continue; }
    const jsEvent = item as Record<string, unknown>;
    const strId = typeof jsEvent.event_id === "string" ? jsEvent.event_id : "";
    if (strId === "") { nUnusable += 1; continue; }
    vSegments.push({
      event_id: strId,
      kind: jsEvent.kind === "point" ? "point" : "interval",
      label_id: typeof jsEvent.label_id === "string" ? jsEvent.label_id : "",
      ...(typeof jsEvent.label_name === "string" ? { label_name: jsEvent.label_name } : {}),
      start_us: jsEvent.start_us as number,
      end_us: jsEvent.end_us as number,
    });
  }
  return { vSegments, nUnusable };
}

/**
 * capability 里 taskApi 类型尚未声明、但服务端已稳定返回的可选字段。
 *
 * 只按结构读取既有字段（`execution_blocker` / `execution_supported`），不新增请求、
 * 不改 taskApi 契约，也不因为字段缺失就放宽任何门控。
 */
interface AiCapabilityExtras {
  execution_blocker?: unknown;
  execution_supported?: unknown;
}

/**
 * 服务端稳定阻塞原因码 → 下一步说明。
 *
 * 只陈述“本项目当前为什么不能运行”与前置条件，不给任何入口链接；不声称生产路径不存在
 * （CV35 的生产 QC 路径是真实存在的），也不暗示打开旧的隔离执行开关就能让分段质检可运行。
 */
const kBlockerNextSteps: Record<string, string> = {
  ai_feature_disabled:
    "本项目当前没有获得 AI 能力授权。AI 标注授权与 AI 分段质检授权是两份授权；" +
    "仅批准标注外发不会让分段质检可运行。",
  ai_endpoint_profile_not_configured:
    "服务端还没有保存 AI 端点/模型配置，需由平台管理员补齐；补齐后仍以本项目是否获得" +
    "分段质检授权为准。",
  ai_worker_not_registered:
    "需由平台管理员为该项目登记可用的推理 Worker；登记后仍以本项目是否获得分段质检授权为准。",
  ai_protocol_execution_not_implemented:
    "当前协议与契约组合尚未被服务端开放执行，需由平台管理员改用已开放的组合；" +
    "这不代表本项目已获得分段质检授权。",
  ai_isolated_execution_not_enabled:
    "服务端报告未开放隔离执行。这条旧开关不是 AI 分段质检的启用入口，" +
    "打开它不会让本项目的分段质检可运行。",
};
const kUnknownBlockerStep =
  "该阻塞需由平台管理员处理；在本项目获得分段质检授权之前不会出现启动入口。";
/** 本项目未获授权时的统一说明：AI 标注可用 ≠ 分段质检可用。 */
const kNoQcPathStep =
  "本项目当前没有获得 AI 分段质检授权；AI 标注可用并不代表分段质检可用。";
const kStableCodePattern = /^[A-Za-z0-9_.:-]{1,80}$/;

function cleanFieldText(value: string, nMax: number): string | null {
  const strClean = value.replace(/[\u0000-\u001f\u007f]+/g, " ").replace(/\s+/g, " ").trim();
  if (strClean === "") return null;
  return strClean.length > nMax ? `${strClean.slice(0, nMax - 1)}…` : strClean;
}

interface AiQcBlocker {
  code: string | null;
  hint: string | null;
}

/**
 * 读出服务端给出的执行阻塞原因（`execution_blocker` 可能是稳定码字符串，
 * 也可能是 `{code, message}`）；没有就返回空，不臆造原因。
 */
function readCapabilityBlocker(capability: AiCapability | null): AiQcBlocker {
  const vRaw = (capability as unknown as AiCapabilityExtras | null)?.execution_blocker;
  let strCode: string | null = null;
  let strMessage: string | null = null;
  if (typeof vRaw === "string") {
    strCode = cleanFieldText(vRaw, 80);
  } else if (vRaw !== null && typeof vRaw === "object") {
    const jsObject = vRaw as { code?: unknown; message?: unknown };
    if (typeof jsObject.code === "string") strCode = cleanFieldText(jsObject.code, 80);
    if (typeof jsObject.message === "string") strMessage = cleanFieldText(jsObject.message, 160);
  }
  if (strCode === null && strMessage === null) return { code: null, hint: null };
  // 只把稳定码形状的字符串当原因码展示；其余一律按服务端说明处理。
  if (strCode !== null && !kStableCodePattern.test(strCode)) {
    strMessage = strMessage ?? strCode;
    strCode = null;
  }
  const strKnown = strCode !== null ? kBlockerNextSteps[strCode] : undefined;
  const strHint = strKnown
    ?? (strMessage !== null
      ? `服务端说明：${strMessage}；${kUnknownBlockerStep}`
      : kUnknownBlockerStep);
  return { code: strCode, hint: strHint };
}

export function useAiQcRun(jsOptions: AiQcRunOptions): AiQcRunResult {
  const { api, flow, segments } = jsOptions;
  const [capability, setCapability] = useState<AiCapability | null>(null);
  const [manifestDigest, setManifestDigest] = useState<string | null>(null);
  const [bLoadingCapability, setBLoadingCapability] = useState(true);
  const [strLoadError, setStrLoadError] = useState<string | null>(null);
  const [run, setRun] = useState<AiQcRunState>({ kind: "idle" });
  const [strSelectedWindowId, setStrSelectedWindowId] = useState<string | null>(null);
  const [jsRows, setJsRows] = useState<AiQcRowsState>(kEmptyRows);
  // 生产 QC 只用固定已发布版本的事件；绝不回退到工作台/草稿事件。
  const [vPinnedSegments, setVPinnedSegments] = useState<AnnotationEvent[] | null>(null);
  const [strPinnedError, setStrPinnedError] = useState<string | null>(null);
  const [nPinnedUnusable, setNPinnedUnusable] = useState(0);
  const [bLoadingPinned, setBLoadingPinned] = useState(false);

  const runGenRef = useRef(0);
  const apiRef = useRef(api);
  apiRef.current = api;
  // 同一窗口+scope 的创建在途标记：禁止重复创建（不自动重试 create）。
  const createGuardRef = useRef<{ gen: number; scopeKey: string; windowId: string } | null>(null);
  const latestRef = useRef<{
    api: ApiClient;
    flow: QualityFlow | null;
    segments: readonly AnnotationEvent[];
    leaseToken: string | null;
    bHasLease: boolean;
    bCanRun: boolean;
    scopeKey: string;
    readiness: AiQcRunReadiness;
  }>({ api, flow, segments, leaseToken: jsOptions.leaseToken,
       bHasLease: jsOptions.bHasLease, bCanRun: jsOptions.bCanRun,
       scopeKey: "", readiness: { kind: "checking" } });

  const strSubmissionId = typeof flow?.submission_id === "string" ? flow.submission_id : "";
  const nRound = flow?.round ?? 0;
  const strAnnotationDigest = typeof flow?.annotation_digest === "string"
    ? flow.annotation_digest : "";
  const strQcReportSha = typeof flow?.qc_ref?.report_sha256 === "string"
    ? flow.qc_ref.report_sha256 : "";
  const strQcRef = stableQcRefText(flow?.qc_ref);
  const nSourceVersion = isPositiveInt(flow?.annotation_version)
    ? flow.annotation_version : jsOptions.version;
  const nEpisode = typeof flow?.episode_index === "number" ? flow.episode_index : jsOptions.episode;
  const strFlowPackage = typeof flow?.package_id === "string" ? flow.package_id : jsOptions.packageId;
  const strGeneration = String(flow?.generation ?? "legacy");

  // 生产 QC：capability 带 qc_activation_* 元数据；否则保持 legacy 单窗（start=0）。
  const bProductionQc = isNonEmptyString(capability?.qc_activation_policy_digest) &&
    isNonEmptyString(capability?.qc_activation_generation);
  const nMaxWindow = bProductionQc
    ? (isPositiveInt(capability?.qc_max_window_us) ? capability!.qc_max_window_us! : 0)
    : (isPositiveInt(capability?.max_window_us) ? capability!.max_window_us! : 0);
  const nMaxSegments = bProductionQc
    ? (isPositiveInt(capability?.qc_max_items) ? capability!.qc_max_items! : 0)
    : (isPositiveInt(capability?.max_items) ? capability!.max_items! : kBackendMaxSegments);

  // 生产 QC 的段落来源：固定已发布版本（不可变）；legacy 仍用调用方传入的段落。
  const vActiveSegments = bProductionQc ? (vPinnedSegments ?? []) : segments;
  // 三路同步整集是独立授权，不把三路相机从单路配置推导出来。
  const bSyncEpisode = capability?.qc_scope === "episode_sync";
  const bScopeEpisodeDeclared = bSyncEpisode || capability?.qc_scope === "episode";
  const bEpisodeScope = bProductionQc && bScopeEpisodeDeclared;
  const vSyncCameraKeys = useMemo(
    () => bSyncEpisode ? readSyncQcCameraKeys(capability?.qc_camera_keys) : null,
    [bSyncEpisode, capability?.qc_camera_keys],
  );

  const jsWindowsPlan = useMemo(() => {
    if (capability === null || nMaxWindow <= 0 || nMaxSegments <= 0) return null;
    if (bEpisodeScope) {
      const jsEpisode = planEpisodeQcWindow(
        vActiveSegments, jsOptions.durationUs, nMaxWindow, nMaxSegments, bSyncEpisode);
      return {
        windows: jsEpisode.bSafe ? [{
          window_id: `qcw-episode-0-${jsEpisode.end_us}-${jsEpisode.included.length}`,
          start_us: jsEpisode.start_us,
          end_us: jsEpisode.end_us,
          included: jsEpisode.included,
        }] : [],
        uncheckable: jsEpisode.blocked,
        total_segments: vActiveSegments.length,
        strReason: jsEpisode.strReason,
      };
    }
    if (bProductionQc) {
      return { ...planQcWindows(vActiveSegments, jsOptions.durationUs, nMaxWindow, nMaxSegments),
               strReason: null };
    }
    // legacy：固定 start=0 的单窗，行为与既有夹具一致。
    const jsLegacy = planQcWindow(vActiveSegments, jsOptions.durationUs, nMaxWindow, nMaxSegments);
    return {
      windows: jsLegacy.bSafe ? [{
        window_id: `qcw-legacy-${jsLegacy.start_us}-${jsLegacy.end_us}-${jsLegacy.included.length}`,
        start_us: jsLegacy.start_us,
        end_us: jsLegacy.end_us,
        included: jsLegacy.included,
      }] : [],
      uncheckable: jsLegacy.bSafe ? [] : [...vActiveSegments],
      total_segments: vActiveSegments.length,
      strReason: null,
    };
  }, [capability, bProductionQc, bEpisodeScope, bSyncEpisode, vActiveSegments, jsOptions.durationUs,
      nMaxWindow, nMaxSegments]);

  const vWindows = useMemo(() => jsWindowsPlan?.windows ?? [], [jsWindowsPlan]);
  // 整集模式不提供窗口选择：只有一次整集发送。
  const vSelectableWindows = bEpisodeScope ? [] : vWindows;
  const setUncheckable = useMemo(() => new Set(
    (jsWindowsPlan?.uncheckable ?? []).map((event) => event.event_id)),
  [jsWindowsPlan]);
  // 选中的窗口：ID 失效（基线/上限变化）时回落到第一个，由 scopeKey 作废旧轮询。
  const jsSelected = useMemo(
    () => vWindows.find((item) => item.window_id === strSelectedWindowId) ?? vWindows[0] ?? null,
    [vWindows, strSelectedWindowId],
  );
  const strSelectedId = jsSelected?.window_id ?? null;
  const selectWindow = useCallback((strWindowId: string): void => {
    setStrSelectedWindowId(strWindowId);
  }, []);

  const strSegmentSignature = (jsSelected?.included ?? [])
    .map((event) => `${event.event_id}:${event.start_us}:${event.end_us}`).join("|");

  // 审核基线：跨窗口保留已校验行的身份；任一项变化即整体作废。
  // 必须包含实际审核流转状态：流转变成已批准/退回返工后，即使 submission/round/
  // digest/generation 都没变，保留的旧结论也不能继续显示为当前结论。
  const strBaselineKey = [
    api.scopeId, jsOptions.packageId, jsOptions.version, jsOptions.episode,
    strFlowPackage, nEpisode, strSubmissionId, String(nRound), strAnnotationDigest,
    strQcRef, strGeneration, String(nSourceVersion), String(flow?.state ?? ""),
    String(capability?.config_revision ?? ""), String(capability?.base_url ?? ""),
    String(capability?.model ?? ""), String(capability?.qc_activation_policy_digest ?? ""),
    String(capability?.qc_activation_generation ?? ""),
    String(capability?.qc_scope ?? ""),
    JSON.stringify(vSyncCameraKeys ?? capability?.qc_camera_key ?? null),
  ].join("|");

  const scopeKey = [
    strBaselineKey,
    String(jsSelected?.start_us ?? ""), String(jsSelected?.end_us ?? ""),
    strSegmentSignature,
    String(capability?.max_window_us ?? ""), String(capability?.max_items ?? ""),
    String(capability?.qc_max_window_us ?? ""), String(capability?.qc_max_items ?? ""),
  ].join("|");

  latestRef.current = {
    api, flow, segments,
    leaseToken: jsOptions.leaseToken, bHasLease: jsOptions.bHasLease,
    bCanRun: jsOptions.bCanRun, scopeKey,
    readiness: latestRef.current.readiness,
  };

  useEffect(() => {
    let bAlive = true;
    const hAbort = new AbortController();
    setBLoadingCapability(true);
    setCapability(null);
    setManifestDigest(null);
    setStrLoadError(null);
    const client = new AiTaskApi(api);
    const nTimeout = isPositiveInt(jsOptions.readinessTimeoutMs)
      ? jsOptions.readinessTimeoutMs : kDefaultReadinessTimeoutMs;
    void (async () => {
      try {
        const jsCapability = await withTimeout(
          client.capability(hAbort.signal), nTimeout,
          "读取 AI 能力超时，已停止创建 QC 任务。", () => hAbort.abort());
        if (!bAlive) return;
        setCapability(jsCapability);
        if (!jsCapability.enabled || !jsCapability.qc_enabled) return;
        if (!isPositiveInt(nSourceVersion)) return;
        const jsVersion = await withTimeout(
          api.getVersion(strFlowPackage, nSourceVersion, hAbort.signal), nTimeout,
          "读取 QC 源版本清单摘要超时，已停止创建任务。", () => hAbort.abort());
        if (!bAlive) return;
        setManifestDigest(jsVersion.manifest_digest ?? null);
      } catch (err) {
        if (!bAlive) return;
        setStrLoadError(safeError(err));
      } finally {
        if (bAlive) setBLoadingCapability(false);
      }
    })();
    return () => {
      bAlive = false;
      hAbort.abort();
    };
  }, [strFlowPackage, nSourceVersion, jsOptions.readinessTimeoutMs]);

  // 生产 QC：按固定已发布版本读取不可变事件（getAnnotationEpisode 无 AbortSignal，
  // 用 bAlive + withTimeout 作废；scope 变化即丢弃旧结果，绝不回退到工作台草稿）。
  useEffect(() => {
    if (!bProductionQc) {
      setVPinnedSegments(null);
      setStrPinnedError(null);
      setNPinnedUnusable(0);
      setBLoadingPinned(false);
      return;
    }
    if (!isPositiveInt(nSourceVersion) || strFlowPackage === "" ||
        !Number.isSafeInteger(nEpisode) || nEpisode < 0) {
      return;
    }
    let bAlive = true;
    setBLoadingPinned(true);
    setVPinnedSegments(null);
    setStrPinnedError(null);
    setNPinnedUnusable(0);
    const nTimeout = isPositiveInt(jsOptions.readinessTimeoutMs)
      ? jsOptions.readinessTimeoutMs : kDefaultReadinessTimeoutMs;
    void (async () => {
      try {
        const jsView = await withTimeout(
          api.getAnnotationEpisode(strFlowPackage, nSourceVersion, nEpisode), nTimeout,
          "读取固定标注版本超时，已停止创建 QC 任务。");
        if (!bAlive) return;
        const vEvents = (jsView as PinnedEpisodeView | null)?.events;
        if (!Array.isArray(vEvents)) {
          setStrPinnedError("固定标注版本响应缺少 events。");
          return;
        }
        const jsNormalized = normalizePinnedEvents(vEvents);
        setVPinnedSegments(jsNormalized.vSegments);
        setNPinnedUnusable(jsNormalized.nUnusable);
      } catch (err) {
        if (!bAlive) return;
        setStrPinnedError(safeError(err));
      } finally {
        if (bAlive) setBLoadingPinned(false);
      }
    })();
    return () => { bAlive = false; };
  }, [bProductionQc, strFlowPackage, nSourceVersion, nEpisode, api,
      jsOptions.readinessTimeoutMs]);

  // flow/route/qc_ref/window 任一变化：作废旧轮询。
  useEffect(() => {
    runGenRef.current += 1;
    setRun({ kind: "idle" });
  }, [scopeKey, jsOptions.leaseToken]);

  useEffect(() => () => { runGenRef.current += 1; }, []);

  const consentScopeId = useMemo(() => makeEventId(), [
    scopeKey, capability?.config_revision, capability?.base_url, capability?.model,
    capability?.max_window_us, capability?.max_items,
    capability?.qc_activation_policy_digest, capability?.qc_activation_generation,
    capability?.qc_max_window_us, capability?.qc_max_items,
    strSelectedId, jsSelected?.start_us, jsSelected?.end_us,
  ]);

  const bFeatureAvailable = Boolean(capability?.enabled && capability.qc_enabled);
  const jsBlocker = useMemo(() => readCapabilityBlocker(capability), [capability]);
  const readiness = useMemo<AiQcRunReadiness>(() => {
    // 统一构造 not_ready：原因给结论，code/hint 给“服务端为什么 + 下一步”。
    const notReady = (strReason: string, strHint?: string | null): AiQcRunReadiness => ({
      kind: "not_ready",
      reason: strReason,
      code: jsBlocker.code,
      hint: strHint ?? jsBlocker.hint,
    });
    if (bLoadingCapability && capability === null) return { kind: "checking" };
    if (strLoadError !== null) {
      // 原因原样给服务端错误（面板另有 alert），下一步单独一行，避免重复铺开。
      return notReady(strLoadError, "请刷新本页重试；持续失败时联系平台管理员。");
    }
    if (capability === null) {
      return notReady("尚未读取 AI 能力。", "请刷新本页重试。");
    }
    if ((capability as unknown as AiCapabilityExtras).execution_supported === false) {
      return notReady("服务端报告当前环境未开放 AI 任务执行，不会产生结果。",
        jsBlocker.hint ?? kNoQcPathStep);
    }
    if (!capability.enabled) {
      return notReady("AI 能力未对当前项目启用（服务端 capability）。",
        jsBlocker.hint ?? kNoQcPathStep);
    }
    if (!capability.qc_enabled) {
      return notReady(
        "AI 能力已启用，但服务端没有对本项目开放分段质检（qc_enabled=false）。" +
        "AI 标注可用并不代表 AI 分段质检可用。",
        jsBlocker.hint ?? kNoQcPathStep,
      );
    }
    // 标志位都为真但服务端仍给出阻塞原因：以阻塞为准，不出现启动入口，
    // 避免“按钮可点、authorizeRun 却拒绝”的不一致。
    if (jsBlocker.code !== null || jsBlocker.hint !== null) {
      return notReady("服务端报告执行阻塞（capability.execution_blocker），不能创建 QC 任务。");
    }
    if (bScopeEpisodeDeclared && !bProductionQc) {
      // 声明整集模式却没有生产激活元数据：拒绝，不静默退回 legacy/窗口模式。
      return notReady(
        `capability 声明 qc_scope=${capability.qc_scope}，但缺少生产激活元数据（qc_activation_*），` +
        "不能按整集模式运行。",
        "整集模式只走生产授权路径；请由平台管理员补齐该项目的 QC 激活后刷新本页。",
      );
    }
    if (capability.qc_scope != null && !bScopeEpisodeDeclared && capability.qc_scope !== "segment") {
      return notReady("无法识别服务端的质检授权范围，不会按单窗模式发送。");
    }
    if (!bSyncEpisode && capability.qc_camera_keys != null) {
      return notReady("服务端返回了同步相机键，却没有有效的三路整集授权，不会按单路发送。");
    }
    if (bSyncEpisode && vSyncCameraKeys === null) {
      return notReady("三路同步整集授权缺少三个不同的相机键，不能启动，也不会改用单路。",
        "请管理员重新核对该项目的三路整集质检授权。");
    }
    if (!isPositiveInt(capability.config_revision)) {
      return notReady("能力响应缺少 config_revision，不能创建 QC 任务。",
        "需由平台管理员确认已保存 AI 模型配置后刷新本页。");
    }
    if (typeof capability.base_url !== "string" || capability.base_url.trim() === "" ||
        typeof capability.model !== "string" || capability.model.trim() === "") {
      return notReady("能力响应缺少当前命名端点/模型。",
        "需由平台管理员保存端点与模型配置后刷新本页。");
    }
    if (!Array.isArray(capability.modalities) || capability.modalities.length === 0) {
      return notReady("能力响应缺少 modalities。",
        "需由平台管理员确认已批准的输入模态后刷新本页。");
    }
    if (!isPositiveInt(capability.max_window_us) && !bProductionQc) {
      return notReady("能力响应缺少权威 max_window_us。",
        "需由平台管理员确认已批准的单窗上限后刷新本页。");
    }
    if (bProductionQc && !isPositiveInt(capability.qc_max_window_us)) {
      return notReady("能力响应缺少权威 qc_max_window_us，不能规划 QC 窗口。",
        "需由平台管理员确认已批准的 QC 单窗上限后刷新本页。");
    }
    if (bProductionQc && !isPositiveInt(capability.qc_max_items)) {
      return notReady("能力响应缺少权威 qc_max_items，不能规划 QC 窗口。",
        "需由平台管理员确认已批准的 QC 单窗条数上限后刷新本页。");
    }
    if (flow === null) {
      return notReady("当前没有可固定的规则 QC 流转。",
        "AI 分段质检只对已进入质检流转的集开放；请先完成规则质检再回到本页。");
    }
    if (flow.state !== "AWAITING_REVIEW" && flow.state !== "NEEDS_CONFIRMATION") {
      return notReady("当前流转不在可审核状态。",
        "请等本集回到待审核/待确认后再启动 AI 分段质检。");
    }
    if (strFlowPackage !== jsOptions.packageId || nEpisode !== jsOptions.episode) {
      return notReady("当前流转与打开的包/集不一致。", "请重新打开本集的审核工作台。");
    }
    if (strSubmissionId === "" || !isPositiveInt(nRound) || !isSha256(strAnnotationDigest)) {
      return notReady("当前流转缺少 submission/round/annotation_digest。",
        "请刷新质检流转后重试；AI 分段质检只固定已提交的标注基线。");
    }
    if (!isSha256(strQcReportSha)) {
      return notReady("当前流转缺少 qc_ref.report_sha256。",
        "请先让本集产生规则质检报告后再启动 AI 分段质检。");
    }
    if (!isPositiveInt(nSourceVersion)) {
      return notReady("当前流转缺少可固定的标注版本。",
        "请刷新质检流转后重试。");
    }
    if (manifestDigest === null || !isSha256(manifestDigest)) {
      return notReady("无法读取当前标注版本清单摘要。",
        "请刷新本页重试；摘要不可信时不会创建任务。");
    }
    if (bProductionQc) {
      // 生产 QC 只认固定已发布版本的事件；读取失败/未就绪一律不 ready，
      // 绝不回退到工作台草稿事件（草稿可能被领取动作覆盖）。
      if (bLoadingPinned && vPinnedSegments === null) return { kind: "checking" };
      if (strPinnedError !== null) {
        return notReady(`读取固定标注版本失败：${strPinnedError}`,
          "固定版本读取失败时不会回退到工作台草稿；请刷新本页重试。");
      }
      if (vPinnedSegments === null) {
        return notReady("尚未读取固定标注版本的事件。", "请刷新本页重试。");
      }
      if (nPinnedUnusable > 0) {
        return notReady(
          `固定标注版本里有 ${nPinnedUnusable} 个段落缺少稳定 event_id，无法对齐，未创建任务。`,
          "AI 分段质检只按稳定 event_id 对齐；请先修正该已发布版本的标注。",
        );
      }
    }
    if (jsOptions.leaseToken === null || !jsOptions.bHasLease || !jsOptions.bCanRun) {
      return notReady("AI QC 需要当前审核租约与权限。",
        "请先取得本集的审核权后再启动。");
    }
    if (bEpisodeScope && jsWindowsPlan !== null && jsWindowsPlan.strReason !== null) {
      // 整集模式：任何段落检查不了或超出授权上限都整体拒绝，不做静默的部分发送。
      return notReady(jsWindowsPlan.strReason,
        "整集模式不会退回到部分窗口；请等授权范围覆盖整集后再运行。");
    }
    if (jsSelected === null || jsSelected.included.length === 0) {
      // 只陈述事实：受支持窗口内没有完整段落，未发送任务。不建议为此改动标注。
      return notReady(
        "受支持的窗口内没有完整包含的标注段落，未发送任何 AI 分段质检任务。",
        "窗口不会裁剪任何段落；本集没有完整落在窗口内的段落时不会创建任务。",
      );
    }
    const vModalities = (capability.modalities as AiTaskModality[]).filter(
      (item): item is AiTaskModality => typeof item === "string" &&
        (item === "action" || item === "image" || item === "state" || item === "text"));
    if (vModalities.length !== capability.modalities.length) {
      return notReady("能力响应含未知输入模态。",
        "需由平台管理员确认已批准的输入模态后刷新本页。");
    }
    if (bSyncEpisode && (vModalities.length !== 1 || vModalities[0] !== "image")) {
      return notReady("三路同步质检只允许图像与已冻结的标注，当前输入模态与授权不符。");
    }
    const jsModalityText: Record<AiTaskModality, string> = {
      action: "动作", image: "图像", state: "状态", text: "文本",
    };
    return {
      kind: "ready",
      profile: {
        consent_scope_id: consentScopeId,
        frozen_revision:
          `sub${strSubmissionId.slice(0, 8)}/r${nRound}/qc${strQcReportSha.slice(0, 8)}` +
          `/g${strGeneration}/win${jsSelected.start_us}-${jsSelected.end_us}` +
          `/seg${jsSelected.included.length}${bSyncEpisode ? "/sync" : ""}` +
          (bProductionQc ? `/act${capability.qc_activation_generation}` : ""),
        host: capability.base_url,
        model: capability.model,
        modalities: vModalities.map((item) => jsModalityText[item]),
        range: { start_us: jsSelected.start_us, end_us: jsSelected.end_us },
        submission_id: strSubmissionId,
        round: nRound,
        annotation_digest: strAnnotationDigest,
        qc_ref_sha256: strQcReportSha,
        not_checked_count: vActiveSegments.length - jsSelected.included.length,
        total_segments: vActiveSegments.length,
        window_id: jsSelected.window_id,
        window_segment_count: jsSelected.included.length,
        ...(bEpisodeScope ? { episode_scope: true } : {}),
        ...(vSyncCameraKeys !== null ? {
          camera_keys: vSyncCameraKeys,
          segment_labels: jsSelected.included.map((event) =>
            `${event.label_name || event.label_id}（${formatUs(event.start_us)}–${formatUs(event.end_us)}）`),
        } : {}),
        ...(bProductionQc ? {
          activation_policy_digest: capability.qc_activation_policy_digest as string,
          activation_generation: capability.qc_activation_generation as string,
        } : {}),
        ...(!bSyncEpisode && isNonEmptyString(capability.qc_camera_key)
          ? { camera_key: capability.qc_camera_key } : {}),
      },
    };
  }, [
    bLoadingCapability, capability, strLoadError, flow, jsOptions.packageId,
    jsOptions.episode, jsOptions.leaseToken, jsOptions.bHasLease, jsOptions.bCanRun,
    strFlowPackage, nEpisode, strSubmissionId, nRound, strAnnotationDigest,
    strQcReportSha, nSourceVersion, manifestDigest, jsSelected, vActiveSegments.length,
    bEpisodeScope, bScopeEpisodeDeclared, bSyncEpisode, vSyncCameraKeys, jsWindowsPlan,
    bProductionQc, bLoadingPinned, vPinnedSegments, strPinnedError, nPinnedUnusable,
    consentScopeId, strGeneration, jsBlocker, bProductionQc,
  ]);
  latestRef.current = { ...latestRef.current, readiness };

  const scopeNote = readiness.kind === "ready"
    ? (bSyncEpisode ? "三路同步抽帧 · 整集 " : "本次发送 ") +
      `${formatUs(readiness.profile.range.start_us)}–` +
      `${formatUs(readiness.profile.range.end_us)}；完整包含 ` +
      `${jsSelected?.included.length ?? 0} 段；` +
      `未检查 ${vActiveSegments.length - (jsSelected?.included.length ?? 0)} 段。`
    : null;

  // 基线变化：整体作废已校验行（不把旧基线的结论挂到新基线上）。
  const jsRowsCurrent = jsRows.strBaseline === strBaselineKey ? jsRows : kEmptyRows;
  useEffect(() => {
    setJsRows((jsPrev) => (jsPrev.strBaseline === strBaselineKey ? jsPrev : {
      strBaseline: strBaselineKey, map: new Map(), bAnyRun: false, staleNotice: null,
    }));
  }, [strBaselineKey]);

  const rows = useMemo<AiSegmentQcPanelRow[]>(() => {
    if (!jsRowsCurrent.bAnyRun) return [];
    // 运行过至少一个窗口后：每个已提交段落都要有一行；未运行/无法覆盖一律 NOT_CHECKED。
    return vActiveSegments.map((event) => {
      const jsRow = jsRowsCurrent.map.get(event.event_id);
      if (jsRow !== undefined) return jsRow;
      return notCheckedRow(event, setUncheckable.has(event.event_id)
        ? "该段落无法在受支持窗口内无裁剪覆盖，未运行，不能视为通过。"
        : "尚未在该窗口运行 AI 检查（未发送任务），不能视为通过。");
    });
  }, [jsRowsCurrent, vActiveSegments, setUncheckable]);

  const coverageNote = useMemo(() => {
    if (!jsRowsCurrent.bAnyRun) return null;
    let nChecked = 0;
    for (const jsRow of jsRowsCurrent.map.values()) {
      if ((kSegmentQcResultCodes as readonly string[]).includes(jsRow.conclusion)) nChecked += 1;
    }
    const strCount = `已运行并返回结论 ${nChecked} / 共 ${vActiveSegments.length} 段；`;
    if (bEpisodeScope && nChecked > 0 && nChecked === vActiveSegments.length) {
      return `${strCount}所有冻结标注均有 AI 结论，不等于人工审核通过。`;
    }
    return strCount +
      "其余显示未检查，不代表整集已全部检查。";
  }, [jsRowsCurrent, bEpisodeScope, vActiveSegments.length]);

  // 新一次尝试失败时，保留的同基线旧结论必须标成“上一轮”，不能当成新产生的结论。
  const previousNotice = useMemo(() => {
    if (run.kind !== "failed" || !jsRowsCurrent.bAnyRun) return null;
    return "本次运行未产生结论；下面显示的是此前已校验的结果（上一轮），不是本次新产生的结论。";
  }, [run.kind, jsRowsCurrent.bAnyRun]);

  const authorizeRun = useCallback(async (jsIntent: Readonly<AiQcRunProfile>): Promise<void> => {
    const jsNow = latestRef.current;
    // 一律读最新就绪状态：早前捕获的回调不能对着已变化的 readiness/consent scope 发请求。
    const jsReadiness = jsNow.readiness;
    if (jsReadiness.kind !== "ready" ||
        !sameAiQcRunScope(jsReadiness.profile, jsIntent) ||
        jsReadiness.profile.consent_scope_id !== jsIntent.consent_scope_id ||
        jsNow.scopeKey === "" || !jsNow.bCanRun || !jsNow.bHasLease ||
        jsNow.leaseToken === null) {
      return;
    }
    const jsCapability = capability;
    if (!jsCapability || !isPositiveInt(jsCapability.config_revision) ||
        !Array.isArray(jsCapability.modalities) || manifestDigest === null ||
        jsSelected === null || jsSelected.included.length === 0) {
      setRun({ kind: "failed", message: "QC 运行条件不完整，未创建任务。" });
      return;
    }
    // 纵深防御：服务端报告执行阻塞/未开放执行时绝不创建任务（不绕过 capability）。
    const jsExtras = jsCapability as unknown as AiCapabilityExtras;
    const jsRunBlocker = readCapabilityBlocker(jsCapability);
    if (jsRunBlocker.code !== null || jsRunBlocker.hint !== null ||
        jsExtras.execution_supported === false ||
        !jsCapability.enabled || !jsCapability.qc_enabled) {
      setRun({
        kind: "failed",
        message: jsRunBlocker.code !== null
          ? `服务端报告执行阻塞（${jsRunBlocker.code}），未创建 QC 任务。`
          : "服务端未开放 AI 分段质检执行，未创建 QC 任务。",
      });
      return;
    }
    const strWindowId = jsSelected.window_id;
    // 同一窗口+scope 只创建一次：不自动重试 create。
    const jsGuard = createGuardRef.current;
    if (jsGuard !== null && jsGuard.gen === runGenRef.current &&
        jsGuard.scopeKey === jsNow.scopeKey && jsGuard.windowId === strWindowId) {
      return;
    }
    const jsCaptured = {
      api: jsNow.api,
      intent: jsIntent,
      scopeKey: jsNow.scopeKey,
      leaseToken: jsNow.leaseToken,
      flowPackage: jsNow.flow?.package_id ?? "",
      episode: jsNow.flow?.episode_index ?? jsOptions.episode,
      sourceVersion: nSourceVersion,
      window: jsSelected,
      segments: jsSelected.included,
      taskId: "",
      windowId: "",
    };
    const nGen = ++runGenRef.current;
    createGuardRef.current = { gen: nGen, scopeKey: jsNow.scopeKey, windowId: strWindowId };
    setRun({ kind: "running", message: "正在创建 AI QC 任务…" });
    const jsCreateBody: AiTaskCreateInput = {
      package_id: jsCaptured.flowPackage,
      source_version: jsCaptured.sourceVersion,
      source_manifest_digest: manifestDigest,
      episode_index: jsCaptured.episode,
      task_kind: "QC_ADVISORY",
      start_us: jsCaptured.window.start_us,
      end_us: jsCaptured.window.end_us,
      modalities: jsCapability.modalities,
      config_revision: jsCapability.config_revision,
      outbound_consent: true,
      ...(bSyncEpisode ? { qc_scope: "episode_sync" as const } : {}),
      // 生产 QC：原样带激活元数据、固定审核基线与当前租约（legacy 夹具不带）。
      ...(bProductionQc ? {
        activation_policy_digest: jsCapability.qc_activation_policy_digest as string,
        activation_generation: jsCapability.qc_activation_generation as string,
        qc_target: {
          submission_id: strSubmissionId,
          round: nRound,
          annotation_digest: strAnnotationDigest,
          qc_ref_sha256: strQcReportSha,
        },
        lease_token: jsCaptured.leaseToken,
      } : {}),
    };
    try {
      const jsCreated = await new AiTaskApi(jsNow.api).create(jsCreateBody, makeEventId());
      if (nGen !== runGenRef.current) return;
      if (typeof jsCreated.task_id !== "string" || typeof jsCreated.window_id !== "string") {
        setRun({ kind: "failed", message: "QC 任务创建响应缺少 task_id/window_id。" });
        return;
      }
      jsCaptured.taskId = jsCreated.task_id;
      jsCaptured.windowId = jsCreated.window_id;
      const fnStillCurrent = (): boolean => {
        const jsLatest = latestRef.current;
        return nGen === runGenRef.current &&
          jsLatest.scopeKey === jsCaptured.scopeKey &&
          jsLatest.leaseToken === jsCaptured.leaseToken &&
          jsLatest.bHasLease && jsLatest.bCanRun &&
          jsLatest.readiness.kind === "ready" &&
          sameAiQcRunScope(jsLatest.readiness.profile, jsCaptured.intent);
      };
      if (!fnStillCurrent()) {
        setRun({ kind: "failed", message: "创建 QC 任务期间流转/路由/租约已变化；结果会被丢弃。" });
        return;
      }
      setRun({ kind: "running", message: "AI QC 任务已创建，等待结果…" });
      const nPollStartedAt = Date.now();
      const nPollTimeoutMs = isPositiveInt(jsOptions.pollTimeoutMs)
        ? jsOptions.pollTimeoutMs : kDefaultPollTimeoutMs;
      for (;;) {
        if (!fnStillCurrent()) {
          if (nGen === runGenRef.current) {
            setRun({ kind: "failed", message: "QC 流转/路由/租约/确认 scope 已变化；迟到结果已丢弃。" });
          }
          return;
        }
        let jsResult: AiQcTaskResultResponse;
        try {
          jsResult = await new AiTaskApi(jsCaptured.api)
            .result<AiQcTaskResultResponse>(jsCaptured.taskId);
        } catch (err) {
          if (nGen !== runGenRef.current) return;
          setRun({ kind: "failed", message: `读取 AI QC 结果失败：${safeError(err)}` });
          return;
        }
        if (!fnStillCurrent()) {
          if (nGen === runGenRef.current) {
            setRun({ kind: "failed", message: "QC 流转/路由/租约/确认 scope 已变化；迟到结果已丢弃。" });
          }
          return;
        }
        if (jsResult.task_id !== jsCaptured.taskId ||
            jsResult.window_id !== jsCaptured.windowId) {
          setRun({ kind: "failed", message: "AI QC 结果 task/window identity 不一致，已丢弃。" });
          return;
        }
        if (jsResult.stale) {
          const vRows = projectQcResult(jsResult, jsCaptured.segments);
          setJsRows((jsPrev) => {
            const jsBase = jsPrev.strBaseline === strBaselineKey
              ? jsPrev : { ...kEmptyRows, strBaseline: strBaselineKey };
            const map = new Map(jsBase.map);
            for (const jsRow of vRows) map.set(jsRow.event_id, jsRow);
            return {
              strBaseline: strBaselineKey, map, bAnyRun: true,
              staleNotice: jsResult.stale_reason ?? "AI QC 结果已过期，不能作为当前结论。",
            };
          });
          setRun({
            kind: "result",
            staleNotice: jsResult.stale_reason ?? "AI QC 结果已过期，不能作为当前结论。",
            taskId: jsCaptured.taskId, windowId: jsCaptured.windowId,
          });
          return;
        }
        if (jsResult.applicable && jsResult.result !== null) {
          try {
            const vRows = projectQcResult(jsResult, jsCaptured.segments);
            // 同一基线下合并：其它窗口已校验的当前行保持不变。
            setJsRows((jsPrev) => {
              const jsBase = jsPrev.strBaseline === strBaselineKey
                ? jsPrev : { ...kEmptyRows, strBaseline: strBaselineKey };
              const map = new Map(jsBase.map);
              for (const jsRow of vRows) map.set(jsRow.event_id, jsRow);
              return { strBaseline: strBaselineKey, map, bAnyRun: true, staleNotice: null };
            });
            setRun({
              kind: "result", staleNotice: null,
              taskId: jsCaptured.taskId, windowId: jsCaptured.windowId,
            });
            return;
          } catch (err) {
            setRun({ kind: "failed", message: `AI QC 结果校验失败：${safeError(err)}` });
            return;
          }
        }
        const strState = jsResult.task_state;
        // EXPIRED 也是终态：立即停止轮询，不等到 UI 时限。
        if (strState === "SUCCEEDED" || strState === "PARTIAL" || strState === "FAILED" ||
            strState === "CANCELED" || strState === "INVALID" || strState === "MISSING" ||
            strState === "EXPIRED") {
          setRun({ kind: "failed", message: `AI QC 任务未产生可用结果（${strState}）。` });
          return;
        }
        // 先给可见状态再判时限：任何时刻都不是静默等待。
        const nElapsedMs = Date.now() - nPollStartedAt;
        setRun({
          kind: "running",
          message: `AI QC 任务已创建，等待结果…（${strState}，已等待 ` +
            `${Math.round(nElapsedMs / 1000)} 秒）`,
        });
        // 有界轮询：超过总时限即停止并如实说明，绝不无限等待，也不重试创建。
        if (nElapsedMs >= nPollTimeoutMs) {
          setRun({
            kind: "failed",
            message: `AI QC 任务在 ${Math.round(nPollTimeoutMs / 60_000)} 分钟内仍未返回结果，` +
              "已停止轮询；未产生任何结论，也不会自动重新创建任务。",
          });
          return;
        }
        await (jsOptions.fnSleep ?? ((ms: number) => new Promise<void>((resolve) =>
          setTimeout(resolve, ms))))(jsOptions.pollIntervalMs ?? kDefaultPollMs);
      }
    } catch (err) {
      if (nGen !== runGenRef.current) return;
      setRun({ kind: "failed", message: `创建 AI QC 任务失败：${safeError(err)}` });
    }
  }, [
    readiness, capability, manifestDigest, jsSelected, nSourceVersion,
    jsOptions.episode, jsOptions.pollIntervalMs, jsOptions.pollTimeoutMs, jsOptions.fnSleep,
    bProductionQc, bSyncEpisode, strSubmissionId, nRound, strAnnotationDigest, strQcReportSha,
    strBaselineKey,
  ]);

  return {
    bFeatureAvailable,
    readiness,
    rows,
    loading: bLoadingCapability || bLoadingPinned || run.kind === "running",
    error: strLoadError ?? (run.kind === "failed" ? run.message : null),
    staleNotice: jsRowsCurrent.bAnyRun ? jsRowsCurrent.staleNotice : null,
    scopeNote,
    authorizeRun,
    windows: useMemo(() => vSelectableWindows.map(toWindowOption), [vSelectableWindows]),
    selectedWindowId: strSelectedId,
    selectWindow,
    coverageNote,
    statusNote: run.kind === "running" ? (run.message ?? "正在运行 AI 分段质检…") : null,
    previousNotice,
  };
}
