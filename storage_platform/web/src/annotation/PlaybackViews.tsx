/**
 * 只订阅播放头的相机网格与时间轴。
 *
 * - 播放头走 `useSyncExternalStore`，播放时只有这两个叶子组件重渲染，
 *   工作台的检查器、表单与 QC 面板不参与。
 * - 两者都保留 `memo`：父级状态变化但播放头未变时不重渲染。
 */

import { forwardRef, memo, useSyncExternalStore, type ComponentProps } from "react";
import { CameraGrid, type CameraGridHandle } from "./CameraGrid";
import { EventTimeline } from "./EventTimeline";
import type { Playhead } from "./playhead";

/**
 * 相机网格的播放头订阅壳。
 *
 * Props 要点：
 * - `playhead`：播放头订阅源，当前微秒在这里读取后传给 `CameraGrid`。
 * - 其余 props 与 `ref` 原样透传给 `CameraGrid`。
 */
export const PlaybackCameras = memo(forwardRef<CameraGridHandle,
  Omit<ComponentProps<typeof CameraGrid>, "currentUs" | "ref"> & { playhead: Playhead }
>(function PlaybackCameras({ playhead, ...props }, ref) {
  const nUs = useSyncExternalStore(playhead.subscribe, playhead.getSnapshot, playhead.getSnapshot);
  return <CameraGrid {...props} ref={ref} currentUs={nUs} />;
}));

/**
 * 事件时间轴的播放头订阅壳。
 *
 * Props 要点：
 * - `playhead`：播放头订阅源；返回的新微秒作为 `currentUs` 传入 `EventTimeline`。
 * - 其余 props 原样透传。
 */
export const PlaybackTimeline = memo(function PlaybackTimeline({ playhead, ...props }:
  Omit<ComponentProps<typeof EventTimeline>, "currentUs"> & { playhead: Playhead }) {
  const nUs = useSyncExternalStore(playhead.subscribe, playhead.getSnapshot, playhead.getSnapshot);
  return <EventTimeline {...props} currentUs={nUs} />;
});
