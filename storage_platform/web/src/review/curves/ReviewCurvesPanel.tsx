/**
 * 审核曲线面板（只读）：采样点 + 分线，跟随播放头。
 *
 * 约定（与审核曲线契约一致）：
 *
 * - 只有通过"报告引用 → 固定版本清单 → 实际字节 → 共享校验"四关的侧车才会画；
 *   其余状态一律给出中文原因，不展示半可信数据。
 * - 四组流各占一行（左臂 / 右臂 / 左夹爪 / 右夹爪）；每行里"记录"实线、"目标"虚线，
 *   线型与颜色一起说明，不只靠颜色区分。
 * - 已知缺口在两个采样之间断线；`gaps_us === null`（连续性未核验）只画采样点、
 *   **绝不连线**，并显式说明。
 * - 播放头与视频/时间轴共用同一时钟：逐帧对齐已证明（`aligned`）时才画游标、才允许
 *   点击/方向键定位视频；`misaligned` 与 `unavailable` 都静态展示并标注差异，不调 `onSeek`。
 * - 性能：每条通道一张 `<path>`（连续段拼在一个 `d` 里），不按采样点建 DOM；
 *   游标单独成层并只订阅播放头，播放时只动它。
 * - 可访问：图形是可聚焦的 `role="group"`，带中文说明与方向键；另有可展开的数据表。
 */

import { memo, useCallback, useMemo, useRef, useSyncExternalStore } from "react";
import { formatUs } from "../../annotation/model";
import type { Playhead } from "../../annotation/playhead";
import {
  curveScaleOf, formatCurveUs, relativePosition, resolveCurveCursor, sampleIndexAt,
  cutSetOf, segmentsWithCutSet, stepSample, unavailableReasonText,
  type CurveCursor, type CurveKind, type CurveStream, type VerifiedCurves,
} from "./model";
import type { CurveAlignment } from "./model";
import type { CurvesState } from "./useReviewCurves";

/** 一行（一组流）。左右分开，记录/目标在同组内成两条。 */
const kStreamRows: { strLabel: string; strStream: CurveStream }[] = [
  { strLabel: "左臂", strStream: "arm/left" },
  { strLabel: "右臂", strStream: "arm/right" },
  { strLabel: "左夹爪", strStream: "gripper/left" },
  { strLabel: "右夹爪", strStream: "gripper/right" },
];

/** 记录与目标的文字标签：图形、图例、按钮文案与数据表共用。 */
const kKindText: Record<CurveKind, string> = { recorded: "记录", command: "目标" };

/** 面板各状态的稳定标记，供浏览器用例定位（Python Playwright 夹具直接读这些）。 */
export const kCurvesTestIds = {
  panel: "review-curves",
  state: (strKind: string) => `review-curves-state-${strKind}`,
  row: (strStream: CurveStream) => `review-curves-row-${strStream.replace("/", "-")}`,
  path: (strStream: CurveStream, strKind: CurveKind, nDim: number) =>
    `review-curves-path-${strStream.replace("/", "-")}-${strKind}-${nDim}`,
  points: (strStream: CurveStream, strKind: CurveKind, nDim: number) =>
    `review-curves-points-${strStream.replace("/", "-")}-${strKind}-${nDim}`,
  channel: (strStream: CurveStream) => `review-curves-channel-${strStream.replace("/", "-")}`,
  cursor: "review-curves-cursor",
  unaligned: "review-curves-unaligned",
  misaligned: "review-curves-misaligned",
  gaps: "review-curves-gaps",
  table: "review-curves-table",
  hit: "review-curves-hit",
  selected: "review-curves-selected",
  seek: (strStream: CurveStream, strKind: CurveKind) =>
    `review-curves-seek-${strStream.replace("/", "-")}-${strKind}`,
  step: (strStream: CurveStream, strDir: "prev" | "next") =>
    `review-curves-${strDir}-${strStream.replace("/", "-")}`,
} as const;

/** 空播放头的订阅占位：没有播放头时快照永远不变。 */
const kNopSubscribe = () => () => {};

/** 画幅：固定 viewBox，宽度随容器缩放（`preserveAspectRatio="none"`）。 */
const kRowWidth = 1000;
const kRowHeight = 120;
const kPadTop = 10;
const kPadBottom = 10;
/** 每条曲线的线型槽位：记录与目标各占一套，左/右同组颜色一致、线型不同。 */
const kKinds: CurveKind[] = ["recorded", "command"];

