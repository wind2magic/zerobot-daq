/**
 * 审核工作台（#/review/<pkg>/<ver>/<ep>）：审计台布局。
 *
 * - 左侧：多路相机 + 全片时间轴，时间轴固定在下、占满整集；画面可收起。
 * - 右侧：质检状态 → 问题行列表 → 审核决策，自上而下一条工作流。
 * - 点问题行 = 暂停并定位到该区间起点，画面与时间轴共用同一播放头。
 * - 深色控制台配色由本页作用域内的设计令牌重映射，不影响其它页面。
 * - 数据与决策走 WorkflowEpisodePanel / QcPanel：报告读取、五类决策、修正提交、
 *   无 QC 时运行质检。
 * - 进入即自动领取编辑权，只尝试一次；失败原因由 readOnlyReason 说明。
 * - 结果缺失时顶栏下给一条内联补录，只有缺的时候出现。
 */

import { WorkflowEpisodePanel } from "../quality/WorkflowEpisodePanel";
import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { PlaybackCameras, PlaybackTimeline } from "../annotation/PlaybackViews";
import { QcPanel } from "../annotation/QcPanel";
import { useAnnotationWorkspace } from "./annotation/useAnnotationWorkspace";
import { formatUs, kOutcomeText } from "../annotation/model";
import { ReviewCurvesPanel } from "../review/curves/ReviewCurvesPanel";
import { useReviewCurves } from "../review/curves/useReviewCurves";
import type { AnnotationOutcome } from "../api/models/annotations";
import type { ApiClient } from "../api/client";

/**
 * 审核工作台页。
 *
 * Props 要点：
 * - api / packageId / version / episode：当前打开的审核对象。
 * - onBack：回审核队列。
 * - onEpisodeChange：切换集号，由上层改写路由。
 */
