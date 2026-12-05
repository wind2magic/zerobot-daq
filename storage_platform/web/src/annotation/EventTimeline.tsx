/**
 * 共享时间轴与事件轨道（docs/lerobot-annotation-design.md §7）。
 *
 * 手势一律吸附到源帧时间戳，保存整数微秒而不是 currentTime 浮点值。
 *
 * - 空白处水平拖动创建区间；不足 kDragThresholdPx 按单击处理，避免误建区间。
 * - 空白处单击定位播放头；"瞬时"模式下单击创建瞬时标记。
 * - 拖动事件实体整体平移，拖动两端手柄调整边界；单击选中后在检查器改标签与备注。
 * - 没有可用标签时先保留选区，等用户装填标签后再落成事件。
 * - 键盘创建与拖拽等价：装填标签后 [ 记起点、] 记终点并创建（起讫同帧不创建、
 *   保留起点），瞬时模式按 P 打点，Escape 取消起点，全部先吸附源帧。
 * - 缩放改的是可视窗口时长，拖动定位仍走同一 us↔px 换算。
 * - 指针事件按帧合并：一次拖动每帧最多提交一次，pointerup 前冲刷最后一条。
 */

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import type { AnnotationEvent, AnnotationLabel } from "../api/client";
import {
  assignTracks,
  focusAfterRemoval,
  formatUs,
  formatTickAt,
  makeIntervalEvent,
  makePointEvent,
  moveEventTo,
  moveTimelineFocus,
  nearestFrameIndex,
  nearestFrameUs,
  nudgeEventEdge,
  resizeEventTo,
  resolveTimelineNavKey,
  sortEvents,
  tickStepUs,
  trackCount,
} from "./model";

type DragMode =
  | { kind: "none" }
  | { kind: "create"; anchorUs: number; endUs: number }
  | { kind: "move"; eventIdx: number; grabUs: number; origin: AnnotationEvent }
  | { kind: "resize"; eventIdx: number; edge: "start" | "end"; origin: AnnotationEvent };

// 拖动超过该像素阈值才算创建手势，否则按单击处理（避免误建区间）。
const kDragThresholdPx = 4;

// 拖动选区时更新画面的最小间隔（毫秒）：视频 seek 是解码器操作，按帧率(60Hz)
// 连续设置 currentTime 会让三路解码排队、画面卡顿。拖动期间只定位焦点画面，
// 60ms（约 16Hz）在单路 seek 下足够连续，松开时再精确落到终点。
const kScrubIntervalMs = 60;

// 轨道几何：与 tokens.css 的 --track-h / --track-pad 同一口径（轨道步长 = 事件块高
// 44 + 行距 8）。这里驱动内容总高与每一层的 top；test_design_tokens.mjs 校验
// 常量与令牌一致，只改一处会让事件块错行。
// 轨道高度按"两行标注词"的事件条定：条高由 --event-h 决定，这里留出条间空隙。
// 步长必须不小于 --event-h：时间范围重叠的事件会分到相邻轨道，步长小于条高时
// 相邻轨道的事件块会纵向叠住（34 vs 44 → 叠 10px），调边界与改标签都点不准。
const kTrackHeightPx = 52;
const kTrackPadPx = 4;

// 事件条颜色按轨道（事件顺序）取色，同屏内相邻事件范围颜色不同；标签色仍由标签预设
// 维护（用于标签列表），事件条不复用标签色。色值取 tokens.css 的 --ev-1 .. --ev-10
// 与 -bg/-bg-alt 底纹变量（明暗双主题 + reduced-transparency 接管），JS 只引用变量名。
const kEventPaletteCount = 10;

/**
 * 取某轨道的调色板变量名。
 *
 * @param nIdx 事件在排序后的下标，按 kEventPaletteCount 循环取槽。
 * @returns 描边色与底纹的 CSS 变量引用；奇数下标用 -alt 底纹。
 */
const fnEventPaletteVars = (
  nIdx: number,
): { strColorVar: string; strBgVar: string } => {
  const nSlot = (nIdx % kEventPaletteCount) + 1;
  return {
    strColorVar: `var(--ev-${nSlot})`,
    strBgVar: `var(--ev-${nSlot}-bg${nIdx % 2 === 1 ? "-alt" : ""})`,
  };
};

/**
 * 调度一次帧回调。
 *
 * @param fn 待执行回调；同一帧内只保留最后一个待办。
 * @returns 帧句柄，供 cancelFrame 取消。
 * @note 浏览器用 rAF；node 契约测试没有 rAF，退化为 0 延迟定时器，不改变合并语义。
 */
const scheduleFrame = (fn: () => void): number =>
  typeof requestAnimationFrame === "function"
    ? requestAnimationFrame(fn)
    : (setTimeout(fn, 0) as unknown as number);

/**
 * 取消已调度的帧回调。
 *
 * @param nId scheduleFrame 返回的句柄。
 */
const cancelFrame = (nId: number): void => {
  if (typeof cancelAnimationFrame === "function") cancelAnimationFrame(nId);
  else clearTimeout(nId);
};

/**
 * 时间轴：总览、标尺、刻度与事件条。
 *
 * - 事件条按源帧吸附，位置只走 transform；宽度用 width（scaleX 会拉伸边框与文字）。
 * - 列表语义用 listbox/option + roving tabindex：方向键移动焦点，Enter/Space 选中，
 *   焦点始终留在 [0, n-1] 内，删除后回落到后继项。
 * - 只读时手势全部关闭；箭头键除外，标尺定位与键盘导航始终可用。
 *
 * Props 要点：
 * - events / labels / frames / durationUs：渲染与吸附依据；frames 是源帧时间戳（微秒）。
 * - currentUs：播放头（微秒），由上层持有。
 * - editable：为假时不响应创建、平移与改标签。
 * - selectedId / draftKind：选中项与当前新建手势类型（区间或瞬时）。
 * - onEventsChange：第二个参数为 true 表示同一手势内的连续变更，调用方应合并成
 *   一条撤销记录，而不是每个 pointermove 入栈一次。
 * - onGestureStart：pointerdown 时调用，调用方据此重置撤销合并状态。
 * - onPendingSelection：没有可用标签时把选区交给调用方保留，null 表示清除。
 * - onSeek：定位播放头，拖动时全部相机跟随。
 * - onLabelChange：事件条菜单里直接改标签，不必去右侧检查器。
 * - onRevealEvent：选中事件时把画面定位到它的起点。
 * - armedLabelId：已装填的标签，为 null 时新选区走待定路径。
 */