interface Range {
  nMin: number;
  nMax: number;
}

function channelRange(arrValues: readonly (number | null)[]): Range | null {
  let nMin = Number.POSITIVE_INFINITY;
  let nMax = Number.NEGATIVE_INFINITY;
  for (const value of arrValues) {
    if (value === null) continue;
    if (value < nMin) nMin = value;
    if (value > nMax) nMax = value;
  }
  if (!Number.isFinite(nMin) || !Number.isFinite(nMax)) return null;
  if (nMin === nMax) {
    const nPad = nMin !== 0 ? Math.abs(nMin) * 0.05 : 0.5;
    return { nMin: nMin - nPad, nMax: nMax + nPad };
  }
  return { nMin, nMax };
}

function xOf(nT: number, jsScale: { nT0: number; nSpan: number }): string {
  return (relativePosition(jsScale, nT) * kRowWidth).toFixed(2);
}

function yOf(value: number, jsRange: Range): string {
  return (kPadTop + (1 - (value - jsRange.nMin) / (jsRange.nMax - jsRange.nMin))
    * (kRowHeight - kPadTop - kPadBottom)).toFixed(2);
}

/**
 * 一条通道的连续段 `d`。
 *
 * `setCut` 是**整份侧车共用**的断点集合（渲染边界只算一次）：每条通道只剩一次
 * O(n) 切段，不再按通道重扫缺口。
 *
 * @param setCut `null` 表示连续性未核验：返回空串（只画点）。
 * @returns 每段一个 `M…L…`；段之间不连。
 */
function channelPath(arrT: readonly number[], arrValues: readonly (number | null)[],
                     setCut: ReadonlySet<number> | null,
                     jsScale: { nT0: number; nSpan: number }, jsRange: Range): string {
  if (setCut === null) return "";
  return segmentsWithCutSet(arrT, setCut, arrValues)
    .map((arrIdx) => arrIdx.map((nIdx, nAt) =>
      `${nAt === 0 ? "M" : "L"}${xOf(arrT[nIdx], jsScale)} ${yOf(arrValues[nIdx] as number, jsRange)}`
    ).join(""))
    .join("");
}

/** 采样点：数量受侧车上限约束；超过 480 点时按步长抽稀，避免 DOM 无谓膨胀。 */
function channelPoints(arrT: readonly number[], arrValues: readonly (number | null)[],
                       jsScale: { nT0: number; nSpan: number }, jsRange: Range) {
  const nStride = Math.max(1, Math.ceil(arrT.length / 480));
  const vsOut: { cx: string; cy: string; nIdx: number }[] = [];
  for (let i = 0; i < arrT.length; i += nStride) {
    const value = arrValues[i];
    if (value === null) continue;
    vsOut.push({ cx: xOf(arrT[i], jsScale), cy: yOf(value, jsRange), nIdx: i });
  }
  return vsOut;
}

/** 播放头游标：只订阅播放头，高频前进时只重渲染这个 `<g>`。 */
const CurveCursorLayer = memo(function CurveCursorLayer({ playhead, jsScale, arrT }: {
  playhead: Playhead | null;
  jsScale: { nT0: number; nSpan: number };
  arrT: readonly number[];
}) {
  // 快照里只放**帧下标**：播放头每帧前进时，快照值不变，React 就不会重渲染。
  // 读取函数只在快照变化时被调用，因此 `read` 里的算术只发生在换帧那一刻。
  const nIndex = useSyncExternalStore(
    playhead ? playhead.subscribe : kNopSubscribe,
    () => {
      if (playhead === null) return -1;
      const jsCursor = resolveCurveCursor(true, arrT, playhead.getSnapshot());
      return jsCursor.kind === "aligned" ? jsCursor.nIndex : -1;
    },
    () => -1,
  );
  if (nIndex < 0 || nIndex >= arrT.length) return null;
  const jsCursor: CurveCursor = { kind: "aligned", nTUs: arrT[nIndex], nIndex };
  const strX = xOf(jsCursor.nTUs, jsScale);
  return <g className="rcv-cursor" data-testid={kCurvesTestIds.cursor}
            transform={`translate(${strX} 0)`} aria-hidden="true">
    <line x1="0" y1={0} x2="0" y2={kRowHeight} />
    <title>{`当前帧 · ${formatCurveUs(jsCursor.nTUs)}`}</title>
  </g>;
});

