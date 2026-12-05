// 仅测试用夹具：在真实 React 运行时里挂生产组件与生产运行 hook。
//
// - AiAnnotationPanel + useAiAnnotationRun + PlaybackTimeline（原生可编辑时间轴）
// - AiSegmentQcPanel + useAiQcRun + PlaybackTimeline（原生只读时间轴，证据定位）
//
// 两种运行方式：
// 1) 默认（无 `?fixture=live`）：与既有冒烟完全一致的**合成**夹具。组件自身不联网；
//    所有 /v1 请求由 smoke_ai_workbenches.mjs 通过 page.route 在浏览器侧返回合成响应。
//    这一路径保持不变，仍是不接后端/模型的默认 UI 覆盖。
// 2) 实时（`?fixture=live`）：从同源 `GET /__ai_fixture`（或注入的
//    `window.__AI_FIXTURE__`）读取**非秘密**的 owner 批准配置（真实
//    project/user/package/version/labels/duration/frames/QC-flow/segments 与可选预览
//    视频）。真实 `/v1` 响应由 smoke_ai_workbenches_live.mjs 只代理 4 条命名路由到
//    隔离回环后端；本文件不硬编码任何结果/上下文，也不回退到合成结果。加载失败必须
//    显式报错，绝不静默伪装成实时。
//
// 夹具只负责提供 ApiClient 上下文、把 AI 结果合入同一事件列表、以及复刻工作台
// “焦点在事件列表时按 Delete 删除选中事件”的既有键盘路径；实时模式额外提供夹具级
// 撤销，用于证明草稿可编辑/删除/撤销，而生产面板本身不提供正式提交。
import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { createRoot } from "react-dom/client";
import { ApiClient } from "../src/api/client";
import type { AnnotationEvent, AnnotationLabel } from "../src/api/client";
import type { QualityFlow } from "../src/api/workflow";
import { AiAnnotationPanel } from "../src/ai/AiAnnotationPanel";
import { AiSegmentQcPanel } from "../src/ai/AiSegmentQcPanel";
import { useAiAnnotationRun } from "../src/ai/useAiAnnotationRun";
import { useAiQcRun } from "../src/ai/useAiQcRun";
import { createPlayhead } from "../src/annotation/playhead";
import { PlaybackTimeline } from "../src/annotation/PlaybackViews";

// ---------------------------------------------------------------------------
// 默认合成夹具（保持不变）
// ---------------------------------------------------------------------------

const kProject = "1".repeat(32);
const kUser = "2".repeat(32);
const kPackage = "3".repeat(32);
const kLease = "lease-smoke";
const kLabelGrasp = "1".repeat(32);
const kLabelPlace = "2".repeat(32);

const kLabels: AnnotationLabel[] = [
  { label_id: kLabelGrasp, name: "抓取", color: "#ff3b30", active: true },
  { label_id: kLabelPlace, name: "放置", color: "#34c759", active: true },
];

// 1kHz 源帧：拖拽/键盘都吸附到整数微秒。
const kFrames = Array.from({ length: 5001 }, (_, nIdx) => nIdx * 1000);
const kDurationUs = 5_000_000;

const api = new ApiClient({
  endpoint: "",
  project: kProject,
  user: kUser,
  csrfToken: "csrf-smoke",
  onCsrfFailed: () => {},
  onUnauthorized: () => {},
});