export function EventTimeline({
  events,
  labels,
  durationUs,
  frames,
  currentUs,
  editable,
  selectedId,
  draftKind,
  onEventsChange,
  onSelect,
  onSeek,
  onGestureStart,
  onPendingSelection,
  onLabelChange,
  onRevealEvent,
  armedLabelId,
}: {
  events: AnnotationEvent[];
  labels: AnnotationLabel[];
  durationUs: number;
  frames: number[];
  currentUs: number;
  editable: boolean;
  selectedId: string | null;
  // 当前新建手势的类型：区间或瞬时（由顶部工具栏切换）。
  draftKind: "interval" | "point";
  onEventsChange: (next: AnnotationEvent[], bCoalesce?: boolean) => void;
  onSelect: (id: string | null) => void;
  // 点击或拖动标尺定位播放头；拖动时全部相机跟随（§7）。
  onSeek: (us: number) => void;
  onGestureStart: () => void;
  onPendingSelection: (
    selection: { kind: "interval" | "point"; startUs: number; endUs: number } | null,
  ) => void;
  onLabelChange: (strEventId: string, strLabelId: string) => void;
  onRevealEvent?: (us: number) => void;
  // 装填标签；null 表示未装填，新选区走待定路径。装填入口在右侧与 1–9 快捷键。
  armedLabelId: string | null;
}) {
  const trackRef = useRef<HTMLDivElement>(null);
  const [width, setWidth] = useState(0);
  // 手势状态放在 ref：pointerup 与 pointerdown 是两次独立的事件任务，快速单击时
  // React 可能尚未提交因 pointerdown 触发的重渲染，此时从 state 闭包读到的仍是
  // 旧值（kind==="none"），单击会被静默丢弃。ref 在同一事件序列内立即可见。
  const dragRef = useRef<DragMode>({ kind: "none" });
  // 预览带是纯视觉状态，允许滞后一帧。
  const [preview, setPreview] = useState<{ anchorUs: number; endUs: number } | null>(null);
  // 点击事件条弹出的标签菜单（fixed 定位到事件条下方），直接改标签。
  const [menu, setMenu] = useState<
    { strEventId: string; nX: number; nY: number; bAbove: boolean } | null
  >(null);
  const refMenu = useRef<HTMLDivElement>(null);

  // 菜单打开时：Escape 关闭；点菜单外关闭（不再用盖住整页的 backdrop）。
  useEffect(() => {
    if (menu === null) return;
    const fnKey = (e: KeyboardEvent) => {
      if (e.key !== "Escape") return;
      e.stopPropagation();
      setMenu(null);
    };
    const fnOutside = (e: PointerEvent) => {
      const el = refMenu.current;
      if (el !== null && !el.contains(e.target as Node)) setMenu(null);
    };
    window.addEventListener("keydown", fnKey);
    document.addEventListener("pointerdown", fnOutside, true);
    return () => {
      window.removeEventListener("keydown", fnKey);
      document.removeEventListener("pointerdown", fnOutside, true);
    };
  }, [menu]);
  // 键盘创建区间或瞬时标记：[ 记起点、] 记终点并创建、瞬时模式 P 直接打点、
  // Escape 取消起点。只在可编辑且已装填标签时生效；起终点经 makeIntervalEvent /
  // makePointEvent 吸附源帧，与 pointer 拖拽同一创建链路，不另造吸附逻辑。
  const onTrackKeyDown = (e: React.KeyboardEvent<HTMLDivElement>) => {
    if (!editable || armedLabelId === null) return;
    if (e.ctrlKey || e.metaKey || e.altKey) return;
    if (e.key === "Escape") {
      if (anchorKeyUs === null) return;
      e.preventDefault();
      e.stopPropagation();
      setAnchorKeyUs(null);
      return;
    }
    if (e.key === "[") {
      e.preventDefault();
      e.stopPropagation();
      setAnchorKeyUs(nearestFrameUs(frames, currentUs));
      return;
    }
    if (e.key === "]") {
      e.preventDefault();
      e.stopPropagation();
      if (anchorKeyUs === null) return;
      const endUs = nearestFrameUs(frames, currentUs);
      // 起讫吸到同一帧（或终点在起点之前由 makeIntervalEvent 换序后退化）时不创建：
      // 与 pointer 手势的"拖动过阈值才建区间"同一口径，保留起点让用户继续移动播放头。
      if (Math.min(anchorKeyUs, endUs) === Math.max(anchorKeyUs, endUs)) return;
      onGestureStart();
      onEventsChange([...events, makeIntervalEvent(frames, anchorKeyUs, endUs, armedLabelId)]);
      setAnchorKeyUs(null);
      onPendingSelection(null);
      return;
    }
    if ((e.key === "p" || e.key === "P") && draftKind === "point") {
      e.preventDefault();
      e.stopPropagation();
      onGestureStart();
      onEventsChange([...events, makePointEvent(frames, currentUs, armedLabelId)]);
      onPendingSelection(null);
    }
  };

  // 起点缓存只在"区间"模式下有意义：切到瞬时/只读/取消装填时清掉，避免陈旧起点
  // 在恢复装填后被误当成新区间的起点。
  useEffect(() => {
    if (draftKind !== "interval" || !editable || armedLabelId === null) setAnchorKeyUs(null);
  }, [draftKind, editable, armedLabelId]);

  // 拖动选区时的定位节流：每个 rAF 都 seek 三路视频会让解码器排队，拖动越快越卡。
  // 10Hz 左右更新画面，松开时再精确落到终点；时间轴与选区本身不受此限制。
  const tpScrubRef = useRef(0);
  // 缩放：可视窗口覆盖的时长（微秒）。等于总时长时为全览。
  const [spanUs, setSpanUs] = useState(0);
  const [viewStartUs, setViewStartUs] = useState(0);
  // roving tabindex 的下标（§9）：列表里只有一项 tabIndex=0，其余为 -1；方向键/Home/End
  // 移动它。用下标而非 event_id，避免排序变化导致"再无 tabbable 项"。
  const [rovingIdx, setRovingIdx] = useState(0);
  const itemRefs = useRef<(HTMLDivElement | null)[]>([]);
  // 手势起点缓存的视口左边界。pointermove 每次重读 getBoundingClientRect 会在写入
  // 预览与事件样式之后强制同步布局；拖拽期间轨道不会水平移动（纵向滚动不影响
  // clientX），pointerdown 时取一次即可。
  const gestureLeftRef = useRef(0);
  // pointermove 合并：指针事件频率可高于帧率，逐事件置位会让一帧内提交多次。
  // 待办只保留最后一次移动，由 requestAnimationFrame 统一执行，每帧最多一次
  // React 置位/提交。pointerup 前冲刷最后一条，终点不会停在倒数第二个采样点。
  const frameRef = useRef<number | null>(null);
  const pendingMoveRef = useRef<(() => void) | null>(null);
  // 键盘创建：[ 键记下的区间起点（吸附后的整数微秒）；null 表示未记起点。
  const [anchorKeyUs, setAnchorKeyUs] = useState<number | null>(null);

  const scheduleMove = useCallback((fn: () => void) => {
    pendingMoveRef.current = fn;
    if (frameRef.current !== null) return;
    frameRef.current = scheduleFrame(() => {
      frameRef.current = null;
      const fnLatest = pendingMoveRef.current;
      pendingMoveRef.current = null;
      fnLatest?.();
    });
  }, []);

  const flushMove = useCallback(() => {
    if (frameRef.current === null) return;
    cancelFrame(frameRef.current);
    frameRef.current = null;
    const fnLatest = pendingMoveRef.current;
    pendingMoveRef.current = null;
    fnLatest?.();
  }, []);

  // 拖动选区时的画面定位：按 kScrubIntervalMs 节流，bForce 用于按下与松开
  // （首帧和终点必须精确，不能因为节流而停在上一帧）。
  const scrubTo = useCallback((us: number, bForce = false) => {
    const nNow = performance.now();
    if (!bForce && nNow - tpScrubRef.current < kScrubIntervalMs) return;
    tpScrubRef.current = nNow;
    onSeek(us);
  }, [onSeek]);

  const cancelMove = useCallback(() => {
    if (frameRef.current !== null) cancelFrame(frameRef.current);
    frameRef.current = null;
    pendingMoveRef.current = null;
  }, []);

  // 组件卸载时取消在途帧回调：手势未结束就切页时不应再触碰已卸载的组件状态。
  useEffect(() => cancelMove, [cancelMove]);

  const totalUs = durationUs > 0 ? durationUs : (frames[frames.length - 1] ?? 0);
  const effectiveSpan = spanUs > 0 ? Math.min(spanUs, totalUs) : totalUs;
  // 缩放统一入口：nextSpan 是新的可视时长，中心默认当前播放头。
  const fnZoomTo = useCallback((nextSpan: number, optCenter = currentUs) => {
    const nNext = Math.max(totalUs * 0.05, Math.min(totalUs, nextSpan));
    setSpanUs(nNext >= totalUs ? 0 : nNext);
    setViewStartUs(nNext >= totalUs ? 0 : Math.max(0, Math.min(
      optCenter - nNext / 2, totalUs - nNext)));
  }, [currentUs, totalUs]);
  // 容器宽度跟踪（缩放与换算都依赖它）。
  useEffect(() => {
    const el = trackRef.current;
    if (el === null) return;
    const measure = () => setWidth(el.clientWidth);
    measure();
    const observer = new ResizeObserver(measure);
    observer.observe(el);
    return () => observer.disconnect();
  }, []);

  // 播放头移出可视窗口时平移窗口，让当前位置始终可见（缩放后的必要行为）。
  useEffect(() => {
    if (effectiveSpan >= totalUs) {
      if (viewStartUs !== 0) setViewStartUs(0);
      return;
    }
    if (currentUs < viewStartUs || currentUs > viewStartUs + effectiveSpan) {
      const next = Math.min(
        Math.max(0, currentUs - effectiveSpan * 0.4),
        Math.max(0, totalUs - effectiveSpan),
      );
      setViewStartUs(next);
    }
  }, [currentUs, effectiveSpan, totalUs, viewStartUs]);

  // 可视窗口内的时间 → 像素。
  const usPerPx = effectiveSpan / Math.max(1, width);
  const toPx = useCallback(
    (us: number) => (us - viewStartUs) / Math.max(1, usPerPx),
    [usPerPx, viewStartUs],
  );
  const pxToUs = useCallback(
    (px: number) => viewStartUs + px * usPerPx,
    [usPerPx, viewStartUs],
  );

  const sorted = useMemo(() => sortEvents(events), [events]);
  const vSorted = sorted;
  const nNextIdx = vSorted.findIndex((ev) => ev.start_us > currentUs + 1);
  const nPrevIdx = (() => {
    for (let i = vSorted.length - 1; i >= 0; i -= 1) {
      if (vSorted[i].start_us < currentUs - 1) return i;
    }
    return -1;
  })();
  const vOutside = vSorted.filter(
    (ev) => ev.end_us < viewStartUs || ev.start_us > viewStartUs + effectiveSpan);
  const fnGoEvent = (nIdx: number) => {
    const ev = vSorted[nIdx];
    if (ev === undefined) return;
    onSelect(ev.event_id);
    onRevealEvent?.(ev.start_us);
    setViewStartUs(Math.max(0, Math.min(
      ev.start_us - effectiveSpan / 2, totalUs - effectiveSpan)));
  };
  const refOverview = useRef<HTMLDivElement>(null);
  const fnOverviewTo = (clientX: number) => {
    const el = refOverview.current;
    if (el === null) return;
    const rect = el.getBoundingClientRect();
    const dFrac = Math.max(0, Math.min(1, (clientX - rect.left) / Math.max(1, rect.width)));
    // 总览拖动同时把播放头放到指针处：否则“播放头跟随窗口”的自动校正会立刻
    // 把刚平移的窗口拉回播放头，用户看到总览点击无效。
    onSeek(dFrac * totalUs);
    setViewStartUs(Math.max(0, Math.min(
      dFrac * totalUs - effectiveSpan / 2, totalUs - effectiveSpan)));
  };

  const tracks = useMemo(() => assignTracks(sorted), [sorted]);
  const nTracks = Math.max(1, trackCount(tracks));
  // 轨道区内容总高（px）。CSS 侧 .timeline-track 的 max-height 只留约 4 层轨道，更多
  // 轨道时区内纵向滚动；行内高度给出真实内容高，滚动容器才知道可滚动范围。
  const nContentPx = nTracks * kTrackHeightPx + kTrackPadPx * 2;

  // roving 下标越界（事件被删除/选中变化）时收敛到合法范围，保证总有一项可 Tab 到达。
  useEffect(() => {
    if (sorted.length === 0) {
      if (rovingIdx !== 0) setRovingIdx(0);
      return;
    }
    if (rovingIdx > sorted.length - 1) setRovingIdx(sorted.length - 1);
  }, [rovingIdx, sorted.length]);

  // 删除后焦点回落到邻项（§9）：若原本聚焦的事件已不在列表，把 roving 焦点移到其原下标处
  //（删除后即后继项），仍留在列表内；列表清空则焦点自然离开。
  const focusedIdRef = useRef<string | null>(null);
  useEffect(() => {
    const strFocused = focusedIdRef.current;
    if (strFocused === null) return;
    if (sorted.some((ev) => ev.event_id === strFocused)) return;
    focusedIdRef.current = null;
    const nNext = focusAfterRemoval(rovingIdx, sorted.length);
    if (nNext >= 0) {
      setRovingIdx(nNext);
      itemRefs.current[nNext]?.focus();
    }
  }, [sorted, rovingIdx]);

  // 事件项键盘导航（§9）：方向键/Home/End 移动 roving 焦点，Enter/Space 选择（选中=焦点项）。
  // 列表为空不处理；焦点始终留在 [0,n-1]，绝不跑出列表。
  const onItemKeyDown = (e: React.KeyboardEvent<HTMLDivElement>, nIdx: number) => {
    if (e.key === "Enter" && e.shiftKey && editable) {
      e.preventDefault();
      e.stopPropagation();
      onSelect(sorted[nIdx].event_id);
      onRevealEvent?.(sorted[nIdx].start_us);
      fnOpenMenu(sorted[nIdx], itemRefs.current[nIdx]);
      return;
    }
    const strKey = resolveTimelineNavKey(e.key);
    if (strKey === "") return;
    e.preventDefault();
    focusedIdRef.current = sorted[nIdx].event_id;
    if (strKey === "Enter" || strKey === " ") {
      // 只对"选择"分支阻断冒泡：工作台在 window 上监听空格（播放/暂停）与 Delete，
      // 事件项里的空格若不拦住，会被再当成播放/暂停（一次按键两件事）。
      e.stopPropagation();
      onSelect(sorted[nIdx].event_id);
      onRevealEvent?.(sorted[nIdx].start_us);
      return;
    }
    const nNext = moveTimelineFocus(nIdx, sorted.length, strKey);
    if (nNext < 0) return;
    setRovingIdx(nNext);
    focusedIdRef.current = sorted[nNext].event_id;
    onSelect(sorted[nNext].event_id);
    itemRefs.current[nNext]?.focus();
  };

  // 点击/拖动标尺定位播放头（§7：拖动播放头时全部相机定位）。
  // 画布指针事件：区分"创建"与"单击选空白"。
  const onCanvasDown = (e: React.PointerEvent<HTMLDivElement>) => {    if (!editable) return;
    onGestureStart();
    const rect = e.currentTarget.getBoundingClientRect();
    gestureLeftRef.current = rect.left;
    const us = pxToUs(e.clientX - rect.left);
    e.currentTarget.setPointerCapture(e.pointerId);
    dragRef.current = { kind: "create", anchorUs: us, endUs: us };
    setPreview({ anchorUs: us, endUs: us });
    setMenu(null);
    onSelect(null);
    // 拖动选区的同时把画面定位到指针时刻：所见画面与选区起点一致。
    scrubTo(us, true);
  };

  const onCanvasMove = (e: React.PointerEvent<HTMLDivElement>) => {
    const drag = dragRef.current;
    if (drag.kind !== "create") return;
    // 只读缓存的左边界：这里每帧最多执行一次，且不触发同步布局。
    const endUs = pxToUs(e.clientX - gestureLeftRef.current);
    dragRef.current = { ...drag, endUs };
    scheduleMove(() => {
      // 手势可能在同一帧内结束：pointerup 已把 drag 置 none 时不再写预览。
      if (dragRef.current.kind !== "create") return;
      setPreview({ anchorUs: drag.anchorUs, endUs });
      // 指针移动时同步跟随：拖动区间过程中视频按指针位置逐帧定位（画面伴随拖动）。
      // 按 kScrubIntervalMs 节流，避免高速拖动时三路视频 seek 排队造成卡顿。
      scrubTo(endUs);
    });
  };

  const onCanvasUp = () => {
    const drag = dragRef.current;
    if (drag.kind !== "create") return;
    cancelMove();
    dragRef.current = { kind: "none" };
    setPreview(null);
    if (!editable) return;
    // 以最后一次指针移动的终点为准（预览带所见即所得）；pointerup 的坐标在某些
    // 输入路径（合成事件/触控取消）可能停在起点，不能据此把拖拽误判为单击。
    const endUs = drag.endUs;
    // 松开时强制定位到终点：节流可能吞掉了最后一次移动，不能让画面停在上一帧。
    scrubTo(endUs, true);
    const nSpanPx = Math.abs(toPx(endUs) - toPx(drag.anchorUs));
    const labelId = armedLabelId;
    if (nSpanPx < kDragThresholdPx) {
      // 单击空白 = 定位播放头（逐帧查看）。瞬时标记只在"瞬时"模式下创建，
      // 避免"只是点一下看画面"却被塞进一个事件。
      if (draftKind === "point") {
        if (labelId !== null) {
          onEventsChange([...events, makePointEvent(frames, endUs, labelId)]);
          onPendingSelection(null);
        } else {
          onPendingSelection({ kind: "point", startUs: endUs, endUs });
        }
      } else {
        onSeek(endUs);
        onSelect(null);
        onPendingSelection(null);
      }
      return;
    }
    if (draftKind !== "interval") return;
    if (labelId !== null) {
      onEventsChange([...events, makeIntervalEvent(frames, drag.anchorUs, endUs, labelId)]);
      onPendingSelection(null);
    } else {
      // 还没有标签：先保留选区，由调用方提示"选择标签创建事件"，
      // 不静默丢弃用户刚拖出来的时间范围。
      onPendingSelection({
        kind: "interval",
        startUs: Math.min(drag.anchorUs, endUs),
        endUs: Math.max(drag.anchorUs, endUs),
      });
    }
  };

  // 打开标签菜单：只由显式动作触发（双击、右键、条上 caret），单击不再弹菜单。
  const fnOpenMenu = (ev: AnnotationEvent, el: HTMLElement | null) => {
    if (el === null) return;
    const rect = el.getBoundingClientRect();
    const bAbove = rect.bottom + 240 > window.innerHeight;
    setMenu({
      strEventId: ev.event_id,
      nX: Math.max(8, Math.min(rect.left, window.innerWidth - 240)),
      nY: bAbove ? rect.top - 6 : rect.bottom + 4,
      bAbove,
    });
  };

  // 事件实体单击 = 选中 + 把画面带到起点；读操作不再附带一个写菜单。
  const onEventDown = (e: React.PointerEvent<HTMLElement>, nIdx: number) => {
    // 阻止冒泡，否则画布会把这次按下当成"新建区间"的起点。
    e.stopPropagation();
    const ev = sorted[nIdx];
    onSelect(ev.event_id);
    onRevealEvent?.(ev.start_us);
    if (!editable) return;
    // 平移手势：捕获必须挂在轨道容器，拖动中事件块会重排（React 重挂），
    // 挂在事件块上会丢失 pointer capture，手势卡死。
    const el = trackRef.current;
    if (el === null) return;
    el.setPointerCapture(e.pointerId);
    const rect = el.getBoundingClientRect();
    gestureLeftRef.current = rect.left;
    dragRef.current = {
      kind: "move",
      eventIdx: nIdx,
      grabUs: pxToUs(e.clientX - rect.left) - ev.start_us,
      origin: ev,
    };
  };

  const onEventMove = (e: React.PointerEvent<HTMLElement>) => {
    const drag = dragRef.current;
    if (drag.kind !== "move" && drag.kind !== "resize") return;
    const us = pxToUs(e.clientX - gestureLeftRef.current);
    // 合并到下一帧执行：一次拖动只按帧提交，pointermove 再密集也不会放大提交次数。
    scheduleMove(() => {
      // 手势在此期间可能已结束（pointerup 已冲刷并把 drag 置 none）。
      const current = dragRef.current;
      if (current.kind !== "move" && current.kind !== "resize") return;
      const next = [...sorted];
      const nIdx = next.findIndex((ev) => ev.event_id === drag.origin.event_id);
      if (nIdx < 0) return;
      if (drag.kind === "move") {
        next[nIdx] = moveEventTo(frames, drag.origin, us - drag.grabUs, totalUs);
      } else {
        next[nIdx] = resizeEventTo(frames, drag.origin, drag.edge, us, totalUs);
      }
      // 一次拖动产生大量 pointermove：标记为合并变更，只留一条撤销记录。
      onEventsChange(next, true);
    });
  };

  const onEventUp = () => {
    if (dragRef.current.kind === "move" || dragRef.current.kind === "resize") {
      // 先把最后一帧的移动提交掉，再结束手势（否则终点少一帧）。
      flushMove();
      dragRef.current = { kind: "none" };
    }
  };

  // 指针捕获统一挂在轨道上，move/up 都先落到这里再按手势类型分发。
  // 事件块/手柄自身的 move/up 因此不再需要监听（避免同一手势两条处理路径）。
  const onTrackMove = (e: React.PointerEvent<HTMLDivElement>) => {
    const drag = dragRef.current;
    if (drag.kind === "create") {
      onCanvasMove(e);
    } else if (drag.kind === "move" || drag.kind === "resize") {
      onEventMove(e);
    }
  };

  const onTrackUp = () => {
    const drag = dragRef.current;
    if (drag.kind === "create") {
      onCanvasUp();
    } else if (drag.kind === "move" || drag.kind === "resize") {
      onEventUp();
    }
  };

  const strMenuLabelId = menu === null
    ? ""
    : sorted.find((ev) => ev.event_id === menu.strEventId)?.label_id ?? "";

  const onHandleDown = (
    e: React.PointerEvent<HTMLElement>,
    nIdx: number,
    edge: "start" | "end",
  ) => {
    if (!editable) return;
    // 手柄按下只调整该端，不打开标签菜单、也不新建区间。
    e.stopPropagation();
    const el = trackRef.current;
    if (el === null) return;
    cancelMove();
    onGestureStart();
    const rect = el.getBoundingClientRect();
    gestureLeftRef.current = rect.left;
    el.setPointerCapture(e.pointerId);
    onSelect(sorted[nIdx].event_id);
    dragRef.current = {
      kind: "resize", eventIdx: nIdx, edge, origin: sorted[nIdx],
    };
  };

  const onHandleKeyDown = (
    e: React.KeyboardEvent<HTMLElement>,
    nIdx: number,
    edge: "start" | "end",
  ) => {
    if (!editable) return;
    const nDir = e.key === "ArrowLeft" ? -1 : e.key === "ArrowRight" ? 1 : 0;
    if (nDir === 0) return;
    e.preventDefault();
    e.stopPropagation();
    const ev = sorted[nIdx];
    const next = nudgeEventEdge(frames, ev, edge, nDir * (e.shiftKey ? 10 : 1), totalUs);
    onEventsChange(events.map((item) => (item.event_id === ev.event_id ? next : item)));
    onSelect(ev.event_id);
  };

  // 标尺刻度。
  const step = tickStepUs(effectiveSpan, width, 68);
  const vTicks: number[] = [];
  if (step > 0 && width > 0) {
    const nFirst = Math.ceil(viewStartUs / step) * step;
    for (let us = nFirst; us <= viewStartUs + effectiveSpan; us += step) {
      vTicks.push(us);
    }
  }

  return (
    <div className="timeline-wrap">
      {/* 标签不在时间轴上方重复展示（标签清单与装填在右侧「标签预设」+ 1–9 快捷键，
          见 Annotation 的装填胶囊）；时间轴只留手势工具与轨道。 */}
      <div className="timeline-toolbar">
        <span className="muted">时间轴</span>
        <label className="zoom">
          缩放
          <button
            type="button"
            className="zoom-btn"
            aria-label="缩小时间轴"
            onClick={() => fnZoomTo(effectiveSpan * 1.6)}
          >
            −
          </button>
          <input
            type="range"
            min={0}
            max={100}
            aria-label="时间轴缩放（向右放大）"
            title="向右放大，向左缩小"
            value={100 - zoomPercent(effectiveSpan, totalUs)}
            onChange={(e) => {
              const nZoom = 100 - Number(e.target.value);
              fnZoomTo(totalUs * (0.05 + (nZoom / 100) * 0.95));
            }}
          />
          <button
            type="button"
            className="zoom-btn"
            aria-label="放大时间轴"
            onClick={() => fnZoomTo(effectiveSpan / 1.6)}
          >
            +
          </button>
        </label>
        <span className="mono time-readout" title="当前时间（整数微秒）">
          {formatUs(currentUs)}
          <span className="muted" title={`${Math.round(currentUs)} µs`}>
            {" · "}
            {nearestFrameIndex(frames, currentUs) >= 0
              ? `#${nearestFrameIndex(frames, currentUs)}`
              : "—"}
          </span>
        </span>
        <button
          onClick={() => {
            setSpanUs(0);
            setViewStartUs(0);
          }}
          disabled={effectiveSpan >= totalUs}
          title={effectiveSpan >= totalUs ? "已显示全部时间" : "显示全部时间"}
        >
          全览
        </button>
        <button
          type="button"
          className="zoom-btn"
          aria-label="上一事件"
          disabled={nPrevIdx < 0}
          onClick={() => fnGoEvent(nPrevIdx)}
        >
          ‹
        </button>
        <button
          type="button"
          className="zoom-btn"
          aria-label="下一事件"
          disabled={nNextIdx < 0}
          onClick={() => fnGoEvent(nNextIdx)}
        >
          ›
        </button>
        {vOutside.length > 0 && (
          <button
            type="button"
            className="link small"
            onClick={() => {
              const ev = vOutside[0];
              fnGoEvent(vSorted.findIndex((x) => x.event_id === ev.event_id));
            }}
          >
            {vOutside.length} 个事件在窗口外 →
          </button>
        )}
        {events.length === 0 && (
          <span className="muted small timeline-empty-hint">
            {draftKind === "point" ? "单击轨道创建瞬时标记" : "轨道空白处拖出区间"}
          </span>
        )}
      </div>

      {/* 整段总览：事件缩略 + 当前窗口；拖动/点击总览平移可视窗口。 */}
      <div
        className="timeline-overview"
        ref={refOverview}
        role="slider"
        aria-label="时间轴总览（拖动平移窗口）"
        aria-valuemin={0}
        aria-valuemax={Math.round(totalUs / 1000)}
        aria-valuenow={Math.round(viewStartUs / 1000)}
        tabIndex={0}
        onPointerDown={(e) => {
          e.currentTarget.setPointerCapture(e.pointerId);
          fnOverviewTo(e.clientX);
        }}
        onPointerMove={(e) => {
          if (!e.currentTarget.hasPointerCapture(e.pointerId)) return;
          fnOverviewTo(e.clientX);
        }}
        onKeyDown={(e) => {
          const nDir = e.key === "ArrowLeft" ? -1 : e.key === "ArrowRight" ? 1 : 0;
          if (nDir === 0) return;
          e.preventDefault();
          const nStep = effectiveSpan * 0.15;
          setViewStartUs(Math.max(0, Math.min(
            viewStartUs + nDir * nStep, totalUs - effectiveSpan)));
        }}
      >
        {vSorted.map((ev, nIdx) => {
          const label = labels.find((l) => l.label_id === ev.label_id);
          // 总览缩略条：自定义标签色沿用标签色（纯色无透明度，暗色可直接渲染）；
          // 默认按轨道取调色板令牌，与下方事件条同一语义。
          const color = label?.color && /^#[0-9a-f]{6}$/i.test(label.color)
            ? label.color
            : fnEventPaletteVars(nIdx).strColorVar;
          const left = (ev.start_us / Math.max(1, totalUs)) * 100;
          const width = ev.kind === "point"
            ? 0.8
            : Math.max(0.6, ((ev.end_us - ev.start_us) / Math.max(1, totalUs)) * 100);
          return (
            <span
              key={`o${ev.event_id}`}
              className="overview-event"
              style={{ left: `${left}%`, width: `${width}%`, background: color }}
            />
          );
        })}
        <span
          className="overview-window"
          style={{
            left: `${(viewStartUs / Math.max(1, totalUs)) * 100}%`,
            width: `${(effectiveSpan / Math.max(1, totalUs)) * 100}%`,
          }}
        />
      </div>

      <div
        className="timeline-ruler"
        style={{ position: "relative" }}
        onPointerDown={(e) => {
          // 标尺可点击/拖动定位播放头（吸附到源帧）。
          const el = trackRef.current;
          const rect = (el ?? e.currentTarget).getBoundingClientRect();
          gestureLeftRef.current = rect.left;
          e.currentTarget.setPointerCapture(e.pointerId);
          scrubTo(nearestFrameUs(frames, pxToUs(e.clientX - rect.left)), true);
        }}
        onPointerMove={(e) => {
          if (!e.currentTarget.hasPointerCapture(e.pointerId)) return;
          // 与事件块/画布同一口径：按帧合并 + 复用 pointerdown 缓存的左边界，
          // 拖动定位播放头时每帧最多一次定位写入，也不强制同步布局。
          const us = nearestFrameUs(frames, pxToUs(e.clientX - gestureLeftRef.current));
          // 与选区拖动同一节流：标尺快速拖动也不逐帧 seek，避免画面一顿一顿。
          scheduleMove(() => scrubTo(us));
        }}
      >
        {vTicks.map((us) => (
          <span
            key={us}
            className="tick"
            // 刻度也用 transform 定位（含 CSS 里的 -50% 居中）：缩放/平移时不触发布局。
            style={{ transform: `translateX(${toPx(us)}px) translateX(-50%)` }}
            aria-hidden="true"
          >
            {formatTickAt(us, step)}
          </span>
        ))}
        <span
          className="playhead"
          style={{ transform: `translateX(${toPx(currentUs)}px)` }}
          aria-hidden="true"
        />
      </div>

      <div
        ref={trackRef}
        className={"timeline-track" + (editable ? " editable" : "")}
        style={{ height: `${nContentPx}px` }}
        // 事件列表语义（§9）：listbox/option + roving tabindex，读屏可枚举并知选中态。
        // roving 项可聚焦，方向键移动时浏览器原生 scroll-into-view 会把被裁的轨道滚进
        // 视野；纵向滚动由 overflow-y:auto + touch-action:pan-y 放行（.event 保持 none）。
        role="listbox"
        aria-label="事件列表"
        aria-multiselectable={false}
        onKeyDown={onTrackKeyDown}
        onPointerDown={onCanvasDown}
        onPointerMove={onTrackMove}
        onPointerUp={onTrackUp}
        onPointerCancel={() => {
          cancelMove();
          dragRef.current = { kind: "none" };
          setPreview(null);
        }}
        onLostPointerCapture={() => {
          // 捕获被系统释放（指针取消/设备断开的补充路径）：结束手势，避免旧的 grabUs
          // 在之后的 pointermove 上继续平移事件。正常 pointerup 时 dragRef 已是 none。
          const drag = dragRef.current;
          if (drag.kind === "move" || drag.kind === "resize") {
            flushMove();
            dragRef.current = { kind: "none" };
          } else if (drag.kind === "create") {
            cancelMove();
            dragRef.current = { kind: "none" };
            setPreview(null);
          }
        }}
      >
        {/* 刻度竖线（背景层）。高度取内容总高而非 bottom:0：轨道已是滚动容器，
            绝对定位的包含块是可视内边距盒，bottom:0 只会画到首屏。 */}
        {vTicks.map((us) => (
          <span
            key={`g${us}`}
            className="grid-line"
            style={{ transform: `translateX(${toPx(us)}px)`, height: `${nContentPx}px` }}
            aria-hidden="true"
          />
        ))}

        {/* 播放头贯穿轨道的竖线（参考 audit_tools 的刻度针）：与上方刻度尺同一
            toPx 坐标，位置逐像素一致；随内容高绘制，纵向滚动时与事件条同步。 */}
        <span
          className="track-playhead"
          style={{ transform: `translateX(${toPx(currentUs)}px)`, height: `${nContentPx}px` }}
          aria-hidden="true"
        />

        {/* 新建手势的预览（§7：拖拽创建区间时给出即时反馈）。 */}
        {preview !== null &&
          draftKind === "interval" &&
          Math.abs(toPx(preview.endUs) - toPx(preview.anchorUs)) >= kDragThresholdPx && (
            <span
              className="event-preview"
              style={{
                // 预览带同样只走 transform 定位（宽度仍需 width：它是真实几何）。
                transform: `translateX(${Math.min(
                  toPx(preview.anchorUs),
                  toPx(preview.endUs),
                )}px)`,
                width: `${Math.abs(toPx(preview.endUs) - toPx(preview.anchorUs))}px`,
              }}
              aria-hidden="true"
            />
          )}

        {/* 键盘创建的状态播报：起点已记与取消都经读屏播报，视觉隐藏。 */}
        <span className="visually-hidden" role="status" aria-live="polite">
          {anchorKeyUs === null
            ? ""
            : `区间起点已记为 ${formatUs(anchorKeyUs)}，移动播放头后按 ] 创建，按 Esc 取消`}
        </span>
        {/* 键盘创建的待成区间预览：起点已记，终点随播放头移动。 */}
        {anchorKeyUs !== null && draftKind === "interval" && (
          <span
            className="event-preview"
            style={{
              transform: `translateX(${Math.min(toPx(anchorKeyUs), toPx(currentUs))}px)`,
              width: `${Math.max(2, Math.abs(toPx(currentUs) - toPx(anchorKeyUs)))}px`,
            }}
            aria-hidden="true"
          />
        )}

        {sorted.map((ev, nIdx) => {
          const label = labels.find((l) => l.label_id === ev.label_id);
          // 默认按轨道取调色板令牌（--ev-N + 深浅交替底纹），颜色只编码轨道；
          // 自定义标签色时沿用标签色：描边/菱形取原色，底纹用 color-mix 现场取
          // 同色系浅填充（深浅交替与调色板一致）。
          const bLabelColor = label?.color !== undefined
            && /^#[0-9a-f]{6}$/i.test(label.color);
          const vPalette = fnEventPaletteVars(nIdx);
          const color = bLabelColor ? (label?.color as string) : vPalette.strColorVar;
          const strBg = bLabelColor
            ? `color-mix(in srgb, ${color} ${nIdx % 2 === 0 ? "24%" : "14%"}, transparent)`
            : vPalette.strBgVar;
          const bPoint = ev.kind === "point";
          // 瞬时事件以一个居中的 14px 菱形标记表示，不再用 0 宽 + min-width 的窄条。
          const left = bPoint ? toPx(ev.start_us) - 9 : toPx(ev.start_us);
          const right = bPoint ? left : toPx(ev.end_us);
          const nWidth = Math.max(bPoint ? 18 : 2, right - left);
          const strLabelName = label?.name ?? "未命名";
          // 读屏文本（§9）：事件类型、起止时间与选中状态都必须可读，不能只靠视觉/指针。
          const strAria =
            `${strLabelName}，${bPoint ? "瞬时" : "区间"}，` +
            `${formatUs(ev.start_us)}${bPoint ? "" : `–${formatUs(ev.end_us)}`}` +
            `${selectedId === ev.event_id ? "，已选中" : ""}`;
          return (
            <div
              key={ev.event_id}
              ref={(el) => { itemRefs.current[nIdx] = el; }}
              role="option"
              aria-selected={selectedId === ev.event_id}
              aria-label={strAria}
              tabIndex={nIdx === rovingIdx ? 0 : -1}
              className={
                "event" + (bPoint ? " point" : "") + (selectedId === ev.event_id ? " selected" : "")
              }
              style={{
                // 位置只走 transform：合成层更新，不触发布局与重排。
                // 宽度仍用 width，scaleX 会把边框与文字一起拉伸。
                transform: `translateX(${left}px)`,
                width: `${nWidth}px`,
                top: `${tracks[nIdx] * kTrackHeightPx + kTrackPadPx + (bPoint ? 4 : 0)}px`,
                // 每个事件一种颜色：描边 + 极浅填充，范围之间边界清晰（§4.1）。
                // 瞬时标记把颜色交给菱形（--ev-color），自身盒子保持透明。
                // 描边与底纹都走行内变量，暗色与 reduced-transparency 由 tokens.css 接管。
                borderColor: bPoint ? "transparent" : undefined,
                background: bPoint ? "transparent" : undefined,
                "--ev-color": color,
                "--ev-bg": strBg,
              } as React.CSSProperties}
              title={`${label?.name ?? ev.label_id} · ${formatUs(ev.start_us)}${
                bPoint ? "" : `–${formatUs(ev.end_us)}`
              }${ev.note ? ` · ${ev.note}` : ""}`}
              onKeyDown={(e) => onItemKeyDown(e, nIdx)}
              onFocus={() => setRovingIdx(nIdx)}
              onPointerDown={(e) => onEventDown(e, nIdx)}
              onDoubleClick={(e) => {
                e.stopPropagation();
                onSelect(ev.event_id);
                onRevealEvent?.(ev.start_us);
                fnOpenMenu(ev, e.currentTarget);
              }}
              onContextMenu={(e) => {
                e.preventDefault();
                e.stopPropagation();
                onSelect(ev.event_id);
                onRevealEvent?.(ev.start_us);
                fnOpenMenu(ev, e.currentTarget);
              }}
            >
              <span className="event-text" aria-hidden="true">{label?.name ?? "未命名"}</span>
              {editable && !bPoint && selectedId === ev.event_id && (
                <button
                  type="button"
                  className="event-caret"
                  aria-label={`更改“${strLabelName}”的标签`}
                  title="更改标签（双击事件条也可打开）"
                  onPointerDown={(e) => {
                    e.stopPropagation();
                    onSelect(ev.event_id);
                    fnOpenMenu(ev, itemRefs.current[nIdx]);
                  }}
                  onClick={(e) => e.stopPropagation()}
                >
                  ▾
                </button>
              )}
              {editable && !bPoint && selectedId === ev.event_id && (
                <>
                  <span
                    className="handle start"
                    role="button"
                    tabIndex={0}
                    aria-label={`${strLabelName} 起点微调：方向键一帧，Shift+方向键十帧`}
                    onPointerDown={(e) => onHandleDown(e, nIdx, "start")}
                    onKeyDown={(e) => onHandleKeyDown(e, nIdx, "start")}
                  />
                  <span
                    className="handle end"
                    role="button"
                    tabIndex={0}
                    aria-label={`${strLabelName} 终点微调：方向键一帧，Shift+方向键十帧`}
                    onPointerDown={(e) => onHandleDown(e, nIdx, "end")}
                    onKeyDown={(e) => onHandleKeyDown(e, nIdx, "end")}
                  />
                </>
              )}
            </div>
          );
        })}
      </div>

      {/* 点击事件条后的标签菜单：锚在事件条下方/上方，点空白或选完即关闭。 */}
      {menu !== null && (
        <div
            className={"event-menu" + (menu.bAbove ? " above" : "")}
            ref={refMenu}
            style={{
              "--menu-x": `${menu.nX}px`,
              "--menu-y": `${menu.nY}px`,
            } as React.CSSProperties}
            role="dialog"
            aria-label="选择事件标签"
            onKeyDown={(e) => {
              if (e.key === "Escape") {
                e.stopPropagation();
                setMenu(null);
              }
            }}
          >
            <p className="event-menu-title">事件标签</p>
            <div className="event-menu-list">
              {labels.filter((l) => l.active || l.label_id === strMenuLabelId).map((l) => {
                const strId = l.label_id ?? "";
                const bCurrent = strId !== "" && strId === strMenuLabelId;
                return (
                  <button
                    key={strId || l.name}
                    type="button"
                    className={"event-menu-item" + (bCurrent ? " active" : "")}
                    disabled={!l.active}
                    autoFocus={bCurrent}
                    onClick={() => {
                      if (!l.active || strId === "") return;
                      onLabelChange(menu.strEventId, strId);
                      setMenu(null);
                    }}
                  >
                    <span className="swatch" style={{ background: l.color }} aria-hidden="true" />
                    <span>{l.name}{l.active ? "" : "（已停用）"}</span>
                    {bCurrent && <span className="muted small">当前</span>}
                  </button>
                );
              })}
            </div>
          </div>
      )}
    </div>
  );
}

/**
 * 把可视时长换算成缩放滑块的百分比。
 *
 * @param span 当前可视窗口时长（微秒）。
 * @param total 总时长（微秒）；<=0 时返回 0。
 * @returns 0–100，与滑块的 "100 - value" 取值对应；0.05 是全览的下限。
 */
function zoomPercent(span: number, total: number): number {
  if (total <= 0) return 0;
  return Math.round(Math.max(0, Math.min(1, (span / total - 0.05) / 0.95)) * 100);
}

/**
 * 取第一个已启用的标签 ID。
 *
 * @param labels 标签列表。
 * @returns 首个 active 且有 label_id 的标签；没有时返回 null（界面据此提示先建标签）。
 */
export function firstActiveLabelId(labels: AnnotationLabel[]): string | null {
  for (const label of labels) {
    if (label.active && label.label_id) return label.label_id;
  }
  return null;
}

