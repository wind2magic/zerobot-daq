/**
 * 相机视频网格（docs/lerobot-annotation-design.md §7）。
 *
 * - 时间基准只有索引时间：拖动播放头时全部相机一起定位；超出某路可用范围的保持末帧。
 * - 播放由单一主时钟驱动，每 1.5s 校正一次漂移；任何时刻只有一路在驱动时间轴。
 * - 浏览器拒绝自动播放时整体保持暂停并给出可操作提示，不让各路各自继续。
 * - 选择相机只改变焦点与主时钟来源，不改变事件时间。
 * - 画面默认 contain，不裁掉标注线索；可切 fill，代价是裁掉边缘。
 * - 相机名截断，完整名称放 title 与 aria-label。
 * - 布局：1 路全幅、2 路并排、3 路主画面 + 两路辅助，分隔条可拖动。
 */

import type { CSSProperties, ReactNode } from "react";
import {
  forwardRef,
  memo,
  useCallback,
  useEffect,
  useImperativeHandle,
  useMemo,
  useRef,
  useState,
} from "react";
import {
  advanceClockThrottle,
  allCamerasFinished,
  makeClockThrottle,
  type ClockThrottle,
} from "./model";

// 相机角色用操作员语言；原始硬件 key 只留在 title/aria 的补充说明里。
const kCameraRoleText: Record<string, string> = {
  base_0_rgb: "头部",
  left_wrist_0_rgb: "左腕",
  right_wrist_0_rgb: "右腕",
};
/**
 * 取相机的操作员可读名。
 *
 * @param strKey 相机 key（索引中的稳定标识）。
 * @param strFallback key 不在映射表时使用的原文。
 * @returns 中文角色名；未登记的角色回退到 key 本身。
 */
const cameraRoleText = (strKey: string, strFallback: string): string =>
  kCameraRoleText[strKey] ?? strFallback;

export interface CameraFeed {
  key: string; // camera_key（索引中的稳定标识）
  name: string; // 原始相机名（展示用）
  url: string; // 媒体接口地址
  // 该路可播放范围（§3.2：相机缺帧时索引标记可播放范围）。超过范围保持末帧。
  availableUs?: number;
}

// 对外暴露的播放/定位句柄：工作台的空格键、时间轴跳转等一律经此调用，
// 复用网格内部一致的一路逻辑（playAll/pauseAll/带 availableUs 钳制的 applyTime），
// 不再由调用方直接操作 <video>（那会绕过钳制、并与网格内的播放语义不一致）。
export interface CameraGridHandle {
  toggle: () => void; // 播放/暂停（按当前播放状态翻转）
  seek: (us: number) => void; // 定位到指定时间（按每路可用范围钳制）
  // 停止播放并定位：选中事件时用，避免"先 seek 再暂停"在播放态下被 RAF 推走一帧。
  showPaused: (us: number) => void;
}

const kDriftToleranceSec = 0.12; // 漂移超过该秒数才校正，避免每帧写 currentTime
const kSyncIntervalMs = 1500; // 校正周期（毫秒）

/**
 * 多路相机播放网格。
 *
 * - 受控组件：播放状态与播放头由上层持有，本组件经回调与 ref 句柄回报。
 * - 定位一律经 applyTime 按每路 availableUs 钳制；调用方不要直接操作 <video>。
 * - ref 暴露 toggle / seek / showPaused，工作台快捷键与时间轴跳转都走它。
 * - memo 包一层：播放时页面约 15Hz 重渲染，props 稳定时跳过子树重建，
 *   <video> 重协调会触发解码器重置。
 *
 * Props 要点：
 * - feeds：相机列表；key 是索引里的稳定标识，url 已带项目归属。
 * - currentUs / playing：外部播放头（微秒）与播放状态。
 * - editable 只影响文案，网格本身不提供编辑入口。
 * - onSeek 回报播放头（约 15Hz 节流，暂停时补报最后一帧）；onPlayingChange 回报
 *   播放状态；onAutoplayBlocked 回报被拒原因。
 * - focusedKey / onFocus：主画面选择，只影响焦点与主时钟来源。
 * - extraControls：可选的附加动作槽，渲染在「播放」按钮旁（审核工作台用它放 AI 质检入口）；
 *   不传就不渲染，标注工作台行为不变。
 */
