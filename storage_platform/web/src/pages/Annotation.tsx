/**
 * 事件标注工作台页：三路相机、时间轴、事件检查器、结果表单与 QC 面板的编排。
 *
 * 约束：
 * - 播放头由子组件订阅；页面其余状态变化时保持子组件 props 稳定，否则 QcPanel、时间轴
 *   与相机网格上的 memo 失效，播放期间持续重渲染。
 * - 进入工作台即自动领取编辑租约，每个 episode 只尝试一次；被他人持有时显示持有人，
 *   不自动抢锁。
 * - 写操作一律经 canEdit / bUiEditable 校验；提交前用阻断式模态展示将被冻结的内容。
 * - 帮助面板列出的键位必须与已实现的键盘行为一致，不列未实现的。
 * - 横幅同屏最多 3 条：确认条常显，告警只显示优先级最高一条，状态类合并为一条。
 */

import { WorkflowEpisodePanel } from "../quality/WorkflowEpisodePanel";
import { useCallback, useEffect, useMemo, useRef, useState } from "react";

import { AiAnnotationPanel } from "../ai/AiAnnotationPanel";

import { useAnnotationWorkspace } from "./annotation/useAnnotationWorkspace";
import { PlaybackCameras, PlaybackTimeline } from "../annotation/PlaybackViews";
import { QcPanel } from "../annotation/QcPanel";
import { EpisodeResultForm } from "../annotation/AnnotationForms";
import {
  createIntervalEvent,
  createPointEvent,
  formatUs,
  kMaxEvents,
  kMaxNoteBytes,
  kOutcomeText,
  nearestFrameIndex,
  noteBytes,
  resolveCreationLabel,
} from "../annotation/model";
import { usePopoverA11y } from "../components/usePopoverA11y";
import { useModalA11y } from "../components/useModalA11y";
import type { ApiClient } from "../api/client";

/**
 * 渲染标注工作台。
 *
 * Props 要点：
 * - `api`：业务客户端。
 * - `packageId`、`version`、`episode`：当前编辑目标；三者变化会清空待定选区。
 * - `onBack`：返回标注列表。
 * - `onEpisodeChange`：切换集号；工作台据此重置播放头与租约状态。
 */