/**
 * 一行流里的曲线画幅：每种 kind 一张图，dims 各一条线。
 *
 * 这是**纯展示**组件：不含播放头、不含定位回调，`memo` 因此在播放头每帧前进时
 * 都不会重渲染——高频更新只落在游标层（{@link CurveCursorLayer}）。
 */
const StreamPlot = memo(function StreamPlot({ strStream, series, arrT, setCut, bGapsUnknown, jsScale }: {
  strStream: CurveStream;
  series: { kind: CurveKind; dims: string[]; values: (number | null)[][] }[];
  arrT: readonly number[]; setCut: ReadonlySet<number> | null; bGapsUnknown: boolean;
  jsScale: { nT0: number; nSpan: number };
}) {
  return <>{kKinds
    .map((strKind) => series.find((jsSeries) => jsSeries.kind === strKind))
    .filter((jsSeries): jsSeries is NonNullable<typeof jsSeries> => jsSeries !== undefined)
    .map((jsSeries) => <div className="rcv-plot" key={jsSeries.kind}>
    <span className={"rcv-kind rcv-kind-" + jsSeries.kind}>{kKindText[jsSeries.kind]}</span>
    <svg className="rcv-svg" viewBox={`0 0 ${kRowWidth} ${kRowHeight}`}
         preserveAspectRatio="none" role="presentation" focusable="false">
      <line className="rcv-axis" x1={0} y1={kRowHeight / 2} x2={kRowWidth} y2={kRowHeight / 2} />
      {jsSeries.dims.map((strDim, nDim) => {
        const arrValues = jsSeries.values.map((arrRow) => arrRow[nDim] ?? null);
        const jsRange = channelRange(arrValues);
        if (jsRange === null) return null;
        const strD = channelPath(arrT, arrValues, setCut, jsScale, jsRange);
        const vPoints = channelPoints(arrT, arrValues, jsScale, jsRange);
        return <g key={strDim || `dim-${nDim}`} className={`rcv-lane rcv-lane-${nDim % 4}`}>
          {strD !== "" && <path className={`rcv-line rcv-kind-${jsSeries.kind}`}
                                data-testid={kCurvesTestIds.path(strStream, jsSeries.kind, nDim)}
                                d={strD} vectorEffect="non-scaling-stroke" />}
          <g className={`rcv-points rcv-kind-${jsSeries.kind}`}
             data-testid={kCurvesTestIds.points(strStream, jsSeries.kind, nDim)}
             data-gaps={bGapsUnknown ? "unknown" : "known"}>
            {vPoints.map((jsPoint) => <circle key={jsPoint.nIdx} cx={jsPoint.cx} cy={jsPoint.cy} r={1.6} />)}
          </g>
        </g>;
      })}
    </svg>
  </div>)}</>;
});

/** 一行流：左侧流名 + 曲线画幅 + 游标层 + 定位按钮。 */
const StreamRow = memo(function StreamRow({ strStream, strLabel, series, arrT, setCut, bGapsUnknown,
                                            jsScale, playhead, onSeek, onStep }: {
  strStream: CurveStream; strLabel: string;
  series: { kind: CurveKind; dims: string[]; values: (number | null)[][] }[];
  arrT: readonly number[]; setCut: ReadonlySet<number> | null; bGapsUnknown: boolean;
  jsScale: { nT0: number; nSpan: number }; playhead: Playhead | null;
  onSeek?: (nUs: number) => void; onStep?: (nUs: number) => void;
}) {
  const vOrdered = kKinds
    .map((strKind) => series.find((jsSeries) => jsSeries.kind === strKind))
    .filter((jsSeries): jsSeries is NonNullable<typeof jsSeries> => jsSeries !== undefined);
  return <div className="rcv-row" data-testid={kCurvesTestIds.row(strStream)}
              role="group" aria-label={`${strLabel}曲线`}>
    <span className="rcv-row-label">{strLabel}</span>
    <div className="rcv-row-plots">
      <StreamPlot strStream={strStream} series={series} arrT={arrT} setCut={setCut}
                  bGapsUnknown={bGapsUnknown} jsScale={jsScale} />
      {/* 游标叠在画幅上：独立订阅播放头，只重渲染这一条竖线。 */}
      <div className="rcv-cursor-layer" aria-hidden="true">
        <svg className="rcv-svg" viewBox={`0 0 ${kRowWidth} ${kRowHeight}`}
             preserveAspectRatio="none" role="presentation" focusable="false">
          <CurveCursorLayer playhead={playhead} jsScale={jsScale} arrT={arrT} />
        </svg>
      </div>
    </div>
    {onSeek && <StreamActions strStream={strStream} strLabel={strLabel} vKinds={vOrdered.map((jsSeries) => jsSeries.kind)}
                              arrT={arrT} onSeek={onSeek} onStep={onStep} />}
  </div>;
});

