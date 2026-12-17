/**
 * AI 标注任务的生产运行 hook（feature-gated）。
 *
 * - 只使用真实 `/v1/ai/capability`、`POST /v1/ai-tasks`、`GET /v1/ai-tasks/{id}/result`；
 *   不在 capability 缺失/关闭时伪造 ready。
 * - 用户完成一次显式确认后（面板门控）才创建任务；`outbound_consent:true` 只在此时发送。
 * - 结果到达后把稳定候选投影成可编辑草稿；由调用方注入的 `fnApplyOverlay` 合入当前本地
 *   草稿。若现有草稿保存器不能持久化 `ai_sources/event_id`，调用方应把该草稿当作本地
 *   overlay，不写入原生自动保存、不进入正式提交；本 hook 不自行持久化。
 * - 任务/窗口/集/租约/本地编辑代际/提交基准/导航变化后，迟到的结果不插入。
 * - 删除/撤销由外层工作台经现有编辑路径完成；`noteOverlayRemoved` 只记录同任务
 *   dismissal，使重复轮询/重放不复活已删除盒子。
 */

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import type { AnnotationEvent, AnnotationLabel, ApiClient } from "../api/client";
import { describeApiError } from "../api/client";
import {
  sameAiConsentScope,
} from "./aiRunConsent";
import type {
  AiAnnotationLifecycle,
  AiAnnotationProfile,
  AiAnnotationReadiness,
} from "./AiAnnotationPanel";
import {
  toAiDraftItems,
  type AiDraftDismissal,
  type AiDraftItem,
  type AiDraftProvenance,
} from "./draftTimeline";
import {
  AiTaskApi,
  projectAnnotationResult,
  type AiCapability,
  type AiTaskModality,
  type AiTaskResultResponse,
  type DeriveAiEventId,
} from "./taskApi";
import { makeEventId } from "../annotation/model";

export interface AiAnnotationRunContext {
  projectId: string;
  packageId: string;
  version: number;
  sourceVersion: number;
  episode: number;
  durationUs: number;
  labels: readonly AnnotationLabel[];
  events: readonly AnnotationEvent[];
  leaseToken: string | null;
  bHasLease: boolean;
  bEditable: boolean;
  localEditGeneration: number;
  basePublishedVersion: number;
}

/** 生产导入：只传稳定 suggestion_id，不传浏览器拼出的事件/来源。 */
export interface AiServerImportRequest {
  taskId: string;
  windowId: string;
  suggestionIds: readonly string[];
}

/** 服务端导入后返回的权威草稿来源（展示用；不写回正式事件）。 */
export interface AiServerImportSource {
  event_id: string;
  task_id: string;
  window_id: string;
  suggestion_id: string;
  result_digest: string;
}

export type AiServerImportOutcome =
  | {
      ok: true;
      draftRevision: number;
      importedIds: readonly string[];
      events: readonly AnnotationEvent[];
      sources: readonly AiServerImportSource[];
    }
  | { ok: false; reason: string };

export interface AiAnnotationRunOptions {
  api: ApiClient;
  context: AiAnnotationRunContext;
  /** 只合入 AI 盒子；返回 false 表示当前草稿已变化/有同 ID，调用方未插入。 */
  fnApplyOverlay: (events: readonly AnnotationEvent[]) => boolean;
  fnNotify: (message: string) => void;
  /**
   * 服务端权威导入（仅当 capability.draft_import_enabled=true 时使用）。
   * 工作台必须自行校验租约/修订号/无未保存草稿，冻结编辑后调用 ai-import，
   * 成功时用服务端完整草稿覆盖本地并返回 outcome；失败不得改写人工草稿。
   */
  fnServerImport?: (jsRequest: AiServerImportRequest) => Promise<AiServerImportOutcome>;
  pollIntervalMs?: number;
  /** capability/源版本读取的有限等待；超时即 fail closed，不进入 POST。 */
  readinessTimeoutMs?: number;
  fnSleep?: (ms: number) => Promise<void>;
  fnDeriveEventId?: DeriveAiEventId;
}

export interface AiAnnotationRunResult {
  bFeatureAvailable: boolean;
  readiness: AiAnnotationReadiness;
  lifecycle: AiAnnotationLifecycle;
  authorizeRun: (intent: Readonly<AiAnnotationProfile>) => Promise<void>;
  noteOverlayRemoved: (eventId: string) => void;
  reset: () => void;
  hasOverlay: boolean;
}