export function AnnotationPage({
  api,
  packageId,
  version,
  episode,
  onBack,
  onEpisodeChange,
}: {
  api: ApiClient;
  packageId: string;
  version: number;
  episode: number;
  onBack: () => void;
  onEpisodeChange: (nEpisode: number) => void;
}) {
  const {
    quality, leaseToken, clearLease,
    status,
    error,
    note,
    setNote,
    busy,
    episodes,
    labels,
    events,
    episodeRecord,
    selectedId,
    setSelectedId,
    draftKind,
    setDraftKind,
    playhead,
    confirmation,
    setCurrentUs,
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
    doReview,
    promoteClipLabel,
    doSubmit,
    doPrepare,
    selected,
    updateSelected,
    feeds,
    strSaveLabel,
    bUiEditable,
    setAuxDirty,
    readError,
    ai,
  } = useAnnotationWorkspace({ api, packageId, version, episode, onBack, onEpisodeChange });

  // ---- 稳定化传给子组件的引用（§7）----
  //
  // - 播放头由子组件订阅；页面其余状态变化时仍需保持子组件 props 稳定。
  // - 引用不稳定会让 QcPanel、时间轴与相机网格的 memo 失效，播放期间持续重渲染。
  const optReview = useMemo(
    () => ({
      bHasLease,
      onReview: doReview,
      onSubmitReview: (js: Parameters<typeof doSubmit>[0]) => doSubmit(js),
    }),
    [bHasLease, doReview, doSubmit],
  );
  // QC 面板：审核模式置顶（决策优先），标注模式保持在检查器/表单之后。
  const elQcPanel = quality.bEnabled && quality.jsFlow ? <WorkflowEpisodePanel api={api} flow={quality.jsFlow} leaseToken={leaseToken} onChanged={(jsNext) => { quality.accept(jsNext); void quality.refresh(); }} onRelease={clearLease} onSaveDraft={() => saver.flush()} onJump={seekTo} currentEvents={events} currentEpisode={episodeRecord} onUnsavedChange={setAuxDirty} /> : quality.bEnabled === false ? (
    <QcPanel
      api={api}
      sourcePackageId={packageId}
      sourceVersion={version}
      episode={episode}
      onJump={seekTo}
      optReview={optReview}
    />
  ) : <p role="status">{quality.strError ?? "正在读取质检状态…"}</p>;
  // AI 标注只是底部工具栏里的一个按钮 + 一行紧凑状态：capability 默认关闭时保持隐藏，
  // 不伪造 ready；状态行随按钮一起进 `.wb-tools`，不再占用时间轴上方的整块面板。
  const elAiPanel = (ai.bFeatureAvailable || ai.hasOverlay) ? (
    <AiAnnotationPanel
      lifecycle={ai.lifecycle}
      readiness={ai.readiness}
      onAuthorizeRun={ai.authorizeRun}
    />
  ) : null;
  const fnAutoplayBlocked = useCallback(
    (strMessage: string) => setNote(strMessage),
    [setNote],
  );
  const fnGestureStart = useCallback(() => {
    gesturePushedRef.current = false;
  }, [gesturePushedRef]);
  // 失败时刻"取播放头"按钮的读取器：playhead 每 episode 一个实例，回调保持稳定
  //（EpisodeResultForm 有 memo，内联函数会让它每次渲染都失效）。
  const fnCurrentUs = useCallback(() => playhead.getSnapshot(), [playhead]);

  // 选中事件时把画面带到事件起点，并停止播放：否则检查器显示的时间与画面无关。
  const fnRevealEvent = useCallback((us: number) => {
    cameraRef.current?.showPaused(us);
    setCurrentUs(us);
  }, [setCurrentUs]);

  // 多个启用标签时由操作员选定"新建事件用哪个标签"；单标签项目不需要选。
  const [armedLabelId, setArmedLabelId] = useState<string | null>(null);

  // 标签数据仍驱动事件条颜色、名称与 AI 校验；工作台不再提供标签预设的增删改
  // （预设由管理员维护），这里只读"当前启用了哪些"。
  const vActiveLabels = useMemo(
    () => labels.filter((label) => label.active && label.label_id),
    [labels],
  );

  // 新建事件用的标签：唯一解析入口是 model 的 resolveCreationLabel。
  // - 只有一个启用标签：直接用它，操作员不必先选（常见项目就是单标签）。
  // - 多个启用标签：用工具栏选择器里选中的那个；没选时不猜，拖出来的选区走待定路径。
  // - 没有启用标签：解析失败，界面给一条可执行的说明而不是一个点不动的控件。
  const jsCreateLabel = useMemo(
    () => resolveCreationLabel(labels, armedLabelId),
    [labels, armedLabelId],
  );
  const strCreateLabelId = jsCreateLabel.kind === "ok" ? jsCreateLabel.labelId : null;

  // 事件条弹出菜单（多个启用标签时才出现）：就地改标签，走同一撤销栈/自动保存链路。
  const changeEventLabel = useCallback(
    (strEventId: string, strLabelId: string) => {
      if (strLabelId === "") return;
      applyEvents(
        events.map((ev) => (ev.event_id === strEventId ? { ...ev, label_id: strLabelId } : ev)),
      );
    },
    [events, applyEvents],
  );
  // 发布审核单：提交前展示将被冻结的 episode/事件/结果，避免一键误发。
  const [bReviewOpen, setBReviewOpen] = useState(false);
  const refPrecheck = useRef<HTMLDetailsElement>(null);
  const refReview = useRef<HTMLDivElement>(null);
  const [strPackageName, setStrPackageName] = useState("");
  const optOutcome = episodeRecord?.outcome ?? null;
  const bOutcomeMissing = optOutcome === null;
  const strOutcome = optOutcome === null
    ? "未选择（提交前必须填写）"
    : kOutcomeText[optOutcome];
  const strOutcomeShort = bOutcomeMissing ? "未选择" : strOutcome;
  const vLabelCounts = useMemo(() => {
    const map = new Map<string, { strName: string; nCount: number }>();
    for (const ev of events) {
      // 未提升的片段没有项目标签：单独归成一类，名称写明它仍是片段标签。
      const strKey = ev.label_id ?? "";
      const label = strKey === ""
        ? undefined
        : labels.find((item) => item.label_id === strKey);
      const strName = label?.name ?? (strKey === "" ? "未提升（片段标签）" : "未命名");
      const cur = map.get(strKey);
      if (cur === undefined) map.set(strKey, { strName, nCount: 1 });
      else cur.nCount += 1;
    }
    return [...map.values()];
  }, [events, labels]);
  const nTargetVersion = (status?.latest_version ?? version) + 1;

  // 发布审核是阻断式模态：Tab 必须圈定在弹层内，避免键盘用户在确认前跑到时间轴继续编辑。
  useModalA11y({
    bOpen: bReviewOpen,
    refPanel: refReview,
    fnClose: () => setBReviewOpen(false),
  });

  // 顶部标题优先显示数据集名称：包 ID 是运维标识，不是操作员认识这份数据的方式。
  useEffect(() => {
    // 组件契约测试用最小 api mock（没有列表方法）：名称是增强信息，缺了退回“未命名数据集”。
    if (typeof api.listPackages !== "function") return;
    let bAlive = true;
    void api.listPackages({ limit: 200 }).then((page) => {
      if (!bAlive) return;
      const item = page.items.find((pkg) => pkg.package_id === packageId);
      setStrPackageName(item?.name?.trim() ?? "");
    }).catch(() => { /* 名称拿不到时退回“数据包 + 版本”，不阻塞标注 */ });
    return () => { bAlive = false; };
  }, [api, packageId]);

  const [pendingSelection, setPendingSelection] = useState<
    { kind: "interval" | "point"; startUs: number; endUs: number } | null
  >(null);
  useEffect(() => {
    setPendingSelection(null);
  }, [packageId, version, episode]);

  const createFromPending = useCallback(
    (strLabelId: string) => {
      if (pendingSelection === null) return;
      // 空字符串表示不绑定项目标签：片段的标签就是它自己的 note，提交前再提升。
      const optLabelId = strLabelId === "" ? undefined : strLabelId;
      const jsCreated = pendingSelection.kind === "point"
        ? createPointEvent(frames, pendingSelection.endUs, labels, optLabelId)
        : createIntervalEvent(
            frames, pendingSelection.startUs, pendingSelection.endUs, labels, optLabelId);
      if (!jsCreated.ok) {
        setStrArmedNotice(jsCreated.error);
        return;
      }
      applyEvents([...events, jsCreated.event]);
      setSelectedId(jsCreated.event.event_id);
      setArmedLabelId(optLabelId ?? null);
      setPendingSelection(null);
    },
    [pendingSelection, frames, events, labels, applyEvents, setSelectedId],
  );

  // 所选标签失效（被停用或删除）时自动清空并给出可见提示：静默置 null 会让下一次
  // 拖拽落空，用户不知道原因。
  const [strArmedNotice, setStrArmedNotice] = useState<string | null>(null);
  useEffect(() => {
    if (armedLabelId === null) return;
    if (!labels.some((label) => label.label_id === armedLabelId && label.active)) {
      setArmedLabelId(null);
      setStrArmedNotice("所选标签已停用，已取消选择。");
    }
  }, [labels, armedLabelId]);
  // 提示短暂停留后自动消失（不永久占位）。
  useEffect(() => {
    if (strArmedNotice === null) return;
    const nT = window.setTimeout(() => setStrArmedNotice(null), 4000);
    return () => window.clearTimeout(nT);
  }, [strArmedNotice]);

  // 时间轴交回待定选区：没有启用标签时无处可选，直接创建不绑定项目标签的片段，
  // 避免出现点不动的死控件（片段标签就是它自己的 note，提交前再提升）。
  const fnPendingSelection = useCallback(
    (jsSel: { kind: "interval" | "point"; startUs: number; endUs: number } | null) => {
      if (jsSel === null) {
        setPendingSelection(null);
        return;
      }
      if (vActiveLabels.length > 0) {
        setPendingSelection(jsSel);
        return;
      }
      const jsCreated = jsSel.kind === "point"
        ? createPointEvent(frames, jsSel.endUs, labels, undefined)
        : createIntervalEvent(frames, jsSel.startUs, jsSel.endUs, labels, undefined);
      if (!jsCreated.ok) {
        setStrArmedNotice(jsCreated.error);
        return;
      }
      applyEvents([...events, jsCreated.event]);
      setSelectedId(jsCreated.event.event_id);
    },
    [vActiveLabels.length, frames, labels, events, applyEvents, setSelectedId],
  );

  // —— 片段标签提升为项目标签（客户端编排，标签已建但改绑失败时必须如实显示）——
  const [promoteState, setPromoteState] = useState<
    | { kind: "idle" }
    | { kind: "busy" }
    | { kind: "partial"; strLabelName: string; vEventIds: string[] }
  >({ kind: "idle" });
  const jsSelectedEvent = useMemo(
    () => events.find((ev) => ev.event_id === selectedId) ?? null,
    [events, selectedId],
  );
  const bSelectedUnpromoted = jsSelectedEvent !== null
    && (jsSelectedEvent.label_id === undefined || jsSelectedEvent.label_id === "")
    && (jsSelectedEvent.note ?? "").trim() !== "";
  const fnPromoteEvents = useCallback(async (vEventIds: readonly string[]) => {
    setPromoteState({ kind: "busy" });
    for (const strEventId of vEventIds) {
      const ev = events.find((item) => item.event_id === strEventId);
      const strName = (ev?.note ?? "").trim();
      if (ev === undefined || strName === "") continue;
      const jsResult = await promoteClipLabel({ eventIds: [strEventId], name: strName });
      if (!jsResult.ok && jsResult.stage === "rebind") {
        // 标签已就绪但草稿没保存成功：保留可重试状态，绝不显示成成功。
        setPromoteState({
          kind: "partial",
          strLabelName: jsResult.label.name,
          vEventIds: [...vEventIds],
        });
        return;
      }
    }
    setPromoteState({ kind: "idle" });
  }, [events, promoteClipLabel]);

  // 快捷键帮助面板：? 呼出。
  const [bHelpOpen, setBHelpOpen] = useState(false);
  const helpRef = useRef<HTMLDivElement | null>(null);
  const helpBtnRef = useRef<HTMLButtonElement | null>(null);
  usePopoverA11y({
    bOpen: bHelpOpen,
    refPanel: helpRef,
    refTrigger: helpBtnRef,
    fnClose: () => setBHelpOpen(false),
  });
  // 首次进入工作台的一次性提示（coach mark）：快捷键系统的可发现性入口。
  // 点“知道了”或直接按过 ? 即写 localStorage，此后不再提示。
  const [bCoach, setBCoach] = useState(() => {
    try { return localStorage.getItem("sp.wb.coach-hint") !== "1"; } catch { return false; }
  });
  const fnDismissCoach = useCallback(() => {
    setBCoach(false);
    try { localStorage.setItem("sp.wb.coach-hint", "1"); } catch { /* 隐私模式禁存储：下次再提示 */ }
  }, []);
  // ? 键（Shift+/）呼出帮助；输入框/下拉/内容编辑内不触发。首次使用即视为
  // 已发现快捷键系统，记掉 coach mark。
  useEffect(() => {
    const fnKey = (e: KeyboardEvent) => {
      if (e.key !== "?") return;
      const elTarget = e.target as HTMLElement | null;
      if (elTarget !== null) {
        const strTag = elTarget.tagName;
        if (strTag === "INPUT" || strTag === "TEXTAREA" || strTag === "SELECT"
            || elTarget.isContentEditable) return;
      }
      e.preventDefault();
      setBHelpOpen((v) => !v);
      fnDismissCoach();
    };
    window.addEventListener("keydown", fnKey);
    return () => window.removeEventListener("keydown", fnKey);
  }, [fnDismissCoach]);

  // 进入工作台即领取编辑租约（写权限在账号创建时已分配）：租约只解决并发编辑，
  // 不该让用户先点一次"领取编辑权"。每个 episode 只自动尝试一次；被他人持有时
  // 显示持有人并提供手动按钮，不自动抢锁。
  const autoClaimKeyRef = useRef<string | null>(null);
  useEffect(() => {
    if (!bReady || !canEdit || status?.enabled !== true) return;
    if (bHasLease || busy || holder !== null) return;
    if (bSubmitting || bNavFrozen) return;
    const strKey = `${packageId}/${version}/${episode}`;
    if (autoClaimKeyRef.current === strKey) return;
    autoClaimKeyRef.current = strKey;
    void doClaim();
  }, [bReady, canEdit, status?.enabled, bHasLease, busy, holder, bSubmitting, bNavFrozen,
      packageId, version, episode, doClaim]);

  // 备注超字节上限的行内错误：用 aria-describedby 与 textarea 关联（§9）。
  const bNoteTooLong = selected !== null && noteBytes(selected.note) > kMaxNoteBytes;

  return (
    <div className="workbench">
      {/* 页面主标题（语义层级从 h1 起）。视觉隐藏：工作台顶部条已有返回/Episode/
          保存胶囊等信息，再插一个可见大标题会改变现有视觉设计。 */}
      <h1 className="visually-hidden">
        事件标注工作台 · {strPackageName || "未命名数据集"} · Episode #{episode} · {frames.length} 帧
      </h1>
      {/* 操作区不再占用整行顶栏：Episode 选择、保存状态、租约与提交挪到右栏，
          把纵向空间全部让给左侧三路视频。 */}
      {/* 错误类用 role="alert"（隐含 aria-live=assertive，立即打断播报）；
          信息类用 role="status" + aria-live="polite"（等当前朗读结束后再说）。 */}
      {confirmation.message !== null && (
        <div className="banner wb-banner" role="alertdialog" aria-modal="false"
             aria-labelledby="wb-confirm-message" onKeyDown={(e) => {
               if (e.key === "Escape") confirmation.resolve(false);
             }}>
          <p id="wb-confirm-message">{confirmation.message}</p>
          <button autoFocus onClick={() => confirmation.resolve(false)}>保留草稿</button>
          <button onClick={() => confirmation.resolve(true)}>放弃修改并继续</button>
        </div>
      )}
      {/* 横幅分级：确认条永远显示（它在等一个决定）；告警类同屏只显示优先级最高一条，
          其余收进“另有 N 条告警”；状态类合并为一条。同屏最多 3 条。 */}
      {(() => {
        const jsUnpromotedSubmit =
          submitState.kind === "label_not_promoted" ? submitState : null;
        const vAlerts = [
          error ? { key: "error", node: <p key="error" className="error wb-banner" role="alert">{error}</p> } : null,
          jsUnpromotedSubmit !== null
            ? { key: "unpromoted", node: (
                <p key="unpromoted" className="error wb-banner" role="alert">
                  {jsUnpromotedSubmit.message}
                  <button
                    type="button"
                    disabled={!bUiEditable || promoteState.kind === "busy"}
                    onClick={() => { void fnPromoteEvents(jsUnpromotedSubmit.eventIds); }}
                  >
                    提升这 {jsUnpromotedSubmit.eventIds.length} 个片段
                  </button>
                </p>
              ) }
            : null,
          submitState.kind === "conflict"
            ? { key: "conflict", node: (
                <p key="conflict" className="banner wb-banner" role="alert">
                  提交冲突：{submitState.message}
                  {submitState.currentVersion !== undefined &&
                    `（当前发布头 v${submitState.currentVersion}）`}
                  。草稿已保留，重新领取后可再次提交。
                </p>
              ) }
            : null,
          leaseWarning
            ? { key: "lease", node: <p key="lease" className="banner wb-banner" role="alert">{leaseWarning}</p> }
            : null,
        ].filter((item) => item !== null);
        // 状态类合并为一条：发布（含链接段）/只读原因/瞬态提示按优先级拼接。
        const vStatus = [
          submitState.kind === "published" ? (
            <span key="pub">
              已发布：v{submitState.version}。该 episode 的标注已保存为 JSONL，
              历史版本仍各自读取当时的内容。{" "}
              <a href={`#/package/${packageId}`}>查看数据包与版本时间线 →</a>
            </span>
          ) : null,
          readOnlyReason ? <span key="ro">{readOnlyReason}</span> : null,
          note ? <span key="note">{note}</span> : null,
        ].filter((item) => item !== null);
        return (
          <>
            {vAlerts.length > 0 && vAlerts[0].node}
            {vAlerts.length > 1 && (
              <details className="wb-banner">
                <summary>另有 {vAlerts.length - 1} 条告警</summary>
                {vAlerts.slice(1).map((item) => item.node)}
              </details>
            )}
            {vStatus.length > 0 && (
              <p className="banner wb-banner" role="status" aria-live="polite">
                {vStatus.map((seg, nIdx) => (nIdx > 0 ? <span key={nIdx}> · {seg}</span> : seg))}
              </p>
            )}
          </>
        );
      })()}

      {status !== null && !status.enabled && (
        <section className="card wb-gate">
          <h2>该数据集不支持事件标注</h2>
          <p className="muted">{status.reason ?? "服务端未给出可用原因。"}</p>
        </section>
      )}

      {readError && <p className="error wb-banner" role="alert">{readError}</p>}

      {quality.bEnabled === null && quality.strError && (
        <section className="card wb-gate" role="alert">
          <h2>质量服务不可用，编辑已锁定</h2>
          <p className="muted">
            当前 Web 需要 cv=7 及以上服务端提供质量能力接口。请确认所有节点已升级，
            或联系运维检查部署版本。
          </p>
          <p className="mono small">{quality.strError}</p>
          <button onClick={() => void quality.refresh()}>重试</button>
        </section>
      )}

      {status?.enabled && !bReady && (        <section className="card wb-gate">
          <h2>预览准备</h2>
          <p className="muted">
            状态：{status.preparation?.state ?? "UNPREPARED"}
            {typeof status.preparation?.progress === "number" &&
              status.preparation.progress > 0 &&
              ` · 进度 ${status.preparation.progress}%`}
          </p>
          {status.preparation?.error && (
            <p className="error" role="alert">{status.preparation.error}</p>
          )}
          <p className="muted">
            服务端用内置 lerobot-v3-preview 转换器生成预览包；完成前不能编辑。
          </p>
          <div className="row">
            <button
              className="primary"
              disabled={busy ||
                status.preparation?.state === "QUEUED" ||
                status.preparation?.state === "RUNNING"}
              onClick={() => void doPrepare()}
            >
              {status.preparation?.state === "FAILED" ? "重试准备" : "准备预览"}
            </button>
          </div>
        </section>
      )}

      {status?.enabled && bReady && (
        <>
        <h2 className="sr-only">标注工作区</h2>
        {ai.hasOverlay && (
          <p className="banner" role="status">
            AI 盒子当前是本地覆盖层：可编辑、撤销，但正式提交会被阻止。
          </p>
        )}
        <div className="wb-grid">
          <section className="wb-actions" aria-label="标注操作">
            <div className="wb-action-row">
              <button className="link" onClick={onBack}>
                ← 返回标注列表
              </button>
              <span className="wb-spacer" />
              <span className="muted small">
                <span className="wb-version">
                  {strPackageName ? `${strPackageName} · ` : ""}数据包 v{version}
                </span>
              </span>
            </div>
            <label className="wb-field">
              Episode
              <select
                value={String(episode)}
                onChange={(e) => onEpisodeChange(Number(e.target.value))}
                disabled={episodes.length === 0}
              >
                {episodes.length === 0 && <option value={String(episode)}>{episode}</option>}
                {episodes.map((e) => (
                  <option key={e.episode_index} value={e.episode_index}>
                    #{e.episode_index} · {e.frame_count} 帧 · {formatUs(e.duration_us)}
                  </option>
                ))}
              </select>
            </label>
            {/* 保存状态胶囊：读屏用户听不到颜色/图标变化，必须是活区才能播报
                “编辑中/保存中/已保存/保存失败”。胶囊常驻，符合 aria-live 区域先于内容存在的要求。 */}
            <div className="wb-action-row">
              <span
                className={"chip save-" + saver.state}
                title={saver.error ?? undefined}
                role="status"
                aria-live="polite"
              >
                {strSaveLabel}
              </span>
              {saver.state === "failed" && (
                <button onClick={saver.retry} title="网络恢复后重试保存；内容仍保留在内存中">
                  重试保存
                </button>
              )}
              {bHasLease && bExactLease && optLeaseRemainSec !== null && (
                <span className="muted small wb-lease"
                      title={`按服务端剩余租约减 RTT 估算（单调时钟）；每 ${Math.round(renewIntervalMs / 1000)}s 续租`}>
                  约剩 {optLeaseRemainSec}s
                </span>
              )}
              {bHasLease && !bExactLease && (
                <span className="muted small" title="旧服务端未提供剩余租约；固定 10s 续租，不显示精确剩余">
                  租约有效（旧服务端）
                </span>
              )}
              {!bHasLease && leaseExpiresAt !== null && (
                <span className="muted small" title="领取租约到期时间（服务端时钟）">
                  租约至 {leaseExpiresAt.slice(11, 19)}
                </span>
              )}
              {!canEdit && <span className="chip">只读（无项目写权限）</span>}
              {holder !== null && !bHasLease && (
                <span className="chip" title={holder.expires_at ?? undefined}>
                  当前持有者：{holder.display_name ?? "其他用户"}
                </span>
              )}
            </div>
            {!bHasLease && canEdit && (
              <button
                className="primary wb-submit"
                disabled={busy || !bReady || bSubmitting || bNavFrozen}
                onClick={() => void doClaim()}
              >
                {busy ? "领取中…" : "领取编辑权"}
              </button>
            )}
            {bHasLease && (
              <button
                className={"wb-submit" + (bOutcomeMissing ? "" : " primary")}
                onClick={() => setBReviewOpen(true)}
                disabled={submitState.kind === "submitting" || bSubmitting || ai.hasOverlay}
                title={ai.hasOverlay
                  ? "AI 草稿尚未持久化来源，不能提交；请先删除 AI 盒子"
                  : bOutcomeMissing ? "先填写结果后才能发布" : "打开发布审核单"}
              >
                {submitState.kind === "submitting" || bSubmitting ? "提交中…" : "提交质检"}
              </button>
            )}
          </section>

          <div className="wb-left">
            <PlaybackCameras
            ref={cameraRef}
            feeds={feeds}
            playhead={playhead}
            playing={playing}
            editable={bUiEditable}
            focusedKey={focusedKey}
            onFocus={setFocusedKey}
            // 主时钟回报当前播放头：只更新全局时钟，不反向重定位各路视频
            //（播放中由 CameraGrid 的 raf 主时钟驱动，重复写入会打架）。
            onSeek={setCurrentUs}
            onPlayingChange={setPlaying}
            onAutoplayBlocked={fnAutoplayBlocked}
          />

          <PlaybackTimeline
            events={events}
            labels={labels}
            durationUs={durationUs}
            frames={frames}
            playhead={playhead}
            editable={bUiEditable}
            selectedId={selectedId}
            draftKind={draftKind}
            onEventsChange={applyEvents}
            onSelect={setSelectedId}
            onSeek={seekTo}
            onGestureStart={fnGestureStart}
            onPendingSelection={fnPendingSelection}
            onLabelChange={changeEventLabel}
            onRevealEvent={fnRevealEvent}
            armedLabelId={strCreateLabelId ?? null}
          />

          {/* 拖出选区但还没选标签时的落点：选标签即创建，不丢用户刚选的时间范围。
              只在有启用标签时出现；一个都没有时工具栏已给出唯一一条说明。 */}
          {pendingSelection !== null && vActiveLabels.length > 0 && (
            <div className="wb-pending" role="status" aria-live="polite">
              <span>
                已选{pendingSelection.kind === "point" ? "时刻" : "区间"}{" "}
                <span className="mono">{formatUs(pendingSelection.startUs)}</span>
                {pendingSelection.kind === "interval" && (
                  <>
                    {" – "}
                    <span className="mono">{formatUs(pendingSelection.endUs)}</span>
                  </>
                )}
                ，选择标签创建事件：
              </span>
              <select
                defaultValue=""
                aria-label="选择标签创建事件"
                onChange={(e) => createFromPending(
                  e.target.value === "__none__" ? "" : e.target.value)}
              >
                <option value="" disabled>选择标签…</option>
                {vActiveLabels.map((l) => (
                  <option key={l.label_id} value={l.label_id ?? ""}>{l.name}</option>
                ))}
                <option value="__none__">不绑定项目标签（片段标签）</option>
              </select>
              <button type="button" onClick={() => setPendingSelection(null)}>取消选区</button>
            </div>
          )}

          <div className="wb-tools">
            <div className="seg" role="group" aria-label="新建手势">
              <button
                className={draftKind === "interval" ? "active" : ""}
                onClick={() => setDraftKind("interval")}
              >
                区间
              </button>
              <button
                className={draftKind === "point" ? "active" : ""}
                onClick={() => setDraftKind("point")}
              >
                瞬时
              </button>
            </div>
            <button onClick={undo} disabled={undoDepth === 0 || !bUiEditable}>
              撤销
            </button>
            <button onClick={redo} disabled={redoDepth === 0 || !bUiEditable}>
              重做
            </button>
            <button
              onClick={() => {
                if (selectedId === null) return;
                applyEvents(events.filter((ev) => ev.event_id !== selectedId));
                setSelectedId(null);
              }}
              disabled={selectedId === null || !bUiEditable}
            >
              删除
            </button>
            <span className="muted">
              {events.length} / {kMaxEvents} 事件
            </span>
            {/* 只有一个启用标签时不出现任何控件：新建事件直接用它。多个时才需要选。 */}
            {bUiEditable && vActiveLabels.length > 1 && (
              <label className="wb-field wb-create-label">
                新建用标签
                <select
                  value={armedLabelId ?? ""}
                  aria-label="新建事件使用的标签"
                  title="选定后，下一次拖拽/单击用该标签创建事件"
                  onChange={(e) => setArmedLabelId(e.target.value === "" ? null : e.target.value)}
                >
                  <option value="">选择标签…</option>
                  {vActiveLabels.map((l) => (
                    <option key={l.label_id} value={l.label_id ?? ""}>{l.name}</option>
                  ))}
                </select>
              </label>
            )}
            <button
              type="button"
              aria-label="把所选片段的标签提升为项目标签"
              title="所选片段还没有项目标签；提交前必须先提升"
              disabled={!bUiEditable || !bSelectedUnpromoted || promoteState.kind === "busy"}
              onClick={() => {
                if (selectedId === null) return;
                void fnPromoteEvents([selectedId]);
              }}
            >
              提升为项目标签
            </button>
            <button
              type="button"
              ref={helpBtnRef}
              className="kb-help-btn"
              aria-expanded={bHelpOpen}
              title="查看全部快捷键（按 ? 呼出）"
              onClick={() => setBHelpOpen(true)}
            >
              快捷键 <kbd>?</kbd>
            </button>
            {/* AI 标注紧跟帮助按钮，落在工具栏最右端：它是一次外发动作，不属于
                新建/编辑那组手势，键盘顺序上也是最后一个。 */}
            {elAiPanel}
          </div>
          {promoteState.kind === "partial" && (
            <p className="banner wb-banner" role="status">
              标签「{promoteState.strLabelName}」已就绪，但还有{" "}
              {promoteState.vEventIds.length} 个片段没有改绑成功；草稿未保存，提交仍会被拒绝。
              <button
                type="button"
                disabled={promoteState.kind !== "partial"}
                onClick={() => { void fnPromoteEvents(promoteState.vEventIds); }}
              >
                重试改绑
              </button>
            </p>
          )}
          {/* 没有启用标签：给一条可执行的说明，而不是一个点不动的选择器。 */}
          {bUiEditable && vActiveLabels.length === 0 && (
            <p className="wb-tools-notice" role="status">
              当前项目没有启用的标签，无法新建事件。请联系管理员在项目标签设置中启用至少一个标签。
            </p>
          )}
          {strArmedNotice !== null && (
            <p className="muted small" role="status">{strArmedNotice}</p>
          )}
          {bCoach && bUiEditable && (
            <p className="coach-hint" role="status">
              提示：按 <kbd>?</kbd> 或点「快捷键」查看全部快捷键；再次单击已选中的事件条可直接改文字。
              <button type="button" onClick={fnDismissCoach}>知道了</button>
            </p>
          )}
        </div>

        <aside className="wb-side" aria-label="标注侧栏">

          {selected !== null && (
            <div className="wb-inspector wb-selected" aria-label="事件检查器">
              <h3>事件检查器</h3>
              <p className="muted mono">
                {formatUs(selected.start_us)}
                {selected.kind === "point" ? "（瞬时）" : ` – ${formatUs(selected.end_us)}`}
                {" · "}
                帧 #{nearestFrameIndex(frames, selected.start_us)}
              </p>
              <label>
                标签
                <select
                  value={selected.label_id ?? ""}
                  disabled={!bUiEditable}
                  onChange={(e) => updateSelected({
                    label_id: e.target.value === "" ? undefined : e.target.value,
                  })}
                >
                  <option value="">（不绑定项目标签：片段标签）</option>
                  {labels
                    .filter((l) => l.active || l.label_id === selected.label_id)
                    .map((l) => (
                      <option key={l.label_id ?? l.name} value={l.label_id ?? ""}>
                        {l.name}
                        {l.active ? "" : "（已停用）"}
                      </option>
                    ))}
                </select>
              </label>
              <label>
                备注（≤{kMaxNoteBytes} 字节，当前 {noteBytes(selected.note)}）
                <textarea
                  rows={2}
                  value={selected.note ?? ""}
                  disabled={!bUiEditable}
                  onChange={(e) => updateSelected({ note: e.target.value })}
                  aria-invalid={bNoteTooLong}
                  aria-describedby={bNoteTooLong ? "wb-note-too-long" : undefined}
                />
              </label>
              {bNoteTooLong && (
                <p className="error" id="wb-note-too-long" role="alert">
                  备注超出字节上限，服务端会拒绝该草稿。
                </p>
              )}
            </div>
          )}

          {/* 每集只需填写一次的结果表单默认折叠，把右栏首屏让给逐事件操作；
              摘要行始终显示当前结果与失败原因数量，提交前可一眼检查。 */}
          <details className="wb-inspector wb-precheck" ref={refPrecheck}>
            <summary>
              <span>提交前检查</span>
              <span className="muted small">
                结果：{strOutcomeShort} · 失败原因{" "}
                {episodeRecord?.failures?.length ?? 0} 项
              </span>
            </summary>
            <div className="wb-precheck-body">
              <EpisodeResultForm
                record={episodeRecord}
                durationUs={durationUs}
                editable={bUiEditable}
                onChange={updateEpisode}
                fnCurrentUs={fnCurrentUs}
              />
            </div>
          </details>

          {/* QC 结果放在右栏：时间轴必须紧接在相机下方，不被 QC 面板隔开。 */}
          {elQcPanel}
        </aside>
        </div>
        </>
      )}

      {/* 快捷键帮助面板：与实际实现的键盘行为一一对应（useAnnotationWorkspace 的全局键 +
          EventTimeline 的列表/手柄键），不要列出未实现的。 */}
      {bHelpOpen && (
        <div className="kbd-help">
          <div className="kbd-help-backdrop" onClick={() => setBHelpOpen(false)} />
          <div
            className="kbd-help-card"
            role="dialog"
            aria-modal="true"
            aria-labelledby="kbd-help-title"
            ref={helpRef}
          >
            <div className="kbd-help-head">
              <h2 id="kbd-help-title">快捷键</h2>
              <button
                type="button"
                className="kbd-help-close"
                aria-label="关闭快捷键帮助"
                onClick={() => setBHelpOpen(false)}
              >
                ✕
              </button>
            </div>
            <dl className="kbd-help-groups">
              <div className="kbd-help-group">
                <dt>播放</dt>
                <dd><kbd>空格</kbd> 播放 / 暂停</dd>
                <dd><kbd>←</kbd> / <kbd>→</kbd> 上一帧 / 下一帧</dd>
              </div>
              <div className="kbd-help-group">
                <dt>创建</dt>
                <dd>拖出区间 创建区间事件（只有一个启用标签时直接创建；多个时先在工具栏选标签）</dd>
                <dd><kbd>[</kbd> 记区间起点 · <kbd>]</kbd> 记终点并创建（吸附源帧）</dd>
                <dd>“瞬时”模式 <kbd>P</kbd> 打点，<kbd>Esc</kbd> 取消起点</dd>
              </div>
              <div className="kbd-help-group">
                <dt>编辑</dt>
                <dd>再次单击已选中的事件条（或按 <kbd>Enter</kbd> / <kbd>F2</kbd>）就地改文字：<kbd>Enter</kbd> 提交，<kbd>Esc</kbd> 取消</dd>
                <dd><kbd>Ctrl</kbd>/<kbd>⌘</kbd>+<kbd>Z</kbd> 撤销 · <kbd>Ctrl</kbd>/<kbd>⌘</kbd>+<kbd>Shift</kbd>+<kbd>Z</kbd> 重做</dd>
                <dd><kbd>Delete</kbd> / <kbd>⌫</kbd> 删除选中事件（焦点在事件列表时）</dd>
              </div>
              <div className="kbd-help-group">
                <dt>标签</dt>
                <dd><kbd>Shift</kbd>+<kbd>Enter</kbd> 或右键 打开焦点事件的标签菜单（多个启用标签时）</dd>
              </div>
              <div className="kbd-help-group">
                <dt>导航</dt>
                <dd><kbd>↑</kbd> / <kbd>↓</kbd> 事件列表中上下移动选中</dd>
                <dd><kbd>Home</kbd> / <kbd>End</kbd> 跳到首个 / 末个事件</dd>
                <dd><kbd>Enter</kbd> / <kbd>空格</kbd> 选中焦点事件并定位画面（已选中时 <kbd>Enter</kbd> 改文字）</dd>
                <dd><kbd>←</kbd> / <kbd>→</kbd>（手柄上）微调一帧，<kbd>Shift</kbd> 十帧</dd>
                <dd><kbd>?</kbd> 呼出 / 关闭本面板，<kbd>Esc</kbd> 关闭</dd>
              </div>
            </dl>
          </div>
        </div>
      )}

      {bReviewOpen && (
        <div className="publish-review">
          <div className="publish-review-backdrop" onClick={() => setBReviewOpen(false)} />
          <div
            className="publish-review-card"
            role="dialog"
            aria-modal="true"
            aria-labelledby="publish-review-title"
            ref={refReview}
          >
            <h2 id="publish-review-title">发布审核</h2>
            <p className="muted">
              提交后会把本 episode 的标注固化为新版本，发布后不可撤回。请确认以下内容。
            </p>
            <dl className="publish-review-meta">
              <div>
                <dt>Episode</dt>
                <dd>#{episode} · {frames.length} 帧 · {formatUs(durationUs)}</dd>
              </div>
              <div>
                <dt>事件</dt>
                <dd>{events.length} 个</dd>
              </div>
              <div>
                <dt>按标签</dt>
                <dd>
                  {vLabelCounts.length === 0
                    ? "无事件"
                    : vLabelCounts.map((item) => `${item.strName} ${item.nCount}`).join(" · ")}
                </dd>
              </div>
              <div>
                <dt>结果</dt>
                <dd className={bOutcomeMissing ? "error" : ""}>{strOutcome}</dd>
              </div>
              <div>
                <dt>任务指令</dt>
                <dd>{episodeRecord?.instruction?.text?.trim() || "沿用派生包任务文本"}</dd>
              </div>
              <div>
                <dt>失败原因</dt>
                <dd>{episodeRecord?.failures?.length ?? 0} 项</dd>
              </div>
              <div>
                <dt>将发布为</dt>
                <dd>v{nTargetVersion}</dd>
              </div>
              <div>
                <dt>来源</dt>
                <dd className="mono">源包 {packageId.slice(0, 8)} · v{version}</dd>
              </div>
            </dl>
            {events.length === 0 && (
              <p className="error">当前 episode 没有任何事件，发布会写入空标注。</p>
            )}
            {bOutcomeMissing && (
              <p className="error">提交前必须选择结果；请先在「提交前检查」里填写。</p>
            )}
            {ai.hasOverlay && (
              <p className="error">
                AI 盒子尚未持久化来源（ai_sources/event_id），不能提交。请先删除 AI 盒子，
                或等待 provenance 写入能力。
              </p>
            )}
            <div className="row publish-review-actions">
              {bOutcomeMissing && (
                <button
                  onClick={() => {
                    setBReviewOpen(false);
                    const el = refPrecheck.current;
                    if (el !== null) {
                      el.open = true;
                      el.scrollIntoView({ block: "nearest" });
                    }
                  }}
                >
                  去填写结果
                </button>
              )}
              <button className="link" onClick={() => setBReviewOpen(false)}>取消</button>
              <button
                className="primary"
                disabled={bOutcomeMissing || bSubmitting || ai.hasOverlay}
                onClick={() => {
                  if (bOutcomeMissing || ai.hasOverlay) return;
                  setBReviewOpen(false);
                  void doSubmit();
                }}
              >
                确认提交质检
              </button>
            </div>
          </div>
        </div>
      )}
    </div>
  );
}