/**
 * 定位按钮组：步进从"当前播放头"起算，优先用 ref 里的最新值。
 *
 * 播放头写到 ref 而不是 state，因此按钮文案与步进目标永远是最新一帧，
 * 同时不会牵连整行画幅重渲染。
 */
const StreamActions = memo(function StreamActions({ strStream, strLabel, vKinds, arrT, onSeek, onStep }: {
  strStream: CurveStream; strLabel: string; vKinds: CurveKind[];
  arrT: readonly number[]; onSeek: (nUs: number) => void; onStep?: (nUs: number) => void;
}) {
  const nRef = useRef<number>(arrT[0] ?? 0);
  const fnStep = (nDir: number) => {
    const nNext = stepSample(arrT, nRef.current, nDir);
    if (nNext !== null) { nRef.current = nNext; (onStep ?? onSeek)(nNext); }
  };
  return <div className="rcv-row-actions">
    {vKinds.map((strKind) => <button type="button" key={strKind}
        className="rcv-seek" data-testid={kCurvesTestIds.seek(strStream, strKind)}
        onClick={() => { (onStep ?? onSeek)(nRef.current); }}>
      {`定位到${strLabel}${kKindText[strKind]}帧`}
    </button>)}
    <button type="button" className="rcv-step" data-testid={kCurvesTestIds.step(strStream, "prev")}
            aria-label={`${strLabel}上一帧`} onClick={() => fnStep(-1)}>←</button>
    <button type="button" className="rcv-step" data-testid={kCurvesTestIds.step(strStream, "next")}
            aria-label={`${strLabel}下一帧`} onClick={() => fnStep(1)}>→</button>
  </div>;
});

/** 读数：当前播放头对应的时间与帧号（独立订阅，只有它随播放头重渲染）。 */
const PlayheadReadout = memo(function PlayheadReadout({ playhead, arrT }: {
  playhead: Playhead | null; arrT: readonly number[];
}) {
  const nUs = useSyncExternalStore(
    playhead ? playhead.subscribe : kNopSubscribe,
    () => (playhead ? playhead.getSnapshot() : 0),
    () => 0,
  );
  const nIdx = sampleIndexAt(arrT, nUs);
  return <p className="muted small" role="status" data-testid={kCurvesTestIds.selected}>
    {nIdx === null ? "还没有定位" : `当前帧 · ${formatUs(nUs)} · 第 ${nIdx} 帧`}
  </p>;
});

/** 可展开的数据表：同一份采样的中文表格，不用图形也能读。 */
function CurvesTable({ verified }: { verified: VerifiedCurves }) {
  const jsSidecar = verified.sidecar;
  const nRows = Math.min(jsSidecar.t_us.length, 240);
  return <details className="rcv-table-wrap">
    <summary>{`查看采样数据表（前 ${nRows} 行，共 ${jsSidecar.t_us.length} 帧）`}</summary>
    <div className="rcv-table-scroll">
      <table className="rcv-table" data-testid={kCurvesTestIds.table}>
        <caption>{`第 ${jsSidecar.episode_index} 集曲线采样；时间以本集首帧为 0，单位秒`}</caption>
        <thead>
          <tr>
            <th scope="col">帧</th>
            <th scope="col">时间</th>
            {jsSidecar.series.map((jsSeries) => jsSeries.dims.map((strDim, nDim) =>
              <th scope="col" key={`${jsSeries.stream}-${jsSeries.kind}-${strDim}`}>
                {`${streamLabel(jsSeries.stream)}·${kKindText[jsSeries.kind]}·${strDim || `通道${nDim + 1}`}`}
              </th>))}
          </tr>
        </thead>
        <tbody>
          {Array.from({ length: nRows }, (_, nRow) => <tr key={nRow}>
            <th scope="row">{nRow}</th>
            <td>{(jsSidecar.t_us[nRow] / 1e6).toFixed(3)}</td>
            {jsSidecar.series.map((jsSeries) => jsSeries.dims.map((strDim, nDim) => {
              const value = jsSeries.values[nRow]?.[nDim] ?? null;
              return <td key={`${jsSeries.stream}-${jsSeries.kind}-${strDim}`}>
                {value === null ? "缺值" : value.toFixed(3)}
              </td>;
            }))}
          </tr>)}
        </tbody>
      </table>
    </div>
  </details>;
}