type AiRunState =
  | { kind: "idle" }
  | { kind: "running"; message?: string }
  | { kind: "failed"; message: string }
  | { kind: "stale"; reason: string }
  | {
      kind: "result";
      taskId: string;
      windowId: string;
      provenance: AiDraftProvenance[];
      dismissed: AiDraftDismissal[];
      ignoredCount: number;
      resultDigest: string | null;
      /** true 表示结果已由服务端原子写入草稿，不再是本地无来源 overlay。 */
      bServerBacked: boolean;
      /** 服务端导入的展示项；本地 overlay 路径为 undefined。 */
      items?: readonly AiDraftItem[];
    };

interface CapturedRun {
  api: ApiClient;
  intent: Readonly<AiAnnotationProfile>;
  projectId: string;
  packageId: string;
  version: number;
  sourceVersion: number;
  episode: number;
  durationUs: number;
  leaseToken: string;
  localEditGeneration: number;
  basePublishedVersion: number;
  sourceManifestDigest: string;
  configRevision: number;
  modalities: AiTaskModality[];
  taskId: string;
  windowId: string;
}

const kModalityText: Record<string, string> = {
  action: "动作", image: "图像", state: "状态", text: "文本",
};
const kDefaultPollMs = 2000;
const kDefaultReadinessTimeoutMs = 15_000;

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

function safeErrorMessage(err: unknown): string {
  return describeApiError(err);
}

function isSafePositiveInt(value: unknown): value is number {
  return typeof value === "number" && Number.isSafeInteger(value) && value > 0;
}

function contextMatches(current: AiAnnotationRunContext, captured: CapturedRun): boolean {
  return current.projectId === captured.projectId &&
    current.packageId === captured.packageId &&
    current.version === captured.version &&
    current.sourceVersion === captured.sourceVersion &&
    current.episode === captured.episode &&
    current.leaseToken === captured.leaseToken &&
    current.localEditGeneration === captured.localEditGeneration &&
    current.basePublishedVersion === captured.basePublishedVersion &&
    current.bHasLease && current.bEditable;
}

/**
 * 从真实 GET 结果中挑选可导入的稳定 suggestion_id。
 *
 * 只取服务端结果里已给出完整时间、未被窗口裁剪的候选；重复 ID 只导入一次。
 * 不构造事件/来源，服务端按 task_id+suggestion_id 重新解析权威候选。
 */
function planServerImport(jsResult: AiTaskResultResponse): {
  suggestionIds: string[];
  ignoredCount: number;
} {
  const vItems = Array.isArray(jsResult.items) ? jsResult.items : [];
  const setSeen = new Set<string>();
  const vIds: string[] = [];
  let nIgnored = 0;
  for (const item of vItems) {
    const strSuggestion = item.source?.suggestion_id ?? item.suggestion_id;
    if (!/^[0-9a-f]{32}$/.test(strSuggestion) ||
        item.start_us === null || item.end_us === null ||
        item.edge_truncated === true || setSeen.has(strSuggestion)) {
      nIgnored += 1;
      continue;
    }
    setSeen.add(strSuggestion);
    vIds.push(strSuggestion);
  }
  return { suggestionIds: vIds, ignoredCount: nIgnored };
}

/** 用服务端返回的完整草稿构造展示项；不参与任何写请求。 */
function buildServerImportItems(
  jsOutcome: Extract<AiServerImportOutcome, { ok: true }>,
  vRequestedIds: readonly string[],
): AiDraftItem[] {
  const mapEvents = new Map(jsOutcome.events.map((event) => [event.event_id, event]));
  const setRequested = new Set(vRequestedIds);
  const setImported = new Set(jsOutcome.importedIds);
  const vItems: AiDraftItem[] = [];
  const setSeen = new Set<string>();
  for (const source of jsOutcome.sources) {
    if (!setRequested.has(source.suggestion_id) ||
        !setImported.has(source.suggestion_id) || setSeen.has(source.event_id)) continue;
    const event = mapEvents.get(source.event_id);
    if (event === undefined) continue;
    setSeen.add(source.event_id);
    vItems.push({
      event_id: event.event_id,
      event,
      source: {
        event_id: event.event_id,
        task_id: source.task_id,
        window_id: source.window_id,
        suggestion_id: source.suggestion_id,
        result_ref: source.result_digest,
        import_action: "ACCEPT",
      },
      bEditable: true,
      bRequiresSecondConfirmation: false,
      bFormal: false,
    });
  }
  return vItems;
}