export function ReviewWorkbenchPage({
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
    playhead,
    setCurrentUs,
    confirmation,
    playing,
    setPlaying,
    focusedKey,
    setFocusedKey,
    readOnlyReason,
    leaseWarning,
    submitState,
    bNavFrozen,
    canEdit,
    bHasLease,
    bReady,
    durationUs,
    saver,
    updateEpisode,
    cameraRef,
    seekTo,
    doClaim,
    doReview,
    doSubmit,
    feeds,
    strSaveLabel,
    episodeRecord,
    events,
    frames,
    setAuxDirty,
    readError,
  } = useAnnotationWorkspace({ api, packageId, version, episode, onBack, onEpisodeChange, purpose: "review" });

  // 进入即自动领取（没有单独的"领取审核权"按钮）。失败交给 readOnlyReason 说明。
  const bClaimTriedRef = useRef(false);
  useEffect(() => {
    if (bClaimTriedRef.current) return;
    if (bHasLease || !canEdit || !bReady || busy || bNavFrozen) return;
    bClaimTriedRef.current = true;
    void doClaim();
  }, [bHasLease, canEdit, bReady, busy, bNavFrozen, doClaim]);

  const optReview = useMemo(
    () => ({
      bHasLease,
      onReview: doReview,
      onSubmitReview: (js: Parameters<typeof doSubmit>[0]) => doSubmit(js),
    }),
    [bHasLease, doReview, doSubmit],
  );

  // 点问题行：暂停并跳到该区间起点。画面与时间轴是同一播放头，看一眼即可判定。
  const fnShowIssue = useCallback(
    (us: number) => {
      setPlaying(false);
      seekTo(us);
    },
    [seekTo, setPlaying],
  );

  // 画面可收起：审核员有时只想看问题与决策，把高度全留给时间轴。
  const [bVideoCollapsed, setBVideoCollapsed] = useState(false);

  // 本集运动曲线（只读）：只在 schema=2 的质检流转里出现。身份＝客户端作用域 + 路由 +
  // QC 固定版本 + `qc_ref.report_sha256` + 代次；报告由 hook 按固定版本读取并核验摘要，
  // 曲线引用再按同一清单核对。任何一个身份变化，hook 同一帧就切到 loading，不留旧曲线。
  const jsCurvesFlow = quality.jsFlow;
  const jsCurvesState = useReviewCurves(
    api,
    api.scopeId,
    { strPackageId: packageId, nVersion: version, nEpisode: episode },
    {
      bSchema2: jsCurvesFlow?.quality_mode === "annotated_multimodal_v1"
        || jsCurvesFlow?.quality_report_schema_version === "2",
      jsQcRef: jsCurvesFlow?.qc_ref ?? null,
      nGeneration: typeof jsCurvesFlow?.generation === "number" ? jsCurvesFlow.generation : null,
      strQcPackageId: String(jsCurvesFlow?.qc_ref?.package_id ?? ""),
      nQcVersion: Number(jsCurvesFlow?.qc_ref?.version ?? 0),
    },
    // 预览帧时间只影响"是否可对齐"，缺失时曲线照常静态展示。
    frames,
  );

  // 结果缺失：发布修正前必须填，顶栏下给一条内联补录，只有缺的时候出现。
  const bOutcomeMissing = (episodeRecord?.outcome ?? null) === null;

  return (
    <div className="rw-console">
      <h1 className="visually-hidden">
        审核工作台 · Episode #{episode} · {durationUs > 0 ? formatUs(durationUs) : "-"}
      </h1>

      {confirmation.message !== null && (
        <div className="banner rwc-banner" role="alertdialog" aria-modal="false"
             aria-labelledby="rwc-confirm-message" onKeyDown={(e) => {
               if (e.key === "Escape") confirmation.resolve(false);
             }}>
          <p id="rwc-confirm-message">{confirmation.message}</p>
          <button autoFocus onClick={() => confirmation.resolve(false)}>保留草稿</button>
          <button onClick={() => confirmation.resolve(true)}>放弃修改并继续</button>
        </div>
      )}
      {error && <p className="error rwc-banner" role="alert">{error}</p>}
      {readError && <p className="error rwc-banner" role="alert">{readError}</p>}
      {note && <p className="muted rwc-banner" role="status" aria-live="polite">{note}</p>}
      {submitState.kind === "published" && (
        <p className="banner rwc-banner ok" role="status" aria-live="polite">
          已发布：v{submitState.version}。该 episode 的修正已随发布写入。
        </p>
      )}
      {submitState.kind === "conflict" && (
        <p className="banner rwc-banner" role="alert">
          提交冲突：{submitState.message}
          {submitState.currentVersion !== undefined &&
            `（当前发布头 v${submitState.currentVersion}）`}
          。草稿已保留，重新领取后可再次提交。
        </p>
      )}
      {readOnlyReason && (
        <p className="banner rwc-banner" role="status" aria-live="polite">{readOnlyReason}</p>
      )}
      {leaseWarning && <p className="banner rwc-banner" role="alert">{leaseWarning}</p>}

      {/* 工具条：返回 / 标题 / 版本 / Episode / 保存状态。 */}
      <header className="rwc-bar">
        <button className="rwc-back" onClick={onBack}>← 返回审核队列</button>
        <strong className="rwc-title">审核工作台</strong>
        <span className="rwc-id mono">v{version} · {packageId.slice(0, 8)}</span>
        <label className="rwc-field">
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
        <span className="rwc-spacer" />
        <button
          className="rwc-toggle"
          aria-pressed={bVideoCollapsed}
          onClick={() => setBVideoCollapsed((v) => !v)}
        >
          {bVideoCollapsed ? "展开画面" : "收起画面"}
        </button>
        <span className={"chip save-" + saver.state} role="status" aria-live="polite"
              title={saver.error ?? undefined}>
          {strSaveLabel}
        </span>
        {!bHasLease && canEdit && readOnlyReason !== null && (
          <button
            className="primary"
            disabled={busy || !bReady || bNavFrozen}
            onClick={() => void doClaim()}
          >
            重试进入
          </button>
        )}
      </header>

      {bOutcomeMissing && bHasLease && (
        <div className="rwc-outcome" role="status">
          <span className="muted small">这集还没填结果——提交修正前必须选一个：</span>
          <select
            value=""
            onChange={(e) => {
              if (e.target.value) updateEpisode({ outcome: e.target.value as AnnotationOutcome });
            }}
          >
            <option value="">选择结果</option>
            {Object.entries(kOutcomeText).map(([strKey, strLabel]) => (
              <option key={strKey} value={strKey}>{strLabel}</option>
            ))}
          </select>
        </div>
      )}

      {status !== null && !status.enabled ? (
        <section className="rwc-panel">
          <h2>该数据集不支持事件标注</h2>
          <p className="muted">{status.reason ?? "服务端未给出可用原因。"}</p>
        </section>
      ) : (
        <div className="rwc-split">
          {/* 左：画面在上，全片时间轴在下（与 audit_tools 的质检台同构）。 */}
          <section className="rwc-stage" aria-label="画面与全片时间轴">
            {!bVideoCollapsed && (
              <div className="rwc-video">
                <PlaybackCameras
                  ref={cameraRef}
                  feeds={feeds}
                  playhead={playhead}
                  playing={playing}
                  editable={false}
                  focusedKey={focusedKey}
                  onFocus={setFocusedKey}
                  onSeek={setCurrentUs}
                  onPlayingChange={setPlaying}
                  onAutoplayBlocked={(strMessage) => setNote(strMessage)}
                />
              </div>
            )}
            <div className={"rwc-timeline" + (bVideoCollapsed ? " rwc-timeline-grow" : "")}>
              {/* 全片时间轴：只读（点标尺定位、点事件条跳到该事件、缩放/全览可用）。 */}
              <PlaybackTimeline
                events={events}
                labels={labels}
                durationUs={durationUs}
                frames={frames}
                playhead={playhead}
                editable={false}
                selectedId={null}
                draftKind="interval"
                armedLabelId={null}
                onEventsChange={() => {}}
                onSelect={() => {}}
                onSeek={seekTo}
                onGestureStart={() => {}}
                onPendingSelection={() => {}}
                onLabelChange={() => {}}
                onRevealEvent={seekTo}
              />
            </div>
            {/* 本集曲线：与画面/时间轴共用同一播放头；未验证对齐时只静态展示。 */}
            {jsCurvesState.kind !== "hidden" && (
              <div className="rwc-curves">
                <ReviewCurvesPanel
                  jsState={jsCurvesState}
                  playhead={playhead}
                  onSeek={fnShowIssue}
                />
              </div>
            )}
          </section>

          {/* 右：质检状态 → 问题列表 → 审核决策（QcPanel 的数据与决策能力不变）。 */}
          <aside className="rwc-side" aria-label="质检结果与审核决策">
            {quality.bEnabled && quality.jsFlow ? <WorkflowEpisodePanel api={api} flow={quality.jsFlow} leaseToken={leaseToken} onChanged={(jsNext) => { quality.accept(jsNext); void quality.refresh(); }} onRelease={clearLease} onJump={fnShowIssue} currentEvents={events} currentEpisode={episodeRecord} onUnsavedChange={setAuxDirty} /> : quality.bEnabled === false ? (
            <QcPanel
              api={api}
              sourcePackageId={packageId}
              sourceVersion={version}
              episode={episode}
              onJump={fnShowIssue}
              optReview={optReview}
              layout="page"
            />
            ) : <p role="status">{quality.strError ?? "正在读取质检状态…"}</p>}
          </aside>
        </div>
      )}
    </div>
  );
}
