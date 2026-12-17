/**
 * 标注工作台的状态与副作用。
 *
 * - 页面只保留 JSX；租约、草稿、提交、审核与导航守卫的编排都在这里。
 * - 可编辑 = 项目写权限 + 当前 episode 的有效租约 + 质检阶段允许该动作。
 * - 所有异步结果在 await 之后校验编辑会话代际与阅读代际，旧会话的迟到响应不写回。
 * - 提交锁用同步 ref：state 更新有延迟，拦不住同一 tick 的第二次调用。
 * - 离开页面先 flush 草稿，再检查返工/审核/训练输入的未保存状态。
 */

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import {
  AnnotationAiSource,
  AnnotationClaim,
  AnnotationEpisodeRecord,
  AnnotationEvent,
  ApiClient,
  SpApiError,
  describeApiError,
} from "../../api/client";
import { useQualityFlow } from "../../quality/useQualityFlow";
import { useAuth } from "../../auth/AuthProvider";
import { type CameraFeed, type CameraGridHandle } from "../../annotation/CameraGrid";
import {
  decideLeave,
  isEditingFrozen,
  kReleaseBudgetMessage,
  lockEditingFrozen,
  releaseWithinBudget,
  setLeaveAction,
  setLeaveNotice,
  setNavigationGuard,
} from "../../annotation/navGuard";
import { createPlayhead } from "../../annotation/playhead";
import { useInlineConfirmation } from "../../annotation/useInlineConfirmation";
import { describeSave } from "../../annotation/AnnotationForms";
import { useDraftAutosave } from "../../annotation/useDraftAutosave";
import { useLabels } from "./useLabels";
import { useLease } from "./useLease";
import { useAnnotationStatus } from "./useAnnotationStatus";
import { usePreviewIndex } from "./usePreviewIndex";
import { useReviewQueue } from "./useReviewQueue";
import { useNavGuardState } from "../../annotation/useNavGuardState";
import { promoteClipLabel } from "./promoteClipLabel";
import type { PromoteClipLabelResult } from "./promoteClipLabel";
import { useAiAnnotationRun } from "../../ai/useAiAnnotationRun";
import type {
  AiServerImportOutcome,
  AiServerImportRequest,
} from "../../ai/useAiAnnotationRun";
import {
  addAiOverlayIds,
  clearCurrentAiOverlay,
  emptyAiOverlayHistory,
  resetAiOverlayHistory,
  syncAiOverlayIds,
} from "../../ai/aiOverlayHistory";

import {
  cloneEvents,
  makeEventId,
  noteValidationError,
  resolveAnnotationKey,
  sortEvents,
  timelineDeleteAllowed,
  validateEpisodeRecord,
  validateEvents,
} from "../../annotation/model";

// 领取租约与续租间隔的规则见 src/annotation/model.ts（§4.2）：间隔按服务端租约动态计算。

/** 单个 AI 来源编辑理由的 UTF-8 上限（与服务端 kAiProvenanceMaxReasonBytes 对齐）。 */
const kAiReasonMaxBytes = 512;

function utf8ByteLength(strValue: string): number {
  return new TextEncoder().encode(strValue).length;
}

/** 只信服务端 `review_required`：删除/原样恢复的来源不会被当成需要理由。 */
function reviewRequiredFromSources(
  vSources: readonly AnnotationAiSource[] | undefined,
): string[] {
  if (!Array.isArray(vSources)) return [];
  return vSources
    .filter((source) => source.state !== "REMOVED" && source.review_required === true)
    .map((source) => source.event_id);
}

/** 从 409 `label_not_promoted` 的 details 里读取服务端点名的未提升事件。 */
function readEventIdList(value: unknown): string[] {
  if (!Array.isArray(value)) return [];
  const vIds: string[] = [];
  for (const item of value) {
    if (typeof item === "string" && item !== "") {
      vIds.push(item);
    } else if (item !== null && typeof item === "object") {
      const strId = (item as Record<string, unknown>).event_id;
      if (typeof strId === "string" && strId !== "") vIds.push(strId);
    }
  }
  return vIds;
}

/**
 * 汇总未提升标签的事件 ID。
 *
 * 优先使用服务端 details（`event_ids` / `unpromoted_event_ids` / `events`）点名的
 * 事件；服务端未提供时回退为本地草稿里确实没有 label_id 的事件，保证提示可操作。
 */
function labelNotPromotedEventIds(
  err: SpApiError,
  vEvents: readonly AnnotationEvent[],
): string[] {
  const jsDetails = err.details as Record<string, unknown> | undefined;
  if (jsDetails !== undefined && jsDetails !== null) {
    for (const strKey of ["event_ids", "unpromoted_event_ids", "events"]) {
      const vIds = readEventIdList(jsDetails[strKey]);
      if (vIds.length > 0) return [...new Set(vIds)];
    }
    if (typeof jsDetails.event_id === "string" && jsDetails.event_id !== "") {
      return [jsDetails.event_id];
    }
  }
  return vEvents.filter((event) => !event.label_id).map((event) => event.event_id);
}

/**
 * 找出本次编辑里第一条不合法的备注（编辑器侧守卫）。
 *
 * 只检查新增或被改动的 note：历史数据里若已有旧备注，不应因一次时间轴拖动而被整批
 * 拒绝。长度/UTF-8 口径与服务端一致；控制字符（含换行）合法。
 */
function firstInvalidNotePatch(
  vPrevEvents: readonly AnnotationEvent[],
  vNextEvents: readonly AnnotationEvent[],
): string | null {
  const mapPrev = new Map(vPrevEvents.map((event) => [event.event_id, event]));
  for (const event of vNextEvents) {
    const optPrev = mapPrev.get(event.event_id);
    if (optPrev !== undefined && optPrev.note === event.note) continue;
    const strError = noteValidationError(event.note);
    if (strError !== null) return strError;
  }
  return null;
}

/**
 * 用现有浏览器 prompt 收集一条人工修改理由；取消返回 null。
 * 仅接受非空且 UTF-8 ≤512 字节的输入，与服务端校验一致。
 */
function promptAiEditReason(
  strLabel: string,
  strContext = "AI 来源事件已被人工修改",
): string | null {
  if (typeof window === "undefined" || typeof window.prompt !== "function") return null;
  for (;;) {
    const strInput = window.prompt(
      `${strContext}「${strLabel}」。\n` +
      `请填写提交理由（必填，UTF-8 ≤ ${kAiReasonMaxBytes} 字节）；取消将不提交。`,
      "",
    );
    if (strInput === null) return null;
    const strReason = strInput.trim();
    if (strReason !== "" && utf8ByteLength(strReason) <= kAiReasonMaxBytes) return strReason;
    if (typeof window.alert === "function") {
      window.alert(strReason === ""
        ? "理由不能为空。"
        : `理由超过 ${kAiReasonMaxBytes} 字节。`);
    }
  }
}

export interface AnnotationWorkspaceProps {
  purpose?: "annotation" | "review";
  api: ApiClient;
  packageId: string;
  version: number;
  episode: number;
  onBack: () => void;
  onEpisodeChange: (nEpisode: number) => void;
}

/**
 * 标注工作台的状态机与副作用编排。
 *
 * @param props.purpose 工作台用途：annotation 编辑，review 审核修正；决定需要哪个权限。
 * @param props.api 当前项目作用域的客户端。
 * @param props.packageId / props.version / props.episode 当前编辑对象；三元组变化会
 *   丢弃上一集的领取与编辑会话。
 * @param props.onBack 返回列表，由页面层切路由。
 * @param props.onEpisodeChange 切换集号，由页面层改写路由。
 * @returns 页面渲染所需的全部状态与动作。bUiEditable 供界面即时禁用，
 *   bBlockedFromEditing 供事件回调内同步拦截。
 */