function AnnotationHarness() {
  const playhead = useMemo(() => createPlayhead(), []);
  const [events, setEvents] = useState<AnnotationEvent[]>([]);
  const [selectedId, setSelectedId] = useState<string | null>(null);
  const [note, setNote] = useState("");

  // AI 结果合入同一事件列表：这就是工作台的“本地 overlay”呈现，盒子可原生编辑/删除。
  const fnApplyOverlay = useCallback(
    (added: readonly AnnotationEvent[]): boolean => {
      if (added.some((ev) => events.some((cur) => cur.event_id === ev.event_id))) return false;
      setEvents([...events, ...added]);
      return true;
    },
    [events],
  );

  const context = useMemo(
    () => ({
      projectId: kProject,
      packageId: kPackage,
      version: 1,
      sourceVersion: 1,
      episode: 0,
      durationUs: kDurationUs,
      labels: kLabels,
      events,
      leaseToken: kLease,
      bHasLease: true,
      bEditable: true,
      localEditGeneration: 0,
      basePublishedVersion: 0,
    }),
    [events],
  );

  const ai = useAiAnnotationRun({
    api,
    context,
    fnApplyOverlay,
    fnNotify: setNote,
    pollIntervalMs: 50,
  });

  const removeSelected = useCallback(() => {
    if (selectedId === null) return;
    ai.noteOverlayRemoved(selectedId);
    setEvents((prev) => prev.filter((ev) => ev.event_id !== selectedId));
    setSelectedId(null);
  }, [ai.noteOverlayRemoved, selectedId]);

  // 复刻真实工作台的键盘删除：Delete/Backspace 仅在事件列表获得焦点且已选中时生效。
  useEffect(() => {
    const onKey = (event: KeyboardEvent) => {
      if (event.key !== "Delete" && event.key !== "Backspace") return;
      const active = document.activeElement as HTMLElement | null;
      if (active === null || typeof active.closest !== "function") return;
      if (active.closest(".timeline-track") === null) return;
      if (selectedId === null) return;
      event.preventDefault();
      removeSelected();
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, [removeSelected, selectedId]);

  return (
    <section id="ai-annotation-demo" data-testid="ai-annotation-harness" aria-label="AI 标注夹具">
      <h1>AI 标注 · 工作台夹具</h1>
      <AiAnnotationPanel
        lifecycle={ai.lifecycle}
        readiness={ai.readiness}
        onAuthorizeRun={ai.authorizeRun}
      />
      <p role="status" data-testid="ai-note">{note}</p>
      <section className="card" aria-label="标注返回结果">
        <h2>标注返回结果（模拟）</h2>
        <p>当前草稿标注框：<output data-testid="ai-event-count">{events.length}</output> 条</p>
        {events.length > 0 && (
          <ul>
            {events.map((event) => (
              <li key={event.event_id}>
                <button type="button" onClick={() => setSelectedId(event.event_id)}>
                  选中 {event.label_name ?? "标注"} · {(event.start_us / 1e6).toFixed(3)}–{(event.end_us / 1e6).toFixed(3)} 秒
                </button>
              </li>
            ))}
          </ul>
        )}
        <button type="button" onClick={removeSelected} disabled={selectedId === null}>删除选中标注</button>
      </section>
      <div className="timeline-wrap" data-testid="ai-timeline">
        <PlaybackTimeline
          events={events}
          labels={kLabels}
          durationUs={kDurationUs}
          frames={kFrames}
          playhead={playhead}
          editable={true}
          selectedId={selectedId}
          draftKind="interval"
          armedLabelId={null}
          onEventsChange={(next) => setEvents([...next])}
          onSelect={setSelectedId}
          onSeek={(us) => playhead.set(us)}
          onGestureStart={() => {}}
          onPendingSelection={() => {}}
          onLabelChange={() => {}}
          onRevealEvent={(us) => playhead.set(us)}
        />
      </div>
    </section>
  );
}

// 两段固定事件：AI QC 必须按精确 event_id 分别给出结论，不得合并成整集一个结论。
const kSegments: AnnotationEvent[] = [
  { event_id: "a".repeat(32), kind: "interval", label_id: kLabelGrasp, label_name: "抓取",
    start_us: 500_000, end_us: 1_500_000 },
  { event_id: "b".repeat(32), kind: "interval", label_id: kLabelPlace, label_name: "放置",
    start_us: 2_000_000, end_us: 3_000_000 },
];

const kFlow: QualityFlow = {
  project_id: kProject,
  package_id: kPackage,
  episode_index: 0,
  state: "AWAITING_REVIEW",
  round: 1,
  revision: 4,
  annotation_version: 1,
  annotation_digest: "d".repeat(64),
  submission_id: "e".repeat(32),
  qc_ref: { report_sha256: "f".repeat(64), package_id: kPackage, version: 1 },
  generation: 1,
  submitted_episode: { events: kSegments.map((ev) => ({
    event_id: ev.event_id,
    label_id: ev.label_id,
    kind: ev.kind,
    start_us: ev.start_us,
    end_us: ev.end_us,
  })) },
};

function QcHarness() {
  const playhead = useMemo(() => createPlayhead(), []);
  const [seekUs, setSeekUs] = useState<number | null>(null);

  const aiQc = useAiQcRun({
    api,
    packageId: kPackage,
    version: 1,
    episode: 0,
    durationUs: kDurationUs,
    flow: kFlow,
    segments: kSegments,
    leaseToken: kLease,
    bHasLease: true,
    bCanRun: true,
    pollIntervalMs: 50,
  });

  const fnSeek = useCallback((us: number) => {
    setSeekUs(us);
    playhead.set(us);
  }, [playhead]);

  return (
    <section id="ai-qc-demo" data-testid="ai-qc-harness" aria-label="AI 分段 QC 夹具">
      <h1>AI 分段 QC · 工作台夹具</h1>
      <p role="status" data-testid="qc-result-summary">
        {aiQc.rows.length > 0
          ? `模拟质检已返回 ${aiQc.rows.length} 段。逐段结论和定位证据见下表。`
          : "尚未返回质检结果。请点击启动并在弹窗确认。"}
      </p>
      {aiQc.scopeNote !== null && <p className="muted small">{aiQc.scopeNote}</p>}
      {aiQc.staleNotice !== null && <p className="banner">{aiQc.staleNotice}</p>}
      <AiSegmentQcPanel
        rows={aiQc.rows}
        loading={aiQc.loading}
        error={aiQc.error}
        onSeekEvidence={fnSeek}
        runReadiness={aiQc.readiness}
        onAuthorizeRun={aiQc.authorizeRun}
      />
      <output data-testid="qc-seek-us">{seekUs === null ? "" : String(seekUs)}</output>
      <div className="timeline-wrap" data-testid="qc-timeline">
        <PlaybackTimeline
          events={kSegments}
          labels={kLabels}
          durationUs={kDurationUs}
          frames={kFrames}
          playhead={playhead}
          editable={false}
          selectedId={null}
          draftKind="interval"
          armedLabelId={null}
          onEventsChange={() => {}}
          onSelect={() => {}}
          onSeek={fnSeek}
          onGestureStart={() => {}}
          onPendingSelection={() => {}}
          onLabelChange={() => {}}
          onRevealEvent={fnSeek}
        />
      </div>
    </section>
  );
}

function Harness() {
  return (
    <>
      <AnnotationHarness />
      <QcHarness />
    </>
  );
}

// ---------------------------------------------------------------------------
// 实时夹具配置（非秘密；真实 ID/标签/时间轴/QC 流转/已提交段落）
// ---------------------------------------------------------------------------

export interface LiveFixtureConfig {
  mode: "live";
  fixture_label?: string;
  project_id: string;
  user_id: string;
  package_id: string;
  version: number;
  source_version: number;
  episode: number;
  duration_us: number;
  frames: number[];
  labels: AnnotationLabel[];
  annotation: {
    lease_token: string;
    events: AnnotationEvent[];
  };
  qc_flow: QualityFlow;
  segments: AnnotationEvent[];
  preview_video_url?: string | null;
}

const kReHex32 = /^[0-9a-f]{32}$/;
const kReHex64 = /^[0-9a-f]{64}$/;

function isHex32(value: unknown): value is string {
  return typeof value === "string" && kReHex32.test(value);
}
function isHex64(value: unknown): value is string {
  return typeof value === "string" && kReHex64.test(value);
}
function isPosInt(value: unknown): value is number {
  return typeof value === "number" && Number.isSafeInteger(value) && value > 0;
}

function parseEvent(value: unknown, strWhere: string): AnnotationEvent {
  if (value === null || typeof value !== "object") throw new Error(`${strWhere} 不是对象`);
  const js = value as Record<string, unknown>;
  if (!isHex32(js.event_id)) throw new Error(`${strWhere}.event_id 非 32 位十六进制`);
  if (js.kind !== "interval" && js.kind !== "point") throw new Error(`${strWhere}.kind 非法`);
  if (!isHex32(js.label_id)) throw new Error(`${strWhere}.label_id 非 32 位十六进制`);
  if (typeof js.start_us !== "number" || !Number.isSafeInteger(js.start_us) || js.start_us < 0) {
    throw new Error(`${strWhere}.start_us 非法`);
  }
  if (typeof js.end_us !== "number" || !Number.isSafeInteger(js.end_us) ||
      js.end_us < js.start_us) {
    throw new Error(`${strWhere}.end_us 非法`);
  }
  return {
    event_id: js.event_id,
    kind: js.kind,
    label_id: js.label_id,
    ...(typeof js.label_name === "string" ? { label_name: js.label_name } : {}),
    start_us: js.start_us,
    end_us: js.end_us,
    ...(typeof js.note === "string" ? { note: js.note } : {}),
    ...(js.attrs !== null && typeof js.attrs === "object"
      ? { attrs: js.attrs as AnnotationEvent["attrs"] }
      : {}),
  };
}

/** 严格解析实时夹具配置；任何缺失/非法都抛错，调用方必须显式失败而不是回退合成。 */
export function parseLiveFixture(raw: unknown): LiveFixtureConfig {
  if (raw === null || typeof raw !== "object") throw new Error("配置不是 JSON 对象");
  const js = raw as Record<string, unknown>;
  if (js.mode !== "live") throw new Error("配置 mode 必须为 live");
  if (!isHex32(js.project_id)) throw new Error("project_id 非 32 位十六进制");
  if (!isHex32(js.user_id)) throw new Error("user_id 非 32 位十六进制");
  if (!isHex32(js.package_id)) throw new Error("package_id 非 32 位十六进制");
  if (!isPosInt(js.version)) throw new Error("version 必须为正整数");
  const nSourceVersion = isPosInt(js.source_version) ? js.source_version : js.version;
  if (typeof js.episode !== "number" || !Number.isSafeInteger(js.episode) || js.episode < 0) {
    throw new Error("episode 必须为 >=0 的整数");
  }
  if (!isPosInt(js.duration_us)) throw new Error("duration_us 必须为正整数");
  if (!Array.isArray(js.frames) || js.frames.length === 0) throw new Error("frames 不能为空");
  const vFrames = js.frames.map((nFrame, nIdx) => {
    if (typeof nFrame !== "number" || !Number.isSafeInteger(nFrame) || nFrame < 0) {
      throw new Error(`frames[${nIdx}] 非法`);
    }
    return nFrame;
  });
  for (let nIdx = 1; nIdx < vFrames.length; nIdx += 1) {
    if (vFrames[nIdx] <= vFrames[nIdx - 1]) throw new Error("frames 必须严格升序");
  }
  if (!Array.isArray(js.labels) || js.labels.length === 0) throw new Error("labels 不能为空");
  const vLabels: AnnotationLabel[] = js.labels.map((item, nIdx) => {
    if (item === null || typeof item !== "object") throw new Error(`labels[${nIdx}] 不是对象`);
    const jsLabel = item as Record<string, unknown>;
    if (!isHex32(jsLabel.label_id)) throw new Error(`labels[${nIdx}].label_id 非法`);
    if (typeof jsLabel.name !== "string" || jsLabel.name === "") {
      throw new Error(`labels[${nIdx}].name 非法`);
    }
    return {
      label_id: jsLabel.label_id,
      name: jsLabel.name,
      color: typeof jsLabel.color === "string" ? jsLabel.color : "#888888",
      active: jsLabel.active !== false,
    };
  });
  const jsAnnotation = js.annotation;
  // annotation 可缺省：夹具用固定非秘密占位 lease（不发送、非真实凭据），事件默认空。
  const annotation: { lease_token: string; events: AnnotationEvent[] } = {
    lease_token: "fixture-lease-not-a-credential",
    events: [],
  };
  if (jsAnnotation !== undefined && jsAnnotation !== null) {
    if (typeof jsAnnotation !== "object") throw new Error("annotation 必须是对象");
    const jsAnno = jsAnnotation as Record<string, unknown>;
    if (jsAnno.lease_token !== undefined) {
      if (typeof jsAnno.lease_token !== "string" || jsAnno.lease_token === "") {
        throw new Error("annotation.lease_token 必须为非空夹具占位串（非真实凭据）");
      }
      annotation.lease_token = jsAnno.lease_token;
    }
    if (jsAnno.events !== undefined) {
      if (!Array.isArray(jsAnno.events)) throw new Error("annotation.events 必须是数组");
      annotation.events = jsAnno.events.map((item, nIdx) => parseEvent(item, `annotation.events[${nIdx}]`));
    }
  }
  if (js.qc_flow === null || typeof js.qc_flow !== "object") throw new Error("qc_flow 必须是对象");
  const flow = js.qc_flow as Record<string, unknown>;
  if (!isHex32(flow.project_id)) throw new Error("qc_flow.project_id 非法");
  if (!isHex32(flow.package_id)) throw new Error("qc_flow.package_id 非法");
  if (!isPosInt(flow.annotation_version)) throw new Error("qc_flow.annotation_version 非法");
  if (typeof flow.state !== "string") throw new Error("qc_flow.state 非法");
  if (!isHex32(flow.submission_id)) throw new Error("qc_flow.submission_id 非法");
  if (!isHex64(flow.annotation_digest)) throw new Error("qc_flow.annotation_digest 非法");
  const jsQcRef = flow.qc_ref;
  if (jsQcRef === null || typeof jsQcRef !== "object") throw new Error("qc_flow.qc_ref 必须是对象");
  if (!isHex64((jsQcRef as Record<string, unknown>).report_sha256)) {
    throw new Error("qc_flow.qc_ref.report_sha256 非法");
  }
  if (!Array.isArray(js.segments)) throw new Error("segments 必须是数组");
  const vSegments = js.segments.map((item, nIdx) => parseEvent(item, `segments[${nIdx}]`));
  const preview = js.preview_video_url;
  if (preview !== undefined && preview !== null &&
      (typeof preview !== "string" || preview === "")) {
    throw new Error("preview_video_url 必须为非空字符串或 null");
  }
  return {
    mode: "live",
    ...(typeof js.fixture_label === "string" ? { fixture_label: js.fixture_label } : {}),
    project_id: js.project_id,
    user_id: js.user_id,
    package_id: js.package_id,
    version: js.version,
    source_version: nSourceVersion,
    episode: js.episode,
    duration_us: js.duration_us,
    frames: vFrames,
    labels: vLabels,
    annotation,
    qc_flow: flow as unknown as QualityFlow,
    segments: vSegments,
    ...(preview === undefined ? {} : { preview_video_url: preview }),
  };
}

// ---------------------------------------------------------------------------
// 实时夹具 UI：真实生产面板/hook + 真实桥接（网络只走命名代理）
// ---------------------------------------------------------------------------

interface LiveHarnessProps {
  config: LiveFixtureConfig;
}

function LiveAnnotationHarness({ config }: LiveHarnessProps) {
  const api = useMemo(
    () => new ApiClient({
      endpoint: "",
      project: config.project_id,
      user: config.user_id,
      csrfToken: "fixture-csrf-not-a-secret",
      onCsrfFailed: () => {},
      onUnauthorized: () => {},
    }),
    [config.project_id, config.user_id],
  );
  const playhead = useMemo(() => createPlayhead(), []);
  const videoRef = useRef<HTMLVideoElement | null>(null);
  const [events, setEvents] = useState<AnnotationEvent[]>(() => config.annotation.events.map((ev) => ({ ...ev })));
  const eventsRef = useRef(events);
  eventsRef.current = events;
  const historyRef = useRef<AnnotationEvent[][]>([]);
  const [nHistory, setNHistory] = useState(0);
  const [selectedId, setSelectedId] = useState<string | null>(null);
  const [note, setNote] = useState("");

  const pushHistory = useCallback((vPrev: readonly AnnotationEvent[]) => {
    historyRef.current.push(vPrev.map((ev) => ({ ...ev })));
    if (historyRef.current.length > 50) historyRef.current.shift();
    setNHistory(historyRef.current.length);
  }, []);

  // AI 结果合入同一事件列表：本地 overlay，盒子可编辑/删除/撤销。
  const fnApplyOverlay = useCallback(
    (added: readonly AnnotationEvent[]): boolean => {
      const vCur = eventsRef.current;
      if (added.some((ev) => vCur.some((cur) => cur.event_id === ev.event_id))) return false;
      pushHistory(vCur);
      const vNext = [...vCur, ...added];
      eventsRef.current = vNext;
      setEvents(vNext);
      return true;
    },
    [pushHistory],
  );

  const context = useMemo(
    () => ({
      projectId: config.project_id,
      packageId: config.package_id,
      version: config.version,
      sourceVersion: config.source_version,
      episode: config.episode,
      durationUs: config.duration_us,
      labels: config.labels,
      events,
      leaseToken: config.annotation.lease_token,
      bHasLease: true,
      bEditable: true,
      localEditGeneration: 0,
      basePublishedVersion: 0,
    }),
    [config, events],
  );

  const ai = useAiAnnotationRun({
    api,
    context,
    fnApplyOverlay,
    fnNotify: setNote,
    pollIntervalMs: 500,
  });

  const fnSeek = useCallback((nUs: number) => {
    playhead.set(nUs);
    const elVideo = videoRef.current;
    if (elVideo !== null && elVideo.readyState > 0) {
      try { elVideo.currentTime = nUs / 1e6; } catch { /* 视频未就绪时只移动播放头 */ }
    }
  }, [playhead]);

  const removeSelected = useCallback(() => {
    if (selectedId === null) return;
    const vCur = eventsRef.current;
    if (!vCur.some((ev) => ev.event_id === selectedId)) return;
    ai.noteOverlayRemoved(selectedId);
    pushHistory(vCur);
    const vNext = vCur.filter((ev) => ev.event_id !== selectedId);
    eventsRef.current = vNext;
    setEvents(vNext);
    setSelectedId(null);
  }, [ai.noteOverlayRemoved, pushHistory, selectedId]);

  const undo = useCallback(() => {
    const vPrev = historyRef.current.pop();
    if (vPrev === undefined) return;
    eventsRef.current = vPrev;
    setEvents(vPrev.map((ev) => ({ ...ev })));
    setSelectedId(null);
    setNHistory(historyRef.current.length);
  }, []);

  const fnEventsChange = useCallback(
    (vNext: AnnotationEvent[], bCoalesce?: boolean) => {
      const vCur = eventsRef.current;
      if (!bCoalesce) pushHistory(vCur);
      const vCopy = vNext.map((ev) => ({ ...ev }));
      eventsRef.current = vCopy;
      setEvents(vCopy);
    },
    [pushHistory],
  );

  useEffect(() => {
    const onKey = (event: KeyboardEvent) => {
      if (event.key !== "Delete" && event.key !== "Backspace") return;
      const active = document.activeElement as HTMLElement | null;
      if (active === null || typeof active.closest !== "function") return;
      if (active.closest(".timeline-track") === null) return;
      if (selectedId === null) return;
      event.preventDefault();
      removeSelected();
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, [removeSelected, selectedId]);

  return (
    <section id="ai-annotation-demo" data-testid="ai-annotation-harness"
      data-fixture-mode="live" aria-label="AI 标注实时夹具">
      <h1>AI 标注 · 实时夹具</h1>
      <p className="banner" role="note">
        测试夹具 · 实时模型：真实 R4 经本地 Playwright 命名代理转发；结果来自真实后端/模型，
        不是合成结果，也不是完整应用外壳。仅在弹窗确认后才外发。
      </p>
      <AiAnnotationPanel
        lifecycle={ai.lifecycle}
        readiness={ai.readiness}
        onAuthorizeRun={ai.authorizeRun}
      />
      <p role="status" data-testid="ai-note">{note}</p>
      <section className="card" aria-label="标注返回结果">
        <h2>标注返回结果（实时）</h2>
        <p>当前草稿标注框：<output data-testid="ai-event-count">{events.length}</output> 条</p>
        <button type="button" data-testid="ai-undo" onClick={undo} disabled={nHistory === 0}>
          撤销上一步
        </button>
        <pre data-testid="ai-events-json" hidden>{JSON.stringify(events)}</pre>
        {events.length > 0 && (
          <ul>
            {events.map((event) => (
              <li key={event.event_id}>
                <button type="button" onClick={() => setSelectedId(event.event_id)}>
                  选中 {event.label_name ?? "标注"} · {(event.start_us / 1e6).toFixed(3)}–{(event.end_us / 1e6).toFixed(3)} 秒
                </button>
              </li>
            ))}
          </ul>
        )}
        <button type="button" onClick={removeSelected} disabled={selectedId === null}>删除选中标注</button>
      </section>
      {typeof config.preview_video_url === "string" && config.preview_video_url !== "" && (
        <video ref={videoRef} data-testid="ai-preview-video" src={config.preview_video_url}
          controls muted preload="metadata" width={360} aria-label="预览视频（可选）" />
      )}
      <div className="timeline-wrap" data-testid="ai-timeline">
        <PlaybackTimeline
          events={events}
          labels={config.labels}
          durationUs={config.duration_us}
          frames={config.frames}
          playhead={playhead}
          editable={true}
          selectedId={selectedId}
          draftKind="interval"
          armedLabelId={null}
          onEventsChange={fnEventsChange}
          onSelect={setSelectedId}
          onSeek={fnSeek}
          onGestureStart={() => {}}
          onPendingSelection={() => {}}
          onLabelChange={() => {}}
          onRevealEvent={fnSeek}
        />
      </div>
    </section>
  );
}

function LiveQcHarness({ config }: LiveHarnessProps) {
  const api = useMemo(
    () => new ApiClient({
      endpoint: "",
      project: config.project_id,
      user: config.user_id,
      csrfToken: "fixture-csrf-not-a-secret",
      onCsrfFailed: () => {},
      onUnauthorized: () => {},
    }),
    [config.project_id, config.user_id],
  );
  const playhead = useMemo(() => createPlayhead(), []);
  const videoRef = useRef<HTMLVideoElement | null>(null);
  const [seekUs, setSeekUs] = useState<number | null>(null);

  const aiQc = useAiQcRun({
    api,
    packageId: config.package_id,
    version: config.version,
    episode: config.episode,
    durationUs: config.duration_us,
    flow: config.qc_flow,
    segments: config.segments,
    leaseToken: config.annotation.lease_token,
    bHasLease: true,
    bCanRun: true,
    pollIntervalMs: 500,
  });

  const fnSeek = useCallback((nUs: number) => {
    setSeekUs(nUs);
    playhead.set(nUs);
    const elVideo = videoRef.current;
    if (elVideo !== null && elVideo.readyState > 0) {
      try { elVideo.currentTime = nUs / 1e6; } catch { /* 视频未就绪时只移动播放头 */ }
    }
  }, [playhead]);

  const vQcJson = aiQc.rows.map((row) => ({
    event_id: row.event_id,
    state: row.state,
    conclusion: row.conclusion,
    seek_us: row.seek_us,
    evidence: row.evidence.map((item) => ({
      evidence_id: item.evidence_id,
      time_us: item.locator.time_us,
    })),
  }));

  return (
    <section id="ai-qc-demo" data-testid="ai-qc-harness"
      data-fixture-mode="live" aria-label="AI 分段 QC 实时夹具">
      <h1>AI 分段 QC · 实时夹具</h1>
      <p className="banner" role="note">
        测试夹具 · 实时模型：逐段结论与证据来自真实后端/模型；支持不等于审核通过，
        本夹具不提供任何正式批准/提交。
      </p>
      <p role="status" data-testid="qc-result-summary">
        {aiQc.rows.length > 0
          ? `实时质检已返回 ${aiQc.rows.length} 段。逐段结论和定位证据见下表。`
          : "尚未返回质检结果。请点击启动并在弹窗确认。"}
      </p>
      {aiQc.scopeNote !== null && <p className="muted small">{aiQc.scopeNote}</p>}
      {aiQc.staleNotice !== null && <p className="banner">{aiQc.staleNotice}</p>}
      <AiSegmentQcPanel
        rows={aiQc.rows}
        loading={aiQc.loading}
        error={aiQc.error}
        onSeekEvidence={fnSeek}
        runReadiness={aiQc.readiness}
        onAuthorizeRun={aiQc.authorizeRun}
      />
      <pre data-testid="qc-rows-json" hidden>{JSON.stringify(vQcJson)}</pre>
      <output data-testid="qc-seek-us">{seekUs === null ? "" : String(seekUs)}</output>
      {typeof config.preview_video_url === "string" && config.preview_video_url !== "" && (
        <video ref={videoRef} data-testid="qc-preview-video" src={config.preview_video_url}
          controls muted preload="metadata" width={360} aria-label="QC 预览视频（可选）" />
      )}
      <div className="timeline-wrap" data-testid="qc-timeline">
        <PlaybackTimeline
          events={config.segments}
          labels={config.labels}
          durationUs={config.duration_us}
          frames={config.frames}
          playhead={playhead}
          editable={false}
          selectedId={null}
          draftKind="interval"
          armedLabelId={null}
          onEventsChange={() => {}}
          onSelect={() => {}}
          onSeek={fnSeek}
          onGestureStart={() => {}}
          onPendingSelection={() => {}}
          onLabelChange={() => {}}
          onRevealEvent={fnSeek}
        />
      </div>
    </section>
  );
}

function LiveHarness({ config }: LiveHarnessProps) {
  return (
    <>
      <p className="banner" data-testid="fixture-mode" data-fixture-mode="live">
        {config.fixture_label ?? "测试夹具 · 实时模型"}
        ：真实 project/package/version/labels/segments 来自注入的 owner 配置；模型输出经本地命名代理返回，
        不是合成结果。
      </p>
      <LiveAnnotationHarness config={config} />
      <LiveQcHarness config={config} />
    </>
  );
}

type LiveLoadState =
  | { kind: "loading" }
  | { kind: "error"; message: string }
  | { kind: "ready"; config: LiveFixtureConfig };

async function loadLiveConfig(): Promise<LiveFixtureConfig> {
  const injected = (window as unknown as { __AI_FIXTURE__?: unknown }).__AI_FIXTURE__;
  if (injected !== undefined) return parseLiveFixture(injected);
  const hAbort = new AbortController();
  const nTimer = setTimeout(() => hAbort.abort(), 5000);
  try {
    const response = await fetch("/__ai_fixture", {
      cache: "no-store", signal: hAbort.signal, headers: { Accept: "application/json" },
    });
    if (!response.ok) throw new Error(`GET /__ai_fixture 返回 ${response.status}`);
    const jsRaw: unknown = await response.json();
    return parseLiveFixture(jsRaw);
  } finally {
    clearTimeout(nTimer);
  }
}

function LiveRoot() {
  const [state, setState] = useState<LiveLoadState>({ kind: "loading" });
  useEffect(() => {
    let bAlive = true;
    void (async () => {
      try {
        const config = await loadLiveConfig();
        if (bAlive) setState({ kind: "ready", config });
      } catch (err) {
        if (bAlive) setState({ kind: "error", message: String((err as Error)?.message ?? err) });
      }
    })();
    return () => { bAlive = false; };
  }, []);
  if (state.kind === "loading") {
    return <p role="status" data-testid="fixture-loading">正在读取实时夹具配置…</p>;
  }
  if (state.kind === "error") {
    return (
      <div className="banner" role="alert" data-testid="fixture-error">
        实时夹具配置加载失败，已拒绝运行（不会回退到合成结果）：{state.message}
      </div>
    );
  }
  return <LiveHarness config={state.config} />;
}

function Root() {
  const strFixture = new URLSearchParams(window.location.search).get("fixture");
  if (strFixture === "live") return <LiveRoot />;
  return <Harness />;
}

createRoot(document.getElementById("root")!).render(<Root />);