export const CameraGrid = memo(forwardRef<CameraGridHandle, {
  feeds: CameraFeed[];
  currentUs: number;
  playing: boolean;
  editable: boolean;
  onSeek: (us: number) => void;
  onPlayingChange: (bPlaying: boolean) => void;
  onAutoplayBlocked: (strMessage: string) => void;
  focusedKey: string;
  onFocus: (strKey: string) => void;
  extraControls?: ReactNode;
}>(function CameraGrid({
  feeds,
  currentUs,
  playing,
  editable,
  onSeek,
  onPlayingChange,
  onAutoplayBlocked,
  focusedKey,
  onFocus,
  extraControls,
}, ref) {
  const mapRefs = useRef(new Map<string, HTMLVideoElement>());
  const [ready, setReady] = useState<Record<string, boolean>>({});
  // 画面填充方式：默认 contain（按实际画幅显示，黑边最少、不裁画面）；
  // 切到 fill 可填满格子，代价是裁掉画面边缘。
  const [bFill, setBFill] = useState(false);
  // 三路布局可拖动分隔条调整：主画面宽度百分比、右侧两路的行高百分比。
  const [dSplitX, setDSplitX] = useState(69);
  const [dSplitY, setDSplitY] = useState(50);
  const gridRef = useRef<HTMLDivElement>(null);
  // 主时钟：播放时读主画面（焦点相机）的 currentTime 驱动时间轴；主画面不可用或已到
  // 末帧时退到下一个仍在播放的就绪相机。任何时刻只有一路在驱动，多路不会各自继续，
  // 也不会因为最短的焦点相机结束就停掉整段播放。
  const masterKeyRef = useRef<string>("");
  const rafRef = useRef<number | null>(null);
  const tpLastSyncRef = useRef(0);
  // 播放时钟回报节流（§7）：rAF 每帧都调 onSeek 会让上层页面每帧 setState，
  // 整棵工作台（检查器/表单/QC 面板）跟着重渲染。按 ~15Hz 回报，判据见 model.ts。
  const stClockRef = useRef<ClockThrottle>(makeClockThrottle());
  // 最近一次从主时钟读到的播放头：暂停/结束时用它补报最后一帧（不受节流限制），
  // 否则时间码会停在上一格，与视频实际停帧不一致。
  const nLastClockUsRef = useRef<number | null>(null);

  const keys = useMemo(() => feeds.map((f) => f.key), [feeds]);
  useEffect(() => {
    if (focusedKey && keys.includes(focusedKey)) masterKeyRef.current = focusedKey;
    else if (keys.length > 0) masterKeyRef.current = keys[0];
  }, [focusedKey, keys]);

  // <video> 的 ref 回调按 key 稳定化：行内箭头函数每次渲染都是新引用，React 会对每个
  // video 先 ref(null) 再 ref(el)，播放时每帧把元素摘掉又塞回 map，还给主时钟留下
  // "这一帧取不到元素"的窗口。
  const mapRefCallbacks = useMemo(() => {
    const map = new Map<string, (el: HTMLVideoElement | null) => void>();
    for (const strKey of keys) {
      map.set(strKey, (el) => {
        if (el === null) mapRefs.current.delete(strKey);
        else mapRefs.current.set(strKey, el);
      });
    }
    return map;
  }, [keys]);

  const findFeed = useCallback(
    (strKey: string) => feeds.find((f) => f.key === strKey),
    [feeds],
  );
  // 该路可播放上限（秒）；缺省无上限。用于按每路 availableUs 钳制定位（§3.2）。
  const limitSecFor = useCallback(
    (strKey: string): number | undefined => {
      const feed = findFeed(strKey);
      return feed?.availableUs !== undefined && feed.availableUs > 0
        ? feed.availableUs / 1_000_000
        : undefined;
    },
    [findFeed],
  );

  // 主时钟来源：优先焦点相机，其次任一仍在播放的就绪相机。全部就绪相机都到末帧时
  // 返回 null，由播放循环据此判断"整段结束"。
  const getClock = useCallback((): HTMLVideoElement | null => {
    const primary = mapRefs.current.get(masterKeyRef.current);
    if (primary !== undefined && primary.readyState >= 1 && !primary.ended) return primary;
    for (const key of keys) {
      const el = mapRefs.current.get(key);
      if (el !== undefined && el.readyState >= 1 && !el.ended) return el;
    }
    return null;
  }, [keys]);

  // 定位所有相机到同一时间基准（拖动播放头 / 跳转）。
  const applyTime = useCallback(
    (us: number) => {
      const dSeconds = us / 1_000_000;
      for (const key of keys) {
        const el = mapRefs.current.get(key);
        if (el === undefined || el.readyState < 1) continue;
        // 超出该路可用范围时保持末帧（§3.2），不挪动其他相机的共同播放头。
        const limit = limitSecFor(key);
        const dTarget = limit !== undefined ? Math.min(dSeconds, limit) : dSeconds;
        if (Math.abs(el.currentTime - dTarget) > 0.02) el.currentTime = dTarget;
      }
    },
    [keys, limitSecFor],
  );

  // 单路定位：元数据/首帧就绪后立即显示当前播放头对应的帧。
  // bFast=true 时优先 fastSeek（跳到最近关键帧，解码开销小），用于拖动刷屏期间；
  // 拖动停止后的 applyTime 会再做一次精确 seek，最终帧是精确的。
  const applyTimeTo = useCallback(
    (strKey: string, us: number, bFast = false) => {
      const el = mapRefs.current.get(strKey);
      if (el === undefined || el.readyState < 1) return;
      const limit = limitSecFor(strKey);
      const dSeconds = us / 1_000_000;
      const dTarget = limit !== undefined ? Math.min(dSeconds, limit) : dSeconds;
      const fnFastSeek = (el as HTMLVideoElement & { fastSeek?: (dTime: number) => void }).fastSeek;
      if (bFast && typeof fnFastSeek === "function") fnFastSeek.call(el, dTarget);
      else el.currentTime = dTarget;
    },
    [limitSecFor],
  );

  // 外部时间变化（时间轴拖动、帧步进）：拖动期间优先只定位焦点画面。
  // 三路同时 seek 会让解码器排队，指针越快越卡；其余相机在指针停下 180ms 后补一次
  // 对齐（拖完仍在正确帧），播放/跳转路径仍用 applyTime 全量同步。
  const nSyncTimerRef = useRef<number | null>(null);
  useEffect(() => {
    if (playing) return;
    const strFocus = focusedKey && keys.includes(focusedKey) ? focusedKey : keys[0];
    if (strFocus !== undefined) applyTimeTo(strFocus, currentUs, true);
    if (nSyncTimerRef.current !== null) clearTimeout(nSyncTimerRef.current);
    nSyncTimerRef.current = window.setTimeout(() => {
      nSyncTimerRef.current = null;
      applyTime(currentUs);
    }, 180);
    return () => {
      if (nSyncTimerRef.current !== null) {
        clearTimeout(nSyncTimerRef.current);
        nSyncTimerRef.current = null;
      }
    };
  }, [applyTime, applyTimeTo, currentUs, focusedKey, keys, playing]);

  const pauseAll = useCallback(() => {
    for (const key of keys) {
      const el = mapRefs.current.get(key);
      if (el !== undefined && !el.paused) el.pause();
    }
  }, [keys]);

  // 补报最后一帧（不受节流限制）。置空 nLastClockUsRef 后幂等：同一次暂停被"整段结束"
  // 与"playing 转假"分别触发时只回报一次。节流状态不重置：performance.now() 单调递增，
  // 下一次播放的首帧距上次回报早已超过一个间隔。
  const flushClock = useCallback(() => {
    const nUs = nLastClockUsRef.current;
    if (nUs === null) return;
    nLastClockUsRef.current = null;
    const rep = advanceClockThrottle(stClockRef.current, performance.now(), nUs, true);
    stClockRef.current = rep.st;
    if (rep.optUs !== null) onSeek(rep.optUs);
  }, [onSeek]);

  const playAll = useCallback(async () => {
    // 就绪且未到末帧的相机才真正播放；已到末帧的短相机保持末帧（§3.2），
    // 不因整体播放而被重置回起点。
    const vPlayable = keys.filter((key) => {
      const el = mapRefs.current.get(key);
      return el !== undefined && el.readyState >= 1 && !el.ended;
    });
    if (vPlayable.length === 0) return;
    // 先全部就位再一起播放；主画面负责驱动，其余跟随主时钟。
    applyTime(currentUs);
    const vResults = vPlayable.map((key) => {
      const el = mapRefs.current.get(key);
      if (el === undefined) return Promise.resolve(String("skipped"));
      return el.play().then(
        () => "ok",
        (e: unknown) => (e instanceof Error && e.name === "NotAllowedError" ? "blocked" : "error"),
      );
    });
    const vStates = await Promise.all(vResults);
    if (vStates.includes("blocked")) {
      // 自动播放被拒：保持暂停并给出可操作状态（不让各路各自继续）。
      pauseAll();
      onPlayingChange(false);
      onAutoplayBlocked("浏览器阻止了自动播放：请点击任意相机画面上的播放按钮开始。");
      return;
    }
    onPlayingChange(true);
  }, [applyTime, currentUs, keys, onAutoplayBlocked, onPlayingChange, pauseAll]);

  // 播放循环：主时钟取"仍在播放的就绪相机"，短视频到末帧后由更长的那路继续驱动。
  // 向上层回报播放头按 ~15Hz 节流，把每帧整树重渲染压成约每 67ms 一次；
  // 多路同步不依赖这条回报链（漂移校正直接读 master.currentTime），降频不影响对齐。
  useEffect(() => {
    if (!playing) {
      if (rafRef.current !== null) {
        cancelAnimationFrame(rafRef.current);
        rafRef.current = null;
      }
      return;
    }
    const tick = () => {
      const master = getClock();
      const nNow = performance.now();
      if (master !== null) {
        const nUs = Math.round(master.currentTime * 1_000_000);
        nLastClockUsRef.current = nUs;
        const rep = advanceClockThrottle(stClockRef.current, nNow, nUs, false);
        stClockRef.current = rep.st;
        if (rep.optUs !== null) onSeek(rep.optUs);
        if (nNow - tpLastSyncRef.current > kSyncIntervalMs) {
          tpLastSyncRef.current = nNow;
          for (const key of keys) {
            const el = mapRefs.current.get(key);
            if (el === undefined || el.readyState < 1 || el.paused || el.ended) continue;
            if (Math.abs(el.currentTime - master.currentTime) > kDriftToleranceSec) {
              el.currentTime = master.currentTime;
            }
          }
        }
      } else {
        // 无可用主时钟：所有相机"终结"才判整段结束。终结含就绪且到末帧、以及加载失败
        // （onError 把 ready 置假，readyState 停在 0）；仍在加载的继续等待，不误暂停。
        // 只认"已到末帧"会让加载失败的路恒假，rAF 永久空转、界面卡在"播放中"。
        const bAllEnded = allCamerasFinished(keys.map((key) => {
          const el = mapRefs.current.get(key);
          if (el === undefined) return { bExists: false, bError: false, nReadyState: 0, bEnded: false };
          return { bExists: true, bError: el.error !== null, nReadyState: el.readyState, bEnded: el.ended };
        }));
        if (bAllEnded) {
          flushClock();
          pauseAll();
          onPlayingChange(false);
          return;
        }
      }
      rafRef.current = requestAnimationFrame(tick);
    };
    rafRef.current = requestAnimationFrame(tick);
    return () => {
      if (rafRef.current !== null) {
        cancelAnimationFrame(rafRef.current);
        rafRef.current = null;
      }
    };
  }, [playing, getClock, keys, onPlayingChange, onSeek, pauseAll, flushClock]);

  // 暂停即补报最后一帧：节流可能刚吞掉最近一次回报，时间码会停在上一格，
  // 而逐帧标注要的就是"读到的微秒 == 画面停帧"。
  useEffect(() => {
    if (!playing) flushClock();
  }, [playing, flushClock]);

  // 卸载时停止一切播放，避免离开页面后仍在解码。
  useEffect(() => {
    return () => {
      for (const el of mapRefs.current.values()) el.pause();
    };
  }, []);

  const togglePlay = () => {
    if (playing) {
      pauseAll();
      onPlayingChange(false);
    } else {
      void playAll();
    }
  };

  // 播放中定位后恢复已停下的相机：短相机播到末帧后浏览器会把它置为 paused，拖回其
  // 可用范围内只定位不会让它继续，而漂移校正跳过 paused 元素，于是该路会一直停着。
  // 定位点仍超出该路范围的保持末帧（§3.2），不恢复。
  const resumeWithinRange = useCallback(
    (us: number) => {
      const dSeconds = us / 1_000_000;
      for (const key of keys) {
        const el = mapRefs.current.get(key);
        if (el === undefined || el.readyState < 1 || el.error !== null || !el.paused) continue;
        const dEnd = limitSecFor(key) ?? el.duration;
        if (!(dSeconds < dEnd)) continue;
        // 播放已由用户手势开启，这里的拒绝不改变整体播放状态，仅该路保持当前帧。
        void el.play().catch(() => undefined);
      }
    },
    [keys, limitSecFor],
  );

  // 对外句柄：白名单暴露"切换播放""定位"，内部复用一致的实现。
  useImperativeHandle(ref, () => ({
    toggle: () => togglePlay(),
    seek: (us: number) => {
      applyTime(us);
      if (playing) resumeWithinRange(us);
    },
    showPaused: (us: number) => {
      // 先丢弃待补报的播放时钟：否则暂停时的 flushClock 会把播放头写回暂停位置，
      // 覆盖接下来要定位的事件起点。
      nLastClockUsRef.current = null;
      if (playing) {
        pauseAll();
        onPlayingChange(false);
      }
      applyTime(us);
    },
  }));

  // 切换焦点只改变音视频焦点/主时钟来源，不改变事件时间（§7）。播放中切换前先把
  // 各路对齐到当前播放头，避免新主时钟从各自位置读值造成跳变。
  const handleFocus = (strKey: string) => {
    if (strKey === focusedKey) return;
    if (playing) applyTime(currentUs);
    onFocus(strKey);
  };

  const layoutClass =
    (feeds.length >= 3 ? "cam-grid three" : feeds.length === 2 ? "cam-grid two" : "cam-grid one") +
    (bFill ? " fill" : "");

  return (
    <div className="cam-area">
      <div
        ref={gridRef}
        className={layoutClass}
        style={{ "--cam-split": `${dSplitX}%`, "--cam-row": `${dSplitY}%` } as CSSProperties}
      >
        {feeds.map((feed, nIndex) => {
          const bPrimary = feeds.length >= 3 ? nIndex === 0 : true;
          return (
            <figure
              key={feed.key}
              className={
                "cam" +
                (bPrimary || feeds.length < 3 ? " primary" : " aux") +
                (focusedKey === feed.key ? " focused" : "")
              }
            >
              <video
                ref={mapRefCallbacks.get(feed.key) ?? null}
                src={feed.url}
                playsInline
                // 只有主画面预取数据；其余相机先取元数据，避免打开工作台即并发拉流/解码。
                preload={focusedKey === feed.key ? "auto" : "metadata"}
                muted
                // 元数据就绪后立即补应用当前播放头位置：加载前未
                // 就绪的相机加载完成后直接显示对应帧，而不是停在 0。
                onLoadedMetadata={() => applyTimeTo(feed.key, currentUs)}
                onLoadedData={() => {
                  setReady((cur) => ({ ...cur, [feed.key]: true }));
                  applyTimeTo(feed.key, currentUs);
                }}
                onError={() =>
                  setReady((cur) => ({ ...cur, [feed.key]: false }))
                }
              />
              {!ready[feed.key] && (
                <figcaption className="cam-status">正在加载 {feed.name}…</figcaption>
              )}
              {/* 相机名与标签截断，完整名称放 title。切换焦点用有名称的按钮（§9），
                  不把 figure 的 onClick 当唯一入口，也不嵌套交互元素；按钮不改变播放状态。 */}
              <figcaption
                className="cam-label"
                title={`${cameraRoleText(feed.key, feed.name)}（${feed.key}）`}
              >
                <span className="cam-name">{cameraRoleText(feed.key, feed.name)}</span>
                <button
                  type="button"
                  className="cam-focus-btn link"
                  aria-pressed={focusedKey === feed.key}
                  aria-label={`将 ${cameraRoleText(feed.key, feed.name)} 设为主画面`}
                  onClick={() => handleFocus(feed.key)}
                >
                  {focusedKey === feed.key ? "主画面" : "设为主画面"}
                </button>
              </figcaption>
            </figure>
          );
        })}
      </div>
      {feeds.length >= 3 && (
        <>
          <div
            className="cam-splitter v"
            style={{ left: `calc(${dSplitX}% - 5px)` }}
            role="separator"
            aria-orientation="vertical"
            aria-label="拖动调整主画面宽度"
            title="拖动调整主画面宽度"
            onPointerDown={(e) => e.currentTarget.setPointerCapture(e.pointerId)}
            onPointerMove={(e) => {
              if (!e.currentTarget.hasPointerCapture(e.pointerId)) return;
              const rect = gridRef.current?.getBoundingClientRect();
              if (!rect) return;
              const nPct = ((e.clientX - rect.left) / rect.width) * 100;
              setDSplitX(Math.min(85, Math.max(45, nPct)));
            }}
          />
          <div
            className="cam-splitter h"
            style={{ top: `calc(${dSplitY}% - 5px)`, left: `calc(${dSplitX}% + 5px)` }}
            role="separator"
            aria-orientation="horizontal"
            aria-label="拖动调整右侧两路画面高度"
            title="拖动调整右侧两路画面高度"
            onPointerDown={(e) => e.currentTarget.setPointerCapture(e.pointerId)}
            onPointerMove={(e) => {
              if (!e.currentTarget.hasPointerCapture(e.pointerId)) return;
              const rect = gridRef.current?.getBoundingClientRect();
              if (!rect) return;
              const nPct = ((e.clientY - rect.top) / rect.height) * 100;
              setDSplitY(Math.min(75, Math.max(25, nPct)));
            }}
          />
        </>
      )}
      <div className="cam-controls">
        <button className="primary" onClick={togglePlay} disabled={feeds.length === 0}>
          {playing ? "暂停" : "播放"}
        </button>
        {extraControls}
        <button
          type="button"
          aria-pressed={bFill}
          onClick={() => setBFill((bCur) => !bCur)}
          title={bFill ? "当前为填满画面（可能裁掉画面边缘），点击改为完整画面"
                       : "当前为完整画面（保留黑边），点击改为填满画面"}
        >
          画面：{bFill ? "填满" : "完整"}
        </button>
        <span className="muted">
          {feeds.length} 路相机
          {editable ? "" : " · 只读"}
          {focusedKey ? ` · 主画面 ${cameraRoleText(focusedKey, focusedKey)}` : ""}
        </span>
      </div>
    </div>
  );
}));
CameraGrid.displayName = "CameraGrid";