export function useAnnotationWorkspace({
  api,
  packageId,
  version,
  episode,
  purpose = "annotation",
}: AnnotationWorkspaceProps) {
  const { session } = useAuth();
  const quality = useQualityFlow(api, packageId, episode);
  // 本页（资源）所属项目：<video src> 无法发 X-Project-ID，媒体地址须显式携带它（§5）。
  const strProjectId = session?.current_project_id ?? "";
  const { status, error, setError, loadStatus, bReady } =
    useAnnotationStatus(api, packageId, version);
  const [note, setNote] = useState<string | null>(null);
  // 返工回应/审核依据/训练证据由质检面板维护，不属于 events/episode 草稿；
  // 它们的未保存状态必须并入同一个离开守卫，否则标注保存成功就会静默放行。
  const [bAuxDirty, setAuxDirty] = useState(false);
  // 只读已发布标注的读取错误单独存放：预览索引成功会把通用 error 清空，
  // 共用同一槽位会让"读取失败"被静默抹掉并显示成空事件。
  const [strReadError, setReadError] = useState<string | null>(null);
  const auxDirtyRef = useRef(bAuxDirty);
  auxDirtyRef.current = bAuxDirty;
  const { labels, labelRevision, saveLabels, applyLabelSet } = useLabels(api, setNote);
  const [busy, setBusy] = useState(false);

  // 编辑会话
  const [events, setEvents] = useState<AnnotationEvent[]>([]);
  // episode 记录（§11.1）：instruction/outcome/failures/ontology_version。与事件一同保存。
  const [episodeRecord, setEpisodeRecord] = useState<AnnotationEpisodeRecord | null>(null);
  const [selectedId, setSelectedId] = useState<string | null>(null);
  const [draftKind, setDraftKind] = useState<"interval" | "point">("interval");
  const playhead = useMemo(createPlayhead, [packageId, version, episode]);
  const setCurrentUs = playhead.set;
  const confirmation = useInlineConfirmation(`${api.scopeId}:${packageId}:${version}:${episode}`);
  const [playing, setPlaying] = useState(false);
  const [focusedKey, setFocusedKey] = useState("");
  // 租约状态由 useLease 维护；这里只保留提交基线与草稿失效挂钩。
  const [basePublishedVersion, setBasePublishedVersion] = useState(0);
  // saver 先于 useLease 创建，但它的 409 处置需要清空租约：经 ref 调用后置的 clearLease。
  const clearLeaseRef = useRef<(strReason?: string) => void>(() => {});
  // 领取成功后重置编辑会话、以及读取 saver 的待保存状态：两者都依赖后置的 saver，经 ref 解耦。
  const applyClaimRef = useRef<(claim: AnnotationClaim) => void>(() => {});
  // React effect 清理晚于领取响应；同步代际阻止在此窗口到达的旧只读请求覆盖草稿。
  const readGenerationRef = useRef(0);
  const saverApiRef = useRef<{ bHasPending: boolean }>({ bHasPending: false });
  // 释放去重：同一租约只发一次 DELETE（领取/重领后清空）。
  const releasedLeaseRef = useRef<string | null>(null);
  // 撤销栈深度用 state 镜像：ref 变化不触发重渲染，撤销按钮的禁用态会一直是初始值。
  const [undoDepth, setUndoDepth] = useState(0);
  const [redoDepth, setRedoDepth] = useState(0);
  const [submitState, setSubmitState] = useState<
    | { kind: "idle" }
    | { kind: "submitting" }
    | { kind: "published"; version: number }
    | { kind: "conflict"; message: string; currentVersion?: number }
    | { kind: "label_not_promoted"; message: string; eventIds: string[] }
  >({ kind: "idle" });
  // 撤销栈（§7 撤销）：只记录编辑历史，不入服务端。
  const undoRef = useRef<AnnotationEvent[][]>([]);
  // 重做栈（与撤销互补，Ctrl/⌘+Shift+Z）：撤销时把当前状态压入；任何新编辑都清空
  //（分支历史不可并存，与主流编辑器语义一致）。
  const redoRef = useRef<AnnotationEvent[][]>([]);
  // 一次手势（拖动/调整边界）内的连续变更只记一条撤销：首个变更压栈后置真，
  // 后续变更跳过，直到下一次 pointerdown（onGestureStart）重置。否则一次拖动
  // 会产生几十上百个撤销步骤，还会把 100 上限的栈一次耗尽、挤掉更早的历史。
  const gesturePushedRef = useRef(false);
  // 本标签页刚发布过：阻止只读加载用旧版本内容覆盖屏幕上刚提交的事件
  // （提交后 leaseToken 置空会触发只读加载，而 URL 仍指向进入时的旧版本）。
  const publishedRef = useRef(false);
  // 提交锁：doSubmit 入口同步置位，防止同一事件循环内的重复提交，并在提交与发布
  // 期间冻结所有编辑入口（applyEvents / updateEpisode / undo / 删除 / 审核修正 / 重领）。
  // 判定必须用同步 ref（state 更新有延迟），state 只用于按钮禁用与界面提示。
  const submitLockRef = useRef(false);
  const [bSubmitting, setBSubmitting] = useState(false);
  // 页面编辑会话代际：切换 episode/版本/包时递增。异步提交的各次 await 之后校验它，
  // 确保已离开该编辑会话的提交结果不再写回（组件可能未卸载、只是 props 变化）。
  const nEditGenRef = useRef(0);
  // 在途提交 Promise：导航守卫在 flush 前先 await 它，确保提交完成前
  // 不卸载页面、不释放租约；只等待已在进行的提交，绝不触发新提交或循环等待。
  const submitPromiseRef = useRef<Promise<boolean> | null>(null);
  // navGuard 冻结状态：导航事务（runNavigationTransaction）在途或提交
  // 在途期间为真。转到 React state 只驱动渲染禁用；回调内的同步判断另见
  // bBlockedFromEditing（state 更新有延迟，拦不住同一 tick 的调用）。
  const bNavFrozen = useNavGuardState(isEditingFrozen);

  const {
    leaseToken,
    leaseExpiresAt,
    bHasLease,
    readOnlyReason,
    setReadOnlyReason,
    holder,
    setHolder,
    leaseWarning,
    optLeaseRemainSec,
    renewIntervalMs,
    bExactLease,
    doClaim,
    clearLease,
  } = useLease(api, packageId, episode, {
    purpose,
    fnHasPending: () => saverApiRef.current.bHasPending,
    fnConfirmDiscard: () => confirmation.request(
      "重新领取该 episode 会丢弃当前未保存的草稿（可能已被他人推进）。确定放弃这些修改并重新领取吗？",
    ),
    fnApplyClaim: (claim) => applyClaimRef.current(claim),
    fnConfirmCancelNote: () =>
      "已取消重新领取：未保存的草稿仍保留在本页，可点“重试保存”后再处理。",
    fnSetNote: setNote,
    fnSetBusy: setBusy,
    fnBlocked: () => submitLockRef.current || isEditingFrozen(),
    fnOnNewLease: () => {
      releasedLeaseRef.current = null;
    },
  });

  const bPhaseAllows = quality.bEnabled === false || (quality.bEnabled === true && Boolean(quality.jsFlow?.actions?.includes(purpose === "review" ? "review" : "annotate")));
  const canEdit = Boolean(status?.can_edit) && (api.hasPermission?.(purpose === "review" ? "quality.review" : "annotation.edit") ?? true) && bPhaseAllows;
  // 可编辑 = 有项目写权限且持有当前 episode 的有效租约（渲染层共用判断）。
  const bEditable = canEdit && bHasLease && (purpose === "annotation" || quality.bEnabled === false);

  // 失权时保留“最后已知草稿”：只读加载分支默认会用已发布内容覆盖页面；
  // 若此前持有过租约且本地有事件，覆盖会把未发布的草稿从眼前抹掉（0/500 假空）。
  const eventsRef = useRef(events);
  eventsRef.current = events;
  // 服务端导入返回后要确认仍处于同一租约/编辑会话；这些值不能在 await 后读闭包。
  const leaseTokenLiveRef = useRef(leaseToken);
  leaseTokenLiveRef.current = leaseToken;
  const bHasLeaseLiveRef = useRef(bHasLease);
  bHasLeaseLiveRef.current = bHasLease;
  const bHadLeaseRef = useRef(false);
  if (bHasLease) bHadLeaseRef.current = true;
  // 本地编辑代际与 AI 本地 overlay：
  // - AI 结果只合入当前本地草稿的可见 overlay；现有 draft PUT 没有 ai_sources 字段，
  //   不能把 AI 事件当作普通人工事件自动保存/提交。overlay 事件从 saver 中过滤，并在
  //   正式提交前阻止，直到真实 provenance 写入 seam 可用。
  const [nLocalEditGeneration, setNLocalEditGeneration] = useState(0);
  const [bAiOverlay, setBAiOverlay] = useState(false);
  const aiHistoryRef = useRef(emptyAiOverlayHistory());
  const aiNoteRemovedRef = useRef<(strEventId: string) => void>(() => {});
  const aiResetRef = useRef<() => void>(() => {});
  // 服务端权威 AI 来源与“当前修订仍需理由”的事件；只从 claim/view/import/PUT 刷新，
  // 不在浏览器推断内容差异，避免把删除/原样恢复误当成理由变更。
  const aiSourcesRef = useRef<readonly AnnotationAiSource[]>([]);
  const reviewRequiredRef = useRef<readonly string[]>([]);
  const fnTrackAiProvenance = useCallback((jsProvenance?: {
    ai_sources?: readonly AnnotationAiSource[] | null;
    review_required_event_ids?: readonly string[] | null;
  } | null) => {
    if (jsProvenance === undefined || jsProvenance === null) return;
    const vSources = Array.isArray(jsProvenance.ai_sources) ? jsProvenance.ai_sources : [];
    aiSourcesRef.current = vSources;
    reviewRequiredRef.current = Array.isArray(jsProvenance.review_required_event_ids)
      ? jsProvenance.review_required_event_ids.filter((strId) => typeof strId === "string")
      : reviewRequiredFromSources(vSources);
  }, []);

  const fnSyncAiOverlayIds = useCallback((vEvents: AnnotationEvent[]) => {
    const jsNext = syncAiOverlayIds(aiHistoryRef.current, vEvents);
    for (const strId of jsNext.removed) aiNoteRemovedRef.current(strId);
    aiHistoryRef.current = jsNext.history;
    setBAiOverlay(jsNext.history.current.size > 0);
  }, []);

  const fnResetAiOverlayState = useCallback(() => {
    // 只有 undo/redo 历史也被清空时，才能丢弃 AI tombstone；否则撤销可能把
    // 无来源的 AI 事件重新带回 events，并被当作普通人工事件保存/提交。
    aiHistoryRef.current = resetAiOverlayHistory();
    aiSourcesRef.current = [];
    reviewRequiredRef.current = [];
    undoRef.current = [];
    redoRef.current = [];
    gesturePushedRef.current = false;
    setUndoDepth(0);
    setRedoDepth(0);
    setSelectedId(null);
    setBAiOverlay(false);
    aiResetRef.current();
  }, []);

  const fnClearAiOverlay = useCallback(() => {
    // 租约丢失时只移除当前可见 overlay，保留 known tombstone：undo/redo 栈尚未清空，
    // 若之后恢复同一事件，fnSyncAiOverlayIds 仍能识别它，继续从 saver 过滤并阻止提交。
    const known = aiHistoryRef.current.known;
    if (known.size > 0) {
      setEvents((prev) => prev.filter((event) => !known.has(event.event_id)));
    }
    aiHistoryRef.current = clearCurrentAiOverlay(aiHistoryRef.current);
    setBAiOverlay(false);
    aiResetRef.current();
  }, []);

  const { episodes, meta, frames, durationUs } =
    usePreviewIndex(api, status, episode, packageId, version, setError);
  // ---- 审核决策（C-2/§9.2）：五类决策入口在 QcPanel，这里提供两条提交路径 ----
  // 盲审已移除：审核决策与意图键仍在（自动质检证据始终可见）。
  const { doReview, resetReview } = useReviewQueue(
    api, packageId, episode, leaseToken, submitLockRef);

  // ---- 草稿自动保存（§7）----
  const saver = useDraftAutosave(
    useCallback(
      async (vEvents: AnnotationEvent[], vEpisode: AnnotationEpisodeRecord | null,
             nExpected: number) => {
        if (leaseToken === null) throw new Error("尚未领取该 episode");
        const jsSaved = await api.saveAnnotationDraft(
          packageId, episode, leaseToken, nExpected, vEvents, vEpisode);
        // 每次 PUT 都刷新服务端权威来源与 review_required；提交前用 flush 后的值。
        fnTrackAiProvenance(jsSaved);
        return jsSaved;
      },
      [api, episode, fnTrackAiProvenance, leaseToken, packageId],
    ),
    useCallback((strMessage: string, strCode: string) => {
      // 两种 409 都清空租约并转只读，但提示文案必须区分，避免"租约过期"被报成
      // "修订号冲突"：
      // - lease_conflict：租约过期或被接管，编辑权已失效。
      // - draft_conflict：草稿修订号被别人推进，本标签页已失去编辑权（§4.2）。
      // - 其余（含空 code 的兼容兜底）：按草稿冲突提示。
      const strReason = strCode === "lease_conflict"
        ? `编辑权已失效（租约过期或被接管）：${strMessage}。请重新领取该 episode。`
        : `草稿修订号冲突：${strMessage}。请重新领取该 episode。`;
      clearLeaseRef.current(strReason);
    }, []),
  );
  const { reset: resetSaver } = saver;
  saverApiRef.current.bHasPending = saver.hasPending;
  clearLeaseRef.current = clearLease;
  // 成功领取后重置编辑会话（有草稿用草稿；没有则用服务端按最新已发布 JSONL 初始化的事件列表）。
  applyClaimRef.current = (claim) => {
    readGenerationRef.current += 1;
    fnResetAiOverlayState();
    setBasePublishedVersion(claim.episode_published_version);
    setReadError(null);
    publishedRef.current = false;
    undoRef.current = [];
    redoRef.current = [];
    gesturePushedRef.current = false;
    setUndoDepth(0);
    setRedoDepth(0);
    setSelectedId(null);
    resetSaver(claim.draft_revision, null);
    setEvents(sortEvents(cloneEvents(claim.draft ?? [])));
    setEpisodeRecord(claim.episode ?? null);
    fnTrackAiProvenance(claim);
    setSubmitState({ kind: "idle" });
  };

  // 租约失效：AI overlay 不是持久化事实，离开当前编辑权即丢弃；迟到的任务结果也
  // 由 AI hook 的 identity 检查丢弃。
  useEffect(() => {
    if (bHasLease) return;
    fnClearAiOverlay();
  }, [bHasLease, fnClearAiOverlay]);

  // 释放租约与离开守卫都要读最新的客户端与保存器，但释放/守卫的生命周期不能
  // 跟着它们重建（见下方两个 effect 的说明）。
  const apiRef = useRef(api);
  useEffect(() => {
    apiRef.current = api;
  }, [api]);
  const saverRef = useRef(saver);
  useEffect(() => {
    saverRef.current = saver;
  });

  // 切换 episode/版本：丢弃上一集的领取与编辑会话。旧令牌绝不能带到新一集
  // （服务端按 episode 校验令牌，但界面也会据此误判"已持有编辑权"）。
  useEffect(() => {
    // 编辑会话代际递增：作废仍在途的提交，其迟到响应不得
    // 写回本会话。
    nEditGenRef.current += 1;
    readGenerationRef.current += 1;
    submitLockRef.current = false;
    setBSubmitting(false);
    clearLease();
    setSelectedId(null);
    setEvents([]);
    fnResetAiOverlayState();
    setNLocalEditGeneration((n) => n + 1);
    setEpisodeRecord(null);
    setHolder(null);
    setReadOnlyReason(null);
    setSubmitState({ kind: "idle" });
    setAuxDirty(false);
    undoRef.current = [];
    redoRef.current = [];
    gesturePushedRef.current = false;
    setUndoDepth(0);
    setRedoDepth(0);
    publishedRef.current = false;
    bHadLeaseRef.current = false;
    // 上一个 episode 的审核意图键不得带到新一集（键含随机段，但意图语义已变）。
    resetReview();
    resetSaver(0, null);
  }, [packageId, version, episode, fnResetAiOverlayState, resetSaver, resetReview, clearLease]);

  // 只读视图（§5/§7）：未持有领取时按指定版本读取该 episode 的已发布事件与领取者。
  //
  // - 不展示任何未提交草稿：历史标注只由已发布 JSONL 决定（§4.2）。
  // - 未领取时也能看到别人正在编辑，以及此前提交的标注。
  // - 持有领取时以 claim 返回的草稿为准，本分支不覆盖本地编辑。
  // - 草稿冲突（409）会清掉租约从而落到本分支；此时保留本地可见编辑，只更新
  //   领取者与发布版本等只读元数据，否则眼前的编辑会瞬间消失。
  useEffect(() => {
    if (bHasLease || !status?.enabled || publishedRef.current) return;
    const nReadGeneration = ++readGenerationRef.current;
    const bKeepLocalEdits = saverRef.current.hasPending ||
      (bHadLeaseRef.current && eventsRef.current.length > 0);
    let alive = true;
    void (async () => {
      try {
        const view = await api.getAnnotationEpisode(packageId, version, episode);
        if (!alive || nReadGeneration !== readGenerationRef.current) return;
        if (!bKeepLocalEdits) {
          setEvents(sortEvents(cloneEvents(view.events ?? [])));
          fnResetAiOverlayState();
          setEpisodeRecord(view.episode ?? null);
        }
        fnTrackAiProvenance(view);
        setReadError(null);
        setBasePublishedVersion(view.published_version ?? 0);
        const optLease = view.lease;
        setHolder(
          optLease && (optLease.display_name || optLease.expires_at) ? optLease : null,
        );
      } catch (errReadOnly) {
        if (!alive || nReadGeneration !== readGenerationRef.current) return;
        // 读取失败不能伪装成"这集没有标注"：保留已显示内容，并明确提示当前视图不完整。
        setReadError(`读取已发布标注失败，当前显示可能不完整：${
          errReadOnly instanceof Error ? errReadOnly.message : String(errReadOnly)}`);
      }
    })();
    return () => {
      alive = false;
    };
  }, [api, packageId, version, episode, bHasLease, status?.enabled, fnResetAiOverlayState,
      fnTrackAiProvenance]);

  // 提交锁期间的可编辑判断：state 用于渲染禁用，ref 用于事件回调内同步判定。
  // state 更新要等下一次渲染，拦不住同一 tick 内的第二次调用。
  const bCanMutate = bEditable && !submitLockRef.current;

  // 所有修改入口的统一同步拦截判据：有编辑权、未持提交锁、未处于 navGuard 冻结。
  // 用 isEditingFrozen() 同步读取，使冻结置位的同一 tick 内调用的 applyEvents /
  // updateEpisode / undo 也被拦下；bNavFrozen 是 state，更新滞后，不能只靠它。
  const bBlockedFromEditing = useCallback(
    () => !bEditable || submitLockRef.current || isEditingFrozen(),
    [bEditable],
  );

  // 编辑事件：入撤销栈 + 标记待保存。bCoalesce=true 表示同一手势内的连续变更
  // （拖动/调整边界），只在手势的第一次变更入栈，避免逐 pointermove 记录。
  const applyEvents = useCallback(
    (next: AnnotationEvent[], bCoalesce = false) => {
      // 提交开始或导航冻结期间：不再接受内容变更，否则提交的
      // revision 对应内容与提交成功后残留的编辑不一致。
      if (bBlockedFromEditing()) return;
      const sorted = sortEvents(next);
      // 备注是自由文本但仍有界：长度按 UTF-8 字节、必须是合法 UTF-8（控制字符合法）。
      // 在进入撤销栈与自动保存之前拦下，避免把服务端必拒的内容留在草稿里。
      const strNoteError = firstInvalidNotePatch(events, sorted);
      if (strNoteError !== null) {
        setNote(`备注未保存：${strNoteError}`);
        return;
      }
      if (bCoalesce) {
        if (!gesturePushedRef.current) {
          undoRef.current.push(events);
          if (undoRef.current.length > 100) undoRef.current.shift();
          setUndoDepth(undoRef.current.length);
          gesturePushedRef.current = true;
          // 新编辑使重做栈失效（分支历史不可并存）。
          if (redoRef.current.length > 0) { redoRef.current = []; setRedoDepth(0); }
        }
      } else {
        undoRef.current.push(events);
        if (undoRef.current.length > 100) undoRef.current.shift();
        setUndoDepth(undoRef.current.length);
        if (redoRef.current.length > 0) { redoRef.current = []; setRedoDepth(0); }
      }
      setEvents(sorted);
      fnSyncAiOverlayIds(sorted);
      setNLocalEditGeneration((n) => n + 1);
      // AI overlay 事件不能当作普通人工事件写入草稿：现有 PUT 没有 ai_sources。
      saver.markDirty(
        sorted.filter((event) => !aiHistoryRef.current.current.has(event.event_id)),
        episodeRecord,
      );
    },
    [bBlockedFromEditing, episodeRecord, events, fnSyncAiOverlayIds, saver, setNote],
  );

  // episode 记录变更（§11.1）：与事件共用草稿自动保存。
  // 先算 next 再 set + markDirty：setState 的 updater 必须是纯函数（StrictMode 下会被调用
  // 两次，在其中做副作用会把同一变更标记两次，且无法保证与实际提交的内容一致）。
  const updateEpisode = useCallback(
    (patch: Partial<AnnotationEpisodeRecord>) => {
      if (bBlockedFromEditing()) return;
      const next = { ...(episodeRecord ?? {}), ...patch };
      setEpisodeRecord(next);
      setNLocalEditGeneration((n) => n + 1);
      saver.markDirty(
        events.filter((event) => !aiHistoryRef.current.current.has(event.event_id)),
        next,
      );
    },
    [bBlockedFromEditing, episodeRecord, events, saver],
  );

  const undo = useCallback(() => {
    // 提交开始或导航冻结期间冻结撤销。
    if (bBlockedFromEditing()) return;
    const prev = undoRef.current.pop();
    if (prev === undefined) return;
    gesturePushedRef.current = false;
    setUndoDepth(undoRef.current.length);
    // 撤销把当前状态压入重做栈，Ctrl/⌘+Shift+Z 可回放。
    redoRef.current.push(events);
    if (redoRef.current.length > 100) redoRef.current.shift();
    setRedoDepth(redoRef.current.length);
    setEvents(prev);
    fnSyncAiOverlayIds(prev);
    setNLocalEditGeneration((n) => n + 1);
    saver.markDirty(
      prev.filter((event) => !aiHistoryRef.current.current.has(event.event_id)),
      episodeRecord,
    );
  }, [bBlockedFromEditing, episodeRecord, events, fnSyncAiOverlayIds, saver]);

  const redo = useCallback(() => {
    if (bBlockedFromEditing()) return;
    const next = redoRef.current.pop();
    if (next === undefined) return;
    gesturePushedRef.current = false;
    setRedoDepth(redoRef.current.length);
    undoRef.current.push(events);
    if (undoRef.current.length > 100) undoRef.current.shift();
    setUndoDepth(undoRef.current.length);
    setEvents(next);
    fnSyncAiOverlayIds(next);
    setNLocalEditGeneration((n) => n + 1);
    saver.markDirty(
      next.filter((event) => !aiHistoryRef.current.current.has(event.event_id)),
      episodeRecord,
    );
  }, [bBlockedFromEditing, episodeRecord, events, fnSyncAiOverlayIds, saver]);

  // AI 结果合入当前本地草稿的可见 overlay。它进入同一 events 列表，因此原生编辑/
  // 删除/撤销都可用；但 saver 会过滤它、提交会阻止，避免把无 ai_sources 的盒子
  // 当成普通人工事件持久化/发布。
  const applyAiOverlay = useCallback((vEvents: readonly AnnotationEvent[]) => {
    if (vEvents.length === 0) return true;
    if (bBlockedFromEditing()) return false;
    const current = eventsRef.current;
    if (vEvents.some((event) => current.some((item) => item.event_id === event.event_id))) {
      return false;
    }
    const sorted = sortEvents([...current, ...vEvents]);
    undoRef.current.push(current);
    if (undoRef.current.length > 100) undoRef.current.shift();
    setUndoDepth(undoRef.current.length);
    if (redoRef.current.length > 0) {
      redoRef.current = [];
      setRedoDepth(0);
    }
    aiHistoryRef.current = addAiOverlayIds(
      aiHistoryRef.current, vEvents.map((event) => event.event_id));
    setEvents(sorted);
    fnSyncAiOverlayIds(sorted);
    return true;
  }, [bBlockedFromEditing, fnSyncAiOverlayIds]);

  // 生产导入（capability.draft_import_enabled）：服务端按稳定 suggestion_id 原子写入
  // 当前草稿。只在“有租约 + 无未保存草稿 + 无本地 AI overlay”时进行，并用现有 saver
  // 的精确修订号；成功后以服务端返回的完整草稿/来源覆盖本地，不发送浏览器拼出的
  // 事件或来源。失败/会话切换绝不触碰人工草稿。
  const importAiOnServer = useCallback(async (
    jsRequest: AiServerImportRequest,
  ): Promise<AiServerImportOutcome> => {
    if (!bHasLease || leaseToken === null) {
      return { ok: false, reason: "当前没有 episode 编辑租约" };
    }
    if (submitLockRef.current || isEditingFrozen()) {
      return { ok: false, reason: "当前正在提交或导航，暂不能导入 AI 结果" };
    }
    if (saver.hasPending) {
      return { ok: false, reason: "草稿还有未保存的修改，请先保存后再导入 AI 结果" };
    }
    // 本地无来源 AI 盒子不能混入服务端权威草稿（否则会丢失或变成无来源事实）。
    if (aiHistoryRef.current.known.size > 0) {
      return { ok: false, reason: "当前页仍有本地 AI 盒子，不能混入服务端导入" };
    }
    const nGen = nEditGenRef.current;
    const strLease = leaseToken;
    const nExpectedRevision = saver.revision;
    // 导入期间冻结编辑：避免人工在服务端事务与本地覆盖之间插入新改动。
    const releaseFrozen = lockEditingFrozen();
    try {
      const jsRes = await api.importAnnotationAiSuggestions(
        packageId, episode, strLease, nExpectedRevision, jsRequest.taskId,
        jsRequest.suggestionIds, makeEventId(),
      );
      if (nGen !== nEditGenRef.current || leaseTokenLiveRef.current !== strLease ||
          !bHasLeaseLiveRef.current) {
        return { ok: false, reason: "导入返回前编辑会话或租约已变化，未写回本地草稿" };
      }
      if (!Array.isArray(jsRes.events) || !Array.isArray(jsRes.ai_sources) ||
          !Array.isArray(jsRes.imported_ids) || !Number.isSafeInteger(jsRes.draft_revision)) {
        return { ok: false, reason: "服务端导入响应缺少完整草稿/来源/修订号" };
      }
      const vNext = sortEvents(cloneEvents(jsRes.events));
      // 服务端已写入完整草稿：以它替换本地内容，并把撤销基线设为导入前内容。
      undoRef.current.push(eventsRef.current);
      if (undoRef.current.length > 100) undoRef.current.shift();
      setUndoDepth(undoRef.current.length);
      redoRef.current = [];
      setRedoDepth(0);
      gesturePushedRef.current = false;
      // 从此这些事件是普通草稿事件（来源已持久化）：不再过滤保存、不再阻止提交。
      aiHistoryRef.current = resetAiOverlayHistory();
      setBAiOverlay(false);
      setEvents(vNext);
      resetSaver(jsRes.draft_revision, null);
      fnTrackAiProvenance(jsRes);
      setNLocalEditGeneration((n) => n + 1);
      return {
        ok: true,
        draftRevision: jsRes.draft_revision,
        importedIds: jsRes.imported_ids,
        events: jsRes.events,
        sources: jsRes.ai_sources,
      };
    } catch (err) {
      // 失败路径不 setEvents / 不 resetSaver：保留原人工草稿与修订号。
      return { ok: false, reason: describeApiError(err) };
    } finally {
      releaseFrozen();
    }
  }, [api, bHasLease, episode, fnTrackAiProvenance, leaseToken, packageId, resetSaver,
      saver.hasPending, saver.revision]);

  // ---- 播放与定位 ----
  // 播放与定位统一经 CameraGrid 的句柄调用，复用网格内部一致的一套实现：playAll
  // （跳过已结束的短相机、处理自动播放被拒）、pauseAll，以及按每路 availableUs 钳制
  // 的 applyTime。直接操作 <video> 会绕过钳制，并与网格语义冲突。
  const cameraRef = useRef<CameraGridHandle | null>(null);

  // 用户定位播放头（时间轴拖动/QC 跳转/帧步进）：更新时钟并经网格定位（含钳制）。
  // 网格内部按 playing 决定是否立即写 currentTime；播放中写不会与 raf 主时钟打架，
  // 因为主时钟读的就是同一路已定位的元素。
  const seekTo = useCallback((us: number) => {
    setCurrentUs(us);
    cameraRef.current?.seek(us);
  }, [playhead]);

  // 播放/暂停：交给网格句柄，最终由网格回调 onPlayingChange 同步 playing 状态。
  const togglePlayback = useCallback(() => {
    cameraRef.current?.toggle();
  }, []);

  // 键盘：Ctrl/Cmd+Z 撤销、Delete 删除选中、空格播放或暂停、左右步进一帧。判定抽到
  // model.ts 的 resolveAnnotationKey：编辑权、可修改、冻结三个状态语义不同，组合容易
  // 写反，用纯函数与契约测试钉住。播放头读 store 的即时快照，避免反复重建监听。
  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      const target = e.target as HTMLElement | null;
      if (target !== null && (target.tagName === "INPUT" || target.tagName === "TEXTAREA")) return;
      // Delete/Backspace 只在事件列表焦点、持有效租约、非文字输入中生效（§9）。单独判据
      // 保证"在别处按删除"不会误删选中事件；文字输入已在上面排除。
      const elActive = document.activeElement as HTMLElement | null | undefined;
      const bEventFocused = Boolean(
        elActive && typeof elActive.closest === "function" && elActive.closest(".timeline-track"));
      const strAction = resolveAnnotationKey(e.key, {
        bMetaOrCtrl: e.metaKey || e.ctrlKey,
        bShift: e.shiftKey,
        bHasSelection: selectedId !== null,
        bHasLease,
        // 与 resolveAnnotationKey 的约定一致：bFrozen 只表示导航/提交冻结；编辑权与提交锁
        // 已分别由 bHasLease / bCanMutate 表达，不能混进来（否则播放会被提交锁误屏蔽）。
        // 提交在途时 lockEditingFrozen 已置位，因此提交期间播放仍被屏蔽。
        bCanMutate: bCanMutate && !submitLockRef.current,
        bFrozen: isEditingFrozen(),
      });
      if (strAction === "") return;
      if (strAction === "undo") {
        e.preventDefault();
        undo();
        return;
      }
      if (strAction === "redo") {
        e.preventDefault();
        redo();
        return;
      }
      if (strAction === "delete") {
        // 焦点判定（§9）：只有事件列表内才允许键盘删除；在页面别处按 Delete 不误删。
        if (!timelineDeleteAllowed({ bEventFocused, bHasLease, bTextInput: false,
                                     bFrozen: isEditingFrozen() })) return;
        e.preventDefault();
        applyEvents(events.filter((ev) => ev.event_id !== selectedId));
        setSelectedId(null);
        return;
      }
      if (strAction === "toggle-play") {
        e.preventDefault();
        // 与播放按钮一致走真实播放方法。
        void togglePlayback();
        return;
      }
      if (strAction === "step-prev" || strAction === "step-next") {
        e.preventDefault();
        const nDir = strAction === "step-next" ? 1 : -1;
        // 键盘事件读取即时播放位置，避免闭包停在注册时的快照。
        const nUs = playhead.getSnapshot();
        const nIdx = frames.findIndex((f) => f >= nUs);
        const nNext = Math.max(0, Math.min(frames.length - 1, (nIdx < 0 ? frames.length : nIdx) + nDir));
        if (frames.length > 0) seekTo(frames[nNext]);
      }
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, [applyEvents, bCanMutate, bHasLease, events, frames,
      selectedId, seekTo, togglePlayback, undo, redo, playhead]);

  // ---- 领取 / 续租 / 释放 ----

  // ---- 审核决策：审核意图由 useReviewQueue 维护 ----

  // 离开页面或切换 episode 时释放领取，让其他人可以接手（§4.2 主动释放）。
  //
  // - 时机：navGuard 的"离开前置动作"在守卫通过后、切页之前 await。登出与切项目会先
  //   让会话失效，若只在 React 卸载 cleanup 里释放，DELETE 必然 401 被吞，同事要等
  //   租约到期（ANNOTATION_LEASE_SECONDS，默认 90s）。
  // - cleanup 保留兜底释放，覆盖非导航事务的卸载；per-token 去重保证同一租约只发一次。
  // - 依赖里不放 api：CSRF 轮换或会话刷新会重建 ApiClient，计入依赖会形成
  //   释放 → 403 csrf_failed → 刷新会话 → 再释放的循环。凭据取 apiRef 的当前客户端，
  //   释放本身不会再引发刷新。
  const releaseLease = useCallback(
    async (strPackageId: string, nEpisode: number, strLease: string): Promise<void> => {
      if (releasedLeaseRef.current === strLease) return; // 同一租约只释放一次
      releasedLeaseRef.current = strLease;
      // 释放设 5s 请求预算（§8.1）：会话或 host 不可达时不无限等待。失败不阻断离开
      // （已确认的离开与登出仍继续），但把"租约可能保留至到期"写入离开提示通道，
      // 由 App 顶栏展示，不把失败改写成成功。
      const res = await releaseWithinBudget(
        (signalAbort) => apiRef.current.releaseAnnotation(strPackageId, nEpisode, strLease, signalAbort),
      );
      if (!res.bOk) setLeaveNotice(res.error ?? kReleaseBudgetMessage);
    },
    [],
  );
  useEffect(() => {
    if (!bHasLease || leaseToken === null) return;
    const strPackageId = packageId;
    const nEpisode = episode;
    const strLease = leaseToken;
    // 导航事务在守卫通过后 await 它：此刻会话仍有效，DELETE 才能成功。
    setLeaveAction(() => releaseLease(strPackageId, nEpisode, strLease));
    return () => {
      setLeaveAction(null);
      // 兜底：非导航事务导致的卸载仍尝试释放；已由离开动作释放过则跳过（去重）。
      void releaseLease(strPackageId, nEpisode, strLease);
    };
  }, [bHasLease, episode, leaseToken, packageId, releaseLease]);

  // 页面内导航守卫：← 返回、episode 切换、侧栏导航与浏览器前进后退都先问它。
  //
  // - Hash 导航不触发 beforeunload；没有守卫时"编辑后立即返回"会丢掉未保存草稿
  //   （保存请求 0 次、确认提示 0 次）。
  // - 统一等最后一次保存确认（flush）；只有保存失败（网络或冲突）才要求明确确认丢弃，
  //   取消则留在原地并提示。
  // - flush 前先 await 在途提交：直接放行会卸载页面并在提交完成前释放租约。这里只
  //   等待已在进行的那次提交，不触发新提交，因此不会循环等待或重复提交。
  // - 只在挂载时注册一次：守卫内部经 saverRef / submitPromiseRef 取最新状态。
  useEffect(() => {
    setNavigationGuard(async () => {
      const optSubmit = submitPromiseRef.current;
      if (optSubmit !== null) {
        try {
          await optSubmit;
        } catch {
          // 提交自身抛错：交由下面的 flush 决策（失败则要求确认丢弃）。
        }
      }
      const bLeave = await decideLeave(
        () => saverRef.current.flush(),
        confirmation.request,
      );
      if (!bLeave) {
        setNote("已取消离开：草稿尚未保存成功，可点“重试保存”后再离开。");
        return false;
      }
      // 标注草稿已确认保存，但返工回应/审核依据/训练证据仍可能只存在本地。
      // 它们没有自动保存端点语义（返工需显式保存），因此要求用户明确放弃。
      if (auxDirtyRef.current) {
        const bDiscard = await confirmation.request(
          "返工回应、审核依据或训练证据尚未提交保存。确定放弃这些输入并离开吗？",
        );
        if (!bDiscard) {
          setNote("已取消离开：返工/审核/训练输入仍保留在本页，请先保存再离开。");
          return false;
        }
      }
      if (aiHistoryRef.current.current.size > 0) {
        const bDiscard = await confirmation.request(
          "AI 草稿尚未持久化来源，离开会丢弃这些 AI 盒子。确定放弃并离开吗？",
        );
        if (!bDiscard) {
          setNote("已取消离开：AI 盒子仍保留在本页。");
          return false;
        }
      }
      return bLeave;
    });
    return () => setNavigationGuard(null);
  }, []);

  useEffect(() => {
    if ((!bAuxDirty && !bAiOverlay) || typeof window.addEventListener !== "function") return;
    const fnBeforeUnload = (evtUnload: BeforeUnloadEvent) => {
      evtUnload.preventDefault();
      evtUnload.returnValue = "";
    };
    window.addEventListener("beforeunload", fnBeforeUnload);
    return () => window.removeEventListener("beforeunload", fnBeforeUnload);
  }, [bAuxDirty, bAiOverlay]);

  // ---- 提交（§6：提交前必须等待最后一次保存确认）----
  // reviewContext 非空时用于审核修正提交（C-2：ADJUST/RELABEL 走 submit 的 review）。
  const runSubmit = useCallback(async (
    optReview?: { decision: "ADJUST" | "RELABEL"; adjust_basis?: "visual" | "evidence" | "other";
                  reason?: string; rule_ids?: string[]; qc_ref?: unknown },
  ) => {
    // 返回值即"是否已发布"：审核修正路径由 QcPanel 依据它决定要不要提示"已提交"
    // （校验失败只 setNote + return，面板却无条件宣称已提交）。
    if (!bHasLease || leaseToken === null) return false;
    // 同步置锁：防止同一事件循环内重复提交，并在整个提交/发布期间冻结
    // 所有编辑入口。锁用同步 ref，state 只驱动界面禁用与提示。
    if (submitLockRef.current) return false;
    // 导航冻结期间不得开启新提交：否则导航事务等待保存时又插入一次提交。
    // 提交在途由 submitLockRef 拦截（上一行），故此处只需拦导航过渡的冻结。
    if (isEditingFrozen()) return false;
    // 现有 draft PUT 没有 ai_sources：AI overlay 盒子不能当作普通人工事件进入正式
    // 提交/审核。来源写入 seam 落地前，先要求删除或等待。
    if (aiHistoryRef.current.current.size > 0) {
      setNote("AI 草稿尚未持久化来源（ai_sources/event_id），不能提交；请先删除 AI 盒子或等待 provenance 写入能力。");
      return false;
    }
    submitLockRef.current = true;
    setBSubmitting(true);
    // 把提交在途也纳入 navGuard 冻结来源，使"导航事务在途"与"提交在途"
    // 共用同一冻结判据与订阅通知（applyEvents 等的 isEditingFrozen() 会因此为真）。
    // 无论成功失败都在 finally 解冻。
    const releaseFrozen = lockEditingFrozen();
    // 捕获本次提交所属的编辑会话代际与令牌：每次 await 后校验，离开该会话的结果不得写回。
    const nGen = nEditGenRef.current;
    const strLease = leaseToken;
    try {
      // 捕获并校验待提交内容（此时内容已被锁冻结，不会与提交结果不一致）。
      const strValidation = validateEvents(events, durationUs);
      if (strValidation !== null) {
        setNote(`无法提交：${strValidation}`);
        return false;
      }
      // v2：结果必填（§11.1）；失败/部分成功必须给出失败原因（QC 规则 R18 前置）。
      const strEpisodeCheck = validateEpisodeRecord(episodeRecord, durationUs, { outcome: true });
      if (strEpisodeCheck !== null) {
        setNote(`无法提交：${strEpisodeCheck}`);
        return false;
      }
      if ((episodeRecord?.outcome === "failure" || episodeRecord?.outcome === "partial_success") &&
          (episodeRecord?.failures ?? []).length === 0) {
        setNote("无法提交：结果为失败/部分成功时必须至少记录一条失败原因（§6.3）。");
        return false;
      }
      if (optReview !== undefined && optReview.decision === "ADJUST" &&
          (optReview.adjust_basis === undefined || optReview.adjust_basis === null)) {
        setNote("无法提交：ADJUST 必须给出 adjust_basis（visual/evidence/other，§5）。");
        return false;
      }
      setSubmitState({ kind: "submitting" });
      setNote(null);
      try {
        // flush 会持续保存到本代际 pending 清空，期间编辑入口已被锁拦截，
        // 因此提交的 revision 精确对应冻结的内容。
        let nRevision = await saver.flush();
        // 异步返回后校验代际：期间切换了 episode/版本则丢弃结果。
        if (nGen !== nEditGenRef.current) return false;
        const fnSaveAiReasons = async (
          vEventIds: readonly string[],
          strContext?: string,
        ): Promise<boolean> => {
          const jsReasons: Record<string, string> = {};
          for (const strEventId of vEventIds) {
            const optEvent = events.find((event) => event.event_id === strEventId);
            if (optEvent === undefined) continue;
            const strLabel = optEvent.label_name ?? optEvent.label_id ?? strEventId;
            const strReason = promptAiEditReason(strLabel, strContext);
            if (strReason === null) {
              setNote("已取消提交：AI 来源事件未经确认。草稿保留，不会自动提交。");
              setSubmitState({ kind: "idle" });
              return false;
            }
            jsReasons[strEventId] = strReason;
          }
          if (Object.keys(jsReasons).length === 0) return false;
          try {
            const jsReasonSaved = await api.saveAnnotationDraft(
              packageId, episode, strLease, nRevision, events, episodeRecord, jsReasons);
            if (nGen !== nEditGenRef.current) return false;
            nRevision = jsReasonSaved.draft_revision;
            saver.reset(nRevision);
            fnTrackAiProvenance(jsReasonSaved);
            const vStillRequired = (jsReasonSaved.review_required_event_ids ?? []).filter(
              (strId) => events.some((event) => event.event_id === strId));
            if (vStillRequired.length > 0) {
              setNote("提交被拒：仍有 AI 来源事件缺少有效的修改理由，草稿已保留。");
              setSubmitState({ kind: "idle" });
              return false;
            }
            return true;
          } catch (errReason) {
            if (nGen !== nEditGenRef.current) return false;
            if (errReason instanceof SpApiError &&
                (errReason.code === "lease_conflict" || errReason.code === "draft_conflict")) {
              const strReason = errReason.code === "lease_conflict"
                ? `编辑权已失效（租约过期或被接管）：${errReason.message}。请重新领取该 episode。`
                : `草稿修订号冲突：${errReason.message}。请重新领取该 episode。`;
              clearLeaseRef.current(strReason);
            }
            throw errReason;
          }
        };
        // 服务端在每次 PUT 返回当前修订仍缺人工理由的 AI 来源事件。只在明确提交时
        // 收集理由：为每个 review_required 事件填一条有界 UTF-8 理由。
        const vReviewRequired = reviewRequiredRef.current.filter((strId) =>
          events.some((event) => event.event_id === strId));
        if (vReviewRequired.length > 0 && !(await fnSaveAiReasons(vReviewRequired))) {
          return false;
        }
        let res;
        try {
          res = await api.submitAnnotation(
            packageId, episode, strLease, nRevision, basePublishedVersion,
            undefined, optReview as never,
          );
        } catch (submitError) {
          if (!(submitError instanceof SpApiError) || submitError.code !== "ai_stale" ||
              submitError.message !== "标签 revision 已变化") {
            throw submitError;
          }
          const setEventIds = new Set(events.map((event) => event.event_id));
          const vStaleSourceIds = [...new Set(aiSourcesRef.current
            .filter((source) => source.state !== "REMOVED" && setEventIds.has(source.event_id))
            .map((source) => source.event_id))];
          if (vStaleSourceIds.length === 0) throw submitError;
          const strContext = "项目标签集修订号已变化。请核对该 AI 来源事件仍符合当前标签含义并说明确认理由";
          if (!(await fnSaveAiReasons(vStaleSourceIds, strContext))) return false;
          if (nGen !== nEditGenRef.current) return false;
          res = await api.submitAnnotation(
            packageId, episode, strLease, nRevision, basePublishedVersion,
            undefined, optReview as never,
          );
        }
        if (nGen !== nEditGenRef.current) return false;
        if (res.workflow) quality.accept(res.workflow);
        void quality.refresh();
        setSubmitState({ kind: "published", version: res.version });
        publishedRef.current = true;
        clearLease();
        setBasePublishedVersion(res.version);
        setNote(res.workflow ? `已提交 · 第${res.workflow.round}轮自动检查排队中；完成后仍需人工确认。` : `已发布为源包 v${res.version}。`);
        return true;
      } catch (e) {
        // 失败：保留本地内容（既不清事件也不清 episode 记录）。若会话已切换则不写状态。
        if (nGen !== nEditGenRef.current) return false;
        if (e instanceof SpApiError && e.code === "episode_conflict") {
          const cur = (e.details?.current ?? {}) as { latest_version?: number };
          setSubmitState({
            kind: "conflict",
            message: e.message,
            currentVersion: cur.latest_version,
          });
          setNote("该 episode 的发布版本已变化：草稿已保留，请重新领取后再提交（§5）。");
        } else if (e instanceof SpApiError && e.code === "label_conflict") {
          setNote(`提交被拒：${e.message}。请重新选择标签后保存草稿再提交（§4.1）。`);
          setSubmitState({ kind: "idle" });
        } else if (e instanceof SpApiError && e.code === "label_not_promoted") {
          // 片段标签尚未提升为项目标签：这是可操作状态，不折进通用“提交失败”。
          const vEventIds = labelNotPromotedEventIds(e, events);
          const strIds = vEventIds.length > 0 ? vEventIds.join("、") : "（服务端未列出事件）";
          setSubmitState({
            kind: "label_not_promoted",
            message: e.message,
            eventIds: vEventIds,
          });
          setNote(
            `提交被拒：${vEventIds.length} 个片段还没有对应的项目标签（label_not_promoted）：${strIds}。` +
            `请先提升这些片段的标签再提交。`,
          );
        } else if (e instanceof SpApiError && e.code === "qc_stale") {
          setNote("提交被拒：QC 依据的标注已变化（qc_stale）。草稿已保留，请刷新 QC 后重试（§5）。");
          setSubmitState({ kind: "idle" });
        } else if (e instanceof SpApiError && e.code === "invalid_review") {
          setNote(`提交被拒：${e.message}（invalid_review，§5）。`);
          setSubmitState({ kind: "idle" });
        } else {
          setNote(`提交失败：${e instanceof Error ? e.message : String(e)}`);
          setSubmitState({ kind: "idle" });
        }
        return false;
      }
    } finally {
      // 成功与失败都释放冻结与提交锁，否则页面永久冻结。
      // - 失败后能否继续编辑由 bHasLease 决定：租约仍在（网络/标签冲突）则恢复编辑且
      //   本地内容保留；租约随失败失效（如 draft_conflict 清空令牌）则编辑继续被拦。
      // - 会话已切换则不复位锁与 state，避免影响新会话。
      releaseFrozen();
      if (nGen === nEditGenRef.current) {
        submitLockRef.current = false;
        setBSubmitting(false);
      }
    }
  }, [api, basePublishedVersion, bHasLease, durationUs, episode, episodeRecord, events,
      fnTrackAiProvenance, leaseToken, packageId, saver]);

  // 提交入口：把在途提交 Promise 暴露给导航守卫（submitPromiseRef），守卫 flush 前
  // 先 await 它，保证提交完成前不卸载页面、不释放租约。Promise 在同一 tick 内同步
  // 登记，守卫随后触发的导航一定等得到它；提交结束或被拒后清空。
  // AI overlay 不能进入正式审核：与提交一样，来源写入 seam 落地前先要求删除。
  const doReviewSafe = useCallback(async (
    jsReview: Parameters<typeof doReview>[0],
  ) => {
    if (aiHistoryRef.current.current.size > 0) {
      setNote("AI 草稿尚未持久化来源（ai_sources/event_id），不能提交审核；请先删除 AI 盒子或等待 provenance 写入能力。");
      return;
    }
    return doReview(jsReview);
  }, [doReview, setNote]);

  const doSubmit = useCallback(async (
    optReview?: { decision: "ADJUST" | "RELABEL"; adjust_basis?: "visual" | "evidence" | "other";
                  reason?: string; rule_ids?: string[]; qc_ref?: unknown },
  ) => {
    const p = runSubmit(optReview);
    submitPromiseRef.current = p;
    try {
      return await p;
    } finally {
      if (submitPromiseRef.current === p) submitPromiseRef.current = null;
    }
  }, [runSubmit]);

  /**
   * 把片段标签提升为项目标签并回绑事件（工作台绑定入口）。
   *
   * 先 flush 未保存草稿，再用最新草稿修订号做 CAS；标签创建/复用与回绑结果原样返回，
   * 页面可据此展示“标签已创建但回绑失败”，且重试不会重复创建标签。
   */
  const promoteClipLabelForEpisode = useCallback(async (jsInput: {
    eventIds: readonly string[];
    name: string;
    color?: string;
    aiEditReason?: string;
  }): Promise<PromoteClipLabelResult> => {
    const vEventIds = [...jsInput.eventIds];
    const fail = (strError: string, strCode: string | null = null): PromoteClipLabelResult => ({
      ok: false, stage: "label", bLabelCreated: false, error: strError, code: strCode,
      eventIds: vEventIds,
    });
    if (!bHasLease || leaseToken === null) return fail("当前没有 episode 编辑租约", "lease_conflict");
    if (bBlockedFromEditing()) return fail("当前正在提交或导航，暂不能提升片段标签");
    if (aiHistoryRef.current.current.size > 0) {
      return fail("AI 草稿尚未持久化来源，不能提升片段标签；请先等服务端导入或删除 AI 盒子。");
    }
    let nRevision = saver.revision;
    if (saver.hasPending) {
      try {
        nRevision = await saver.flush();
      } catch (err) {
        return fail(
          `草稿保存失败：${err instanceof Error ? err.message : String(err)}`,
          err instanceof SpApiError ? err.code : null,
        );
      }
    }
    const jsResult = await promoteClipLabel({
      api,
      packageId,
      episode,
      leaseToken,
      expectedRevision: nRevision,
      events: eventsRef.current,
      episodeRecord,
      eventIds: vEventIds,
      name: jsInput.name,
      color: jsInput.color,
      aiSources: aiSourcesRef.current,
      aiEditReason: jsInput.aiEditReason,
      onLabelsChanged: applyLabelSet,
    });
    if (jsResult.ok) {
      setEvents(jsResult.events);
      resetSaver(jsResult.draftRevision, null);
      setNLocalEditGeneration((n) => n + 1);
      fnSyncAiOverlayIds(jsResult.events);
      setNote(`已提升片段标签「${jsResult.label.name}」并保存草稿。`);
    } else if (jsResult.stage === "label") {
      setNote(`提升片段标签失败：${jsResult.error}`);
    } else {
      setNote(
        `标签「${jsResult.label.name}」已就绪，但回绑事件保存失败：${jsResult.error}。` +
        `可以直接重试；已创建的标签会被复用，不会重复创建。`,
      );
    }
    return jsResult;
  }, [api, applyLabelSet, bBlockedFromEditing, bHasLease, episode, episodeRecord,
      fnSyncAiOverlayIds, leaseToken, packageId, resetSaver, saver, setNote]);


  // ---- 准备 ----
  const doPrepare = useCallback(async () => {
    setBusy(true);
    setNote(null);
    try {
      await api.prepareAnnotation(packageId, version);
      await loadStatus();
    } catch (e) {
      setNote(`准备失败：${e instanceof Error ? e.message : String(e)}`);
    } finally {
      setBusy(false);
    }
  }, [api, loadStatus, packageId, version]);

  const selected = events.find((ev) => ev.event_id === selectedId) ?? null;

  const updateSelected = useCallback(
    (patch: Partial<AnnotationEvent>) => {
      if (selectedId === null) return;
      applyEvents(events.map((ev) => (ev.event_id === selectedId ? { ...ev, ...patch } : ev)));
    },
    [applyEvents, events, selectedId],
  );

  // 相机视频源（§5 媒体接口；URL 不放会话值）。
  // 索引的 cameras 映射是"相机名 → 预览包内相对路径"；媒体接口的 {camera} 段取
  // 该映射的键（相机名），服务端据此在索引里定位条目，不接受任意路径。
  const feeds: CameraFeed[] = useMemo(() => {
    const strPreview = status?.preparation?.preview_package_id ?? "";
    const nPreviewVersion = status?.preparation?.preview_version ?? 0;
    if (!meta || !strPreview || nPreviewVersion <= 0) return [];
    return meta.camera_names.map((strCamera) => {
      // 用该路自己的可播放时长（缺帧相机短于 episode 时长），缺省回退 episode 时长。
      const nCameraUs = meta.camera_durations_us[strCamera];
      return {
        key: strCamera,
        name: strCamera,
        url: api.annotationMediaUrl(strPreview, nPreviewVersion, episode, strCamera, strProjectId),
        availableUs: nCameraUs && nCameraUs > 0 ? nCameraUs : durationUs,
      };
    });
  }, [api, durationUs, episode, meta, strProjectId,
      status?.preparation?.preview_package_id,
      status?.preparation?.preview_version]);

  useEffect(() => {
    if (feeds.length > 0 && (focusedKey === "" || !feeds.some((f) => f.key === focusedKey))) {
      setFocusedKey(feeds[0].key);
    }
  }, [feeds, focusedKey]);

  // ---- 渲染 ----
  const strSaveLabel = describeSave(saver.state, saver.savedAt, readOnlyReason, bHasLease);
  // 界面可编辑判断：提交中（bSubmitting）或 navGuard 冻结（bNavFrozen）时冻结所有
  // 编辑控件。与 bBlockedFromEditing 互补：state 负责即时禁用视觉，同步判据负责拦截
  // 同一 tick 内的调用。
  const bUiEditable = bEditable && !bSubmitting && !bNavFrozen;

  const ai = useAiAnnotationRun({
    api,
    context: {
      projectId: strProjectId,
      packageId,
      version,
      sourceVersion: status?.source_version ?? version,
      episode,
      durationUs,
      labels,
      events,
      leaseToken,
      bHasLease,
      bEditable: bEditable && !bSubmitting && !bNavFrozen,
      localEditGeneration: nLocalEditGeneration,
      basePublishedVersion,
    },
    fnApplyOverlay: applyAiOverlay,
    fnServerImport: importAiOnServer,
    fnNotify: setNote,
  });
  aiResetRef.current = ai.reset;
  aiNoteRemovedRef.current = ai.noteOverlayRemoved;

  return {
    quality,
    leaseToken,
    clearLease,
    session,
    status,
    error,
    note,
    setNote,
    busy,
    episodes,
    labels,
    labelRevision,
    events,
    episodeRecord,
    selectedId,
    setSelectedId,
    draftKind,
    setDraftKind,
    playhead,
    setCurrentUs,
    confirmation,
    playing,
    setPlaying,
    focusedKey,
    setFocusedKey,
    leaseExpiresAt,
    readOnlyReason,
    renewIntervalMs,
    bExactLease,
    optLeaseRemainSec,
    leaseWarning,
    holder,
    undoDepth,
    redoDepth,
    submitState,
    gesturePushedRef,
    bSubmitting,
    bNavFrozen,
    canEdit,
    bHasLease,
    bReady,
    frames,
    durationUs,
    saver,
    applyEvents,
    updateEpisode,
    undo,
    redo,
    cameraRef,
    seekTo,
    doClaim,
    doReview: doReviewSafe,
    doSubmit,
    promoteClipLabel: promoteClipLabelForEpisode,
    doPrepare,
    saveLabels,
    selected,
    updateSelected,
    feeds,
    strSaveLabel,
    bUiEditable,
    setAuxDirty,
    readError: strReadError,
    ai,
  };
}