function streamLabel(strStream: CurveStream): string {
  return kStreamRows.find((jsRow) => jsRow.strStream === strStream)?.strLabel ?? strStream;
}

/**
 * 本集审核曲线面板。
 *
 * Props 要点：
 * - `jsState`：`useReviewCurves` 的读取状态；只有 `loaded` 才画图。
 * - `playhead`：与视频/时间轴共用的播放头；为空时不画游标。
 * - `onSeek`：定位回调（暂停并跳到该微秒）；未对齐时面板**不会**调用它。
 */
export const ReviewCurvesPanel = memo(function ReviewCurvesPanel({ jsState, playhead, onSeek }: {
  jsState: CurvesState;
  playhead: Playhead | null;
  onSeek?: (nUs: number) => void;
}) {
  const jsVerified = jsState.kind === "loaded" ? jsState.verified : null;
  const jsSidecar = jsVerified?.sidecar ?? null;
  const arrT = jsSidecar?.t_us ?? [];
  const jsScale = useMemo(() => curveScaleOf(arrT), [arrT]);
  // 缺口投影：整份侧车只算一次（O(n + g)），所有通道与两次重渲染之间共用同一个集合。
  // 旧实现每个通道各扫一遍全部缺口，通道多的集会把渲染线程拖住。
  const vsGaps = jsSidecar?.gaps_us ?? null;
  const setCut = useMemo(() => cutSetOf(arrT, vsGaps), [arrT, vsGaps]);
  // 只有"已证明逐帧一致"才允许游标与定位；`unavailable`（帧时间未到）与
  // `misaligned`（对不上）都静态展示。
  const strAlignment: CurveAlignment = jsVerified?.strAlignment ?? "unavailable";
  const bAligned = strAlignment === "aligned" && jsScale !== null;
  // 连续性：报告显式 gaps_us=null（已核验为"未知"）时只画点，不连线。
  const bDotOnly = jsVerified !== null && !jsVerified.bGapsKnown;
  // 播放头微秒只经 ref 参与事件处理：父层不传微秒，播放每帧前进都不会重渲染整个面板，
  // 只有独立的游标层与下面这行读数会更新。
  const nSeekRef = useRef<number>(0);
  // 事件处理（方向键/点击）需要"此刻"的位置：另起一个不参与渲染的订阅。
  useSyncExternalStore(
    playhead ? playhead.subscribe : kNopSubscribe,
    () => {
      nSeekRef.current = playhead ? playhead.getSnapshot() : 0;
      return 0;
    },
    () => 0,
  );

  const fnKey = useCallback((evt: React.KeyboardEvent<HTMLElement>) => {
    if (!jsScale || !onSeek || !bAligned) return;
    const nStep = evt.key === "ArrowRight" || evt.key === "PageDown" ? 1
      : evt.key === "ArrowLeft" || evt.key === "PageUp" ? -1 : 0;
    if (nStep === 0) return;
    evt.preventDefault();
    const nNext = stepSample(arrT, nSeekRef.current, nStep);
    if (nNext !== null) onSeek(nNext);
  }, [jsScale, onSeek, bAligned, arrT]);

  const fnClick = useCallback((evt: React.MouseEvent<HTMLElement>) => {
    if (!jsScale || !onSeek || !bAligned) return;
    const rect = evt.currentTarget.getBoundingClientRect();
    if (rect.width <= 0) return;
    const nRatio = Math.min(1, Math.max(0, (evt.clientX - rect.left) / rect.width));
    const nIdx = sampleIndexAt(arrT, jsScale.nT0 + nRatio * jsScale.nSpan);
    if (nIdx === null) return;
    onSeek(arrT[nIdx]);
  }, [jsScale, onSeek, bAligned, arrT]);

  return <section className="rcv-panel" data-testid={kCurvesTestIds.panel}
                  aria-label="本集运动曲线">
    <header className="rcv-head">
      <h3>运动曲线</h3>
      {jsSidecar && <span className="rcv-meta mono" title="时间基准来自冻结配置">
        {`${jsSidecar.timebase.reference_stream} · ${jsSidecar.timebase.clock_domain} · ${jsSidecar.timebase.timestamp_kind}`}
      </span>}
      {jsState.kind === "loading" && <span className="muted small" role="status"
            data-testid={kCurvesTestIds.state("loading")}>正在读取曲线…</span>}
    </header>

    {jsState.kind === "hidden" && <p className="muted small" data-testid={kCurvesTestIds.state("hidden")}>
      当前检查没有曲线附件。
    </p>}
    {jsState.kind === "none" && <p className="muted small" data-testid={kCurvesTestIds.state("none")}>
      本集报告没有绑定运动曲线。
    </p>}
    {jsState.kind === "legacy" && <p className="muted small" data-testid={kCurvesTestIds.state("legacy")}>
      这份较早的质检报告没有曲线信息，只能看视频与时间轴。
    </p>}
    {jsState.kind === "unavailable" && <p className="muted small" data-testid={kCurvesTestIds.state("unavailable")}>
      {`本集没有可展示的运动曲线：${unavailableReasonText(jsState.strReason)}。`}
    </p>}
    {jsState.kind === "unverified" && <p className="banner small" role="status"
          data-testid={kCurvesTestIds.state("unverified")}>
      {`本集曲线没通过核对（${jsState.strReason}），这里不展示，以免误导判断。`}
    </p>}
    {jsState.kind === "failed" && <p className="error small" role="alert"
          data-testid={kCurvesTestIds.state("failed")}>
      {`读取曲线失败：${jsState.strReason}`}
    </p>}

    {jsSidecar && jsScale && <div className="rcv-body">
      {strAlignment === "unavailable" && <p className="rcv-warn" role="status"
          data-testid={kCurvesTestIds.unaligned}>
        未验证视频对齐：没有可核对的真实帧时间，曲线不能用于定位视频，游标也不同步。
      </p>}
      {strAlignment === "misaligned" && <p className="rcv-warn" role="status"
          data-testid={kCurvesTestIds.misaligned}>
        未验证视频对齐：真实帧时间与本集采样逐帧对不上，曲线不能用于定位视频，游标也不同步。
      </p>}
      {bDotOnly && <p className="rcv-note" role="status" data-testid={kCurvesTestIds.gaps}>
        连续性未核验：只显示采样点，不连接成线。
      </p>}
      <p className="rcv-legend small muted">
        实线为记录值，虚线为目标值；缺口与缺值处断开。时间为本集首帧起算。
      </p>
      <div className="rcv-rows">
        {kStreamRows.map((jsRow) => {
          const vSeries = jsSidecar.series
            .filter((jsSeries) => jsSeries.stream === jsRow.strStream)
            .map((jsSeries) => ({ kind: jsSeries.kind, dims: jsSeries.dims, values: jsSeries.values }));
          if (vSeries.length === 0) return <div className="rcv-row rcv-row-empty"
              key={jsRow.strStream} data-testid={kCurvesTestIds.channel(jsRow.strStream)}>
            <span className="rcv-row-label">{jsRow.strLabel}</span>
            <p className="muted small" role="status">{`没有${jsRow.strLabel}的数据`}</p>
          </div>;
          return <StreamRow key={jsRow.strStream} strStream={jsRow.strStream} strLabel={jsRow.strLabel}
                            series={vSeries} arrT={arrT} setCut={setCut} bGapsUnknown={bDotOnly}
                            jsScale={jsScale}
                            playhead={bAligned ? playhead : null}
                            onSeek={bAligned ? onSeek : undefined} />;
        })}
      </div>
      <div className="rcv-hit" role="group" tabIndex={bAligned && onSeek ? 0 : -1}
           data-testid={kCurvesTestIds.hit}
           aria-label={bAligned
             ? "曲线定位：方向键逐帧移动，也可以点击选择某一帧"
             : "曲线只读：未验证视频对齐，不能定位视频"}
           onKeyDown={fnKey} onClick={fnClick}>
        <svg viewBox={`0 0 ${kRowWidth} 1`} preserveAspectRatio="none" role="presentation"
             focusable="false"><rect width={kRowWidth} height={1} /></svg>
      </div>
      {bAligned && <PlayheadReadout playhead={playhead} arrT={arrT} />}
      <p className="muted small">
        {`共 ${arrT.length} 帧 · ${jsSidecar.series.length} 条曲线 · 连续性${bDotOnly ? "未核验" : "已核验"}`}
      </p>
      {jsVerified && <CurvesTable verified={jsVerified} />}
    </div>}
  </section>;
});