export function useAiAnnotationRun(jsOptions: AiAnnotationRunOptions): AiAnnotationRunResult {
  const { api, context } = jsOptions;
  const [capability, setCapability] = useState<AiCapability | null>(null);
  const [manifestDigest, setManifestDigest] = useState<string | null>(null);
  const [bLoadingCapability, setBLoadingCapability] = useState(true);
  const [strLoadError, setStrLoadError] = useState<string | null>(null);
  const [run, setRun] = useState<AiRunState>({ kind: "idle" });

  const runGenRef = useRef(0);
  const runRef = useRef(run);
  runRef.current = run;
  const dismissedRef = useRef<AiDraftDismissal[]>([]);
  const apiRef = useRef(api);
  apiRef.current = api;
  const contextRef = useRef(context);
  contextRef.current = context;
  const applyOverlayRef = useRef(jsOptions.fnApplyOverlay);
  applyOverlayRef.current = jsOptions.fnApplyOverlay;
  const notifyRef = useRef(jsOptions.fnNotify);
  notifyRef.current = jsOptions.fnNotify;
  const optDeriveRef = useRef(jsOptions.fnDeriveEventId);
  optDeriveRef.current = jsOptions.fnDeriveEventId;
  const optServerImportRef = useRef(jsOptions.fnServerImport);
  optServerImportRef.current = jsOptions.fnServerImport;
  const fnSleepRef = useRef(
    jsOptions.fnSleep ?? ((ms: number) => new Promise<void>((resolve) => setTimeout(resolve, ms))),
  );
  fnSleepRef.current = jsOptions.fnSleep ?? fnSleepRef.current;
  const nPollMs = Number.isSafeInteger(jsOptions.pollIntervalMs) &&
    (jsOptions.pollIntervalMs ?? 0) >= 0 ? jsOptions.pollIntervalMs! : kDefaultPollMs;
  const nReadinessTimeoutMs = Number.isSafeInteger(jsOptions.readinessTimeoutMs) &&
    (jsOptions.readinessTimeoutMs ?? 0) > 0
    ? jsOptions.readinessTimeoutMs! : kDefaultReadinessTimeoutMs;

  // 能力与源版本清单摘要：capability 关闭时不解锁任何运行。
  useEffect(() => {
    let bAlive = true;
    const hAbort = new AbortController();
    setBLoadingCapability(true);
    setCapability(null);
    setManifestDigest(null);
    setStrLoadError(null);
    const client = new AiTaskApi(api);
    void (async () => {
      try {
        const jsCapability = await withTimeout(
          client.capability(hAbort.signal), nReadinessTimeoutMs,
          "读取 AI 能力超时，已停止创建任务。", () => hAbort.abort());
        if (!bAlive) return;
        setCapability(jsCapability);
        if (!jsCapability.enabled || !jsCapability.annotation_enabled) return;
        const jsVersion = await withTimeout(
          api.getVersion(context.packageId, context.sourceVersion, hAbort.signal),
          nReadinessTimeoutMs, "读取源版本清单摘要超时，已停止创建任务。",
          () => hAbort.abort());
        if (!bAlive) return;
        setManifestDigest(jsVersion.manifest_digest ?? null);
      } catch (err) {
        if (!bAlive) return;
        setStrLoadError(safeErrorMessage(err));
      } finally {
        if (bAlive) setBLoadingCapability(false);
      }
    })();
    return () => {
      bAlive = false;
      hAbort.abort();
    };
  }, [context.packageId, context.sourceVersion, nReadinessTimeoutMs]);

  // 集/包/版本/租约变化：丢弃上一任务的轮询与结果；overlay 由外层工作台清理。
  useEffect(() => {
    runGenRef.current += 1;
    dismissedRef.current = [];
    setRun({ kind: "idle" });
  }, [context.packageId, context.version, context.episode, context.leaseToken]);

  useEffect(() => () => {
    runGenRef.current += 1;
  }, []);

  const consentScopeId = useMemo(() => makeEventId(), [
    context.packageId, context.version, context.episode, context.sourceVersion,
    manifestDigest, capability?.config_revision, capability?.base_url, capability?.model,
    capability?.activation_policy_digest, capability?.activation_generation, capability?.camera_key,
    context.leaseToken, context.localEditGeneration, context.basePublishedVersion,
    context.durationUs, capability?.max_window_us,
  ]);

  const bFeatureAvailable = Boolean(capability?.enabled && capability.annotation_enabled);
  const readiness = useMemo<AiAnnotationReadiness>(() => {
    if (bLoadingCapability && capability === null) return { kind: "checking" };
    if (strLoadError !== null) return { kind: "not_ready", reason: strLoadError };
    if (capability === null) return { kind: "not_ready", reason: "尚未读取 AI 能力。" };
    if (!capability.enabled) return { kind: "not_ready", reason: "AI 标注能力未启用（服务端 capability）。" };
    if (!capability.annotation_enabled) return { kind: "not_ready", reason: "AI 标注能力当前未开放。" };
    if (capability.activation_policy_digest !== undefined &&
        (capability.draft_import_enabled !== true ||
         !/^[0-9a-f]{64}$/.test(capability.activation_policy_digest) ||
         !/^[1-9][0-9]*$/.test(capability.activation_generation ?? "") || !capability.camera_key)) {
      return { kind: "not_ready", reason: "当前项目缺少完整的外发授权与草稿来源能力。" };
    }
    if (!isSafePositiveInt(capability.config_revision)) {
      return { kind: "not_ready", reason: "能力响应缺少 config_revision，不能创建任务。" };
    }
    if (typeof capability.base_url !== "string" || capability.base_url.trim() === "" ||
        typeof capability.model !== "string" || capability.model.trim() === "") {
      return { kind: "not_ready", reason: "能力响应缺少当前命名端点/模型，不能发起外发。" };
    }
    if (!Array.isArray(capability.modalities) || capability.modalities.length === 0) {
      return { kind: "not_ready", reason: "能力响应缺少 modalities，不能臆造输入模态。" };
    }
    const arrModalities = capability.modalities as AiTaskModality[];
    const vModalities = arrModalities.filter((item): item is AiTaskModality =>
      typeof item === "string" && item in kModalityText);
    if (vModalities.length !== arrModalities.length) {
      return { kind: "not_ready", reason: "能力响应含未知输入模态，不能发起外发。" };
    }
    if (!isSafePositiveInt(capability.max_window_us)) {
      return { kind: "not_ready", reason: "能力响应缺少权威 max_window_us。" };
    }
    if (manifestDigest === null || !/^[0-9a-f]{64}$/.test(manifestDigest)) {
      return { kind: "not_ready", reason: "无法读取当前源版本的清单摘要。" };
    }
    if (context.leaseToken === null || !context.bHasLease) {
      return { kind: "not_ready", reason: "AI 标注需要当前 episode 的编辑租约。" };
    }
    if (!context.bEditable) return { kind: "not_ready", reason: "当前阶段不可编辑。" };
    if (!Number.isSafeInteger(context.durationUs) || context.durationUs <= 0) {
      return { kind: "not_ready", reason: "当前集时长不可用。" };
    }
    // 整集标注：范围必须是权威 episode 的完整时长。能力窗口只作为授权上限，
    // 不允许静默截短成较小窗口；窗口小于整集时明确拒绝并提示管理员扩大授权。
    if (context.durationUs > capability.max_window_us) {
      return {
        kind: "not_ready",
        reason:
          "本集时长超过当前授权的 AI 窗口，无法按整集运行；" +
          "请管理员扩大对本项目的 AI 授权窗口后再试。",
      };
    }
    const nEnd = context.durationUs;
    if (nEnd <= 0) return { kind: "not_ready", reason: "当前窗口范围为空。" };
    return {
      kind: "ready",
      profile: {
        consent_scope_id: consentScopeId,
        frozen_revision:
          `v${context.sourceVersion}/e${context.episode}/cfg${capability.config_revision}` +
          `/gen${context.localEditGeneration}/base${context.basePublishedVersion}`,
        host: capability.base_url,
        model: capability.model,
        modalities: vModalities.map((item) => item === "image" && capability.camera_key
          ? `${kModalityText[item]}（相机：${capability.camera_key}）` : kModalityText[item]),
        range: { start_us: 0, end_us: nEnd },
      },
    };
  }, [
    bLoadingCapability, capability, strLoadError, manifestDigest, consentScopeId,
    context.leaseToken, context.bHasLease, context.bEditable, context.durationUs,
    context.sourceVersion, context.episode, context.localEditGeneration,
    context.basePublishedVersion,
  ]);

  const latestRef = useRef({ readiness, run, capability, manifestDigest, context, api });
  latestRef.current = { readiness, run, capability, manifestDigest, context, api };

  const fnStillCurrent = useCallback((jsCaptured: CapturedRun): boolean => {
    const jsNow = latestRef.current;
    if (jsNow.readiness.kind !== "ready" ||
        !sameAiConsentScope(jsNow.readiness.profile, jsCaptured.intent)) return false;
    if (!contextMatches(jsNow.context, jsCaptured)) return false;
    return true;
  }, []);

  const authorizeRun = useCallback(async (jsIntent: Readonly<AiAnnotationProfile>): Promise<void> => {
    const jsNow = latestRef.current;
    if (jsNow.run.kind !== "idle" || jsNow.readiness.kind !== "ready" ||
        !sameAiConsentScope(jsNow.readiness.profile, jsIntent) ||
        !jsNow.capability || !jsNow.manifestDigest) {
      notifyRef.current("运行条件已变化；请重新确认当前 scope。");
      return;
    }
    const jsCapability = jsNow.capability;
    if (!isSafePositiveInt(jsCapability.config_revision) ||
        !isSafePositiveInt(jsCapability.max_window_us) ||
        !Array.isArray(jsCapability.modalities) || jsCapability.modalities.length === 0) {
      setRun({ kind: "failed", message: "服务端能力响应缺少创建任务所需字段。" });
      return;
    }
    const jsContext = jsNow.context;
    if (jsContext.leaseToken === null) {
      setRun({ kind: "failed", message: "当前没有编辑租约，不能创建 AI 任务。" });
      return;
    }
    const jsCaptured: CapturedRun = {
      api: jsNow.api,
      intent: jsIntent,
      projectId: jsContext.projectId,
      packageId: jsContext.packageId,
      version: jsContext.version,
      sourceVersion: jsContext.sourceVersion,
      episode: jsContext.episode,
      durationUs: jsContext.durationUs,
      leaseToken: jsContext.leaseToken,
      localEditGeneration: jsContext.localEditGeneration,
      basePublishedVersion: jsContext.basePublishedVersion,
      sourceManifestDigest: jsNow.manifestDigest,
      configRevision: jsCapability.config_revision,
      modalities: [...(jsCapability.modalities as AiTaskModality[])],
      taskId: "",
      windowId: "",
    };
    const nGen = ++runGenRef.current;
    setRun({ kind: "running", message: "正在创建 AI 任务…" });
    try {
      const jsCreated = await new AiTaskApi(jsNow.api).create({
        package_id: jsCaptured.packageId,
        source_version: jsCaptured.sourceVersion,
        source_manifest_digest: jsCaptured.sourceManifestDigest,
        episode_index: jsCaptured.episode,
        task_kind: "ANNOTATION_CANDIDATE",
        start_us: jsIntent.range.start_us,
        end_us: jsIntent.range.end_us,
        modalities: jsCaptured.modalities,
        config_revision: jsCaptured.configRevision,
        outbound_consent: true,
        ...(jsCapability.activation_policy_digest === undefined ? {} : {
          activation_policy_digest: jsCapability.activation_policy_digest,
          activation_generation: jsCapability.activation_generation,
        }),
      }, makeEventId());
      if (nGen !== runGenRef.current) return;
      if (typeof jsCreated.task_id !== "string" || typeof jsCreated.window_id !== "string") {
        setRun({ kind: "failed", message: "AI 任务创建响应缺少 task_id/window_id。" });
        return;
      }
      jsCaptured.taskId = jsCreated.task_id;
      jsCaptured.windowId = jsCreated.window_id;
      if (!fnStillCurrent(jsCaptured)) {
        setRun({ kind: "stale", reason: "任务创建期间运行条件已变化；结果不会插入当前草稿。" });
        return;
      }
      setRun({ kind: "running", message: jsCapability.activation_policy_digest === undefined
        ? "AI 任务已创建，等待结果…"
        : `AI 任务 ${jsCaptured.taskId} 已创建，等待项目 Worker 执行。` });
      // 轮询在同一代次内进行；任何 identity 变化都会让迟到结果被忽略。
      for (;;) {
        if (nGen !== runGenRef.current || !fnStillCurrent(jsCaptured)) {
          if (nGen === runGenRef.current) {
            setRun({ kind: "stale", reason: "任务/窗口/集/租约/草稿/提交基准已变化；迟到的 AI 结果已忽略。" });
          }
          return;
        }
        let jsResult: AiTaskResultResponse;
        try {
          jsResult = await new AiTaskApi(jsCaptured.api).result(jsCaptured.taskId);
        } catch (err) {
          if (nGen !== runGenRef.current) return;
          setRun({ kind: "failed", message: `读取 AI 结果失败：${safeErrorMessage(err)}` });
          return;
        }
        if (nGen !== runGenRef.current || !fnStillCurrent(jsCaptured)) {
          if (nGen === runGenRef.current) {
            setRun({ kind: "stale", reason: "任务/窗口/集/租约/草稿/提交基准已变化；迟到的 AI 结果已忽略。" });
          }
          return;
        }
        if (jsResult.task_id !== jsCaptured.taskId || jsResult.window_id !== jsCaptured.windowId) {
          setRun({ kind: "stale", reason: "AI 结果 identity 与当前任务/窗口不一致，已忽略。" });
          return;
        }
        if (jsResult.stale) {
          setRun({ kind: "stale", reason: jsResult.stale_reason ?? "AI 结果已过期。" });
          return;
        }
        if (jsResult.applicable && jsResult.result !== null) {
          // 生产路径：只有后端显式 draft_import_enabled 才按稳定 suggestion_id 原子导入。
          // 工作台负责租约/精确修订号/无未保存草稿校验与编辑冻结；这里不发送事件/来源。
          if (latestRef.current.capability?.draft_import_enabled === true) {
            // 先校验真实结果的项目/任务类型/episode 与当前编辑对象一致，再交给服务端导入。
            if (jsResult.project_id !== jsCaptured.projectId ||
                jsResult.result.task_kind !== "ANNOTATION_CANDIDATE" ||
                String(jsResult.result.episode_id ?? "") !== String(jsCaptured.episode)) {
              setRun({
                kind: "stale",
                reason: "AI 结果的项目/任务类型/episode 与当前编辑对象不一致，已忽略。",
              });
              return;
            }
            const jsPlan = planServerImport(jsResult);
            if (jsPlan.suggestionIds.length === 0) {
              setRun({
                kind: "result",
                taskId: jsCaptured.taskId,
                windowId: jsCaptured.windowId,
                provenance: [],
                dismissed: dismissedRef.current,
                ignoredCount: jsPlan.ignoredCount,
                resultDigest: jsResult.result_digest ?? null,
                bServerBacked: true,
                items: [],
              });
              return;
            }
            if (jsPlan.suggestionIds.length > 100) {
              setRun({ kind: "failed", message: "AI 结果超过单次导入上限（100 条），未导入草稿。" });
              return;
            }
            const fnImport = optServerImportRef.current;
            if (fnImport === undefined) {
              setRun({
                kind: "failed",
                message: "服务端已开放生产导入，但当前工作台未接线；未修改草稿。",
              });
              return;
            }
            try {
              const jsOutcome = await fnImport({
                taskId: jsCaptured.taskId,
                windowId: jsCaptured.windowId,
                suggestionIds: jsPlan.suggestionIds,
              });
              if (nGen !== runGenRef.current) return;
              if (!jsOutcome.ok) {
                setRun({ kind: "failed", message: `未能确认 AI 导入，请重新领取查看服务端草稿：${jsOutcome.reason}` });
                return;
              }
              const vItems = buildServerImportItems(jsOutcome, jsPlan.suggestionIds);
              setRun({
                kind: "result",
                taskId: jsCaptured.taskId,
                windowId: jsCaptured.windowId,
                provenance: [],
                dismissed: dismissedRef.current,
                ignoredCount:
                  jsPlan.ignoredCount + Math.max(0, jsPlan.suggestionIds.length - vItems.length),
                resultDigest: jsResult.result_digest ?? null,
                bServerBacked: true,
                items: vItems,
              });
              return;
            } catch (err) {
              setRun({
                kind: "failed",
                message: `未能确认 AI 导入，请重新领取查看服务端草稿：${safeErrorMessage(err)}`,
              });
              return;
            }
          }
          try {
            const jsProjected = await projectAnnotationResult(jsResult, {
              projectId: jsCaptured.projectId,
              packageId: jsCaptured.packageId,
              episode: jsCaptured.episode,
              durationUs: jsCaptured.durationUs,
              labels: latestRef.current.context.labels,
              existingEvents: latestRef.current.context.events,
              dismissed: dismissedRef.current,
            }, optDeriveRef.current);
            if (nGen !== runGenRef.current || !fnStillCurrent(jsCaptured)) {
              if (nGen === runGenRef.current) {
                setRun({ kind: "stale", reason: "结果投影期间运行条件已变化；未插入当前草稿。" });
              }
              return;
            }
            if (!applyOverlayRef.current(jsProjected.addedEvents)) {
              setRun({ kind: "stale", reason: "结果到达时当前草稿已变化或有同 ID 事件；未插入。" });
              return;
            }
            setRun({
              kind: "result",
              taskId: jsCaptured.taskId,
              windowId: jsCaptured.windowId,
              provenance: jsProjected.provenance,
              dismissed: dismissedRef.current,
              ignoredCount: jsProjected.ignoredCount,
              resultDigest: jsResult.result_digest ?? null,
              bServerBacked: false,
            });
            return;
          } catch (err) {
            setRun({
              kind: "failed",
              message: `AI 结果校验失败，未插入任何盒子：${safeErrorMessage(err)}`,
            });
            return;
          }
        }
        const strState = jsResult.task_state;
        if (strState === "SUCCEEDED" || strState === "PARTIAL" || strState === "FAILED" ||
            strState === "CANCELED" || strState === "INVALID" || strState === "MISSING") {
          setRun({ kind: "failed", message: `AI 任务未产生可用结果（${strState}）。` });
          return;
        }
        await fnSleepRef.current(nPollMs);
      }
    } catch (err) {
      if (nGen !== runGenRef.current) return;
      setRun({ kind: "failed", message: `创建 AI 任务失败：${safeErrorMessage(err)}` });
    }
  }, [fnStillCurrent, nPollMs]);

  const noteOverlayRemoved = useCallback((strEventId: string): void => {
    const jsRun = runRef.current;
    if (jsRun.kind !== "result" || jsRun.bServerBacked) return;
    if (!jsRun.provenance.some((row) => row.event_id === strEventId)) return;
    if (dismissedRef.current.some((row) => row.event_id === strEventId &&
        row.task_id === jsRun.taskId)) return;
    const vNext = [...dismissedRef.current, { event_id: strEventId, task_id: jsRun.taskId }];
    dismissedRef.current = vNext;
    setRun({ ...jsRun, dismissed: vNext });
  }, []);

  const reset = useCallback((): void => {
    runGenRef.current += 1;
    dismissedRef.current = [];
    setRun({ kind: "idle" });
  }, []);

  const overlayItems: AiDraftItem[] = run.kind === "result"
    ? run.bServerBacked
      ? [...(run.items ?? [])]
      : toAiDraftItems({
          events: [...context.events],
          provenance: run.provenance,
          dismissed: run.dismissed,
          skipped: [],
        })
    : [];
  // 服务端已持久化 ai_sources 的导入不是本地 overlay：不阻止正式提交，不显示来源缺失提示。
  const bHasOverlay = run.kind === "result" && !run.bServerBacked && overlayItems.length > 0;
  const lifecycle: AiAnnotationLifecycle = run.kind === "result"
    ? { kind: "result", items: overlayItems, ignored_count: run.ignoredCount }
    : run;

  return {
    bFeatureAvailable,
    readiness,
    lifecycle,
    authorizeRun,
    noteOverlayRemoved,
    reset,
    hasOverlay: bHasOverlay,
  };
}
