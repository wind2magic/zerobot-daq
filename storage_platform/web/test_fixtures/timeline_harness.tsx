// 仅测试用夹具：把 EventTimeline 单独挂到页面上，供 smoke_timeline_transform.mjs
// 用真实 Chromium 断言拖拽期间的位置定位方式与提交次数。不启动应用外壳、不请求后端。
//
// 本文件不在 tsconfig 的 include（src）内，只由 Vite dev server 转译。
import { useState } from "react";
import { createRoot } from "react-dom/client";
import { EventTimeline } from "../src/annotation/EventTimeline";
import type { AnnotationEvent, AnnotationLabel } from "../src/api/client";

interface HarnessCounters {
  renders: number;
  eventChanges: number;
  gestures: number;
  currentUs: number;
}

declare global {
  interface Window {
    __spTimeline: HarnessCounters;
  }
}

const kLabels: AnnotationLabel[] = [
  { label_id: "l1", name: "抓取", color: "#ff3b30", active: true },
];

// 1ms 一帧、共 3s：标尺拖动的每像素约 5ms，几像素就能落到不同源帧上。
// 采样太稀（250ms/帧）时多个 pointermove 会吸附到同一帧，React 因状态相同不重渲染，
// 反而测不出"逐事件提交"的差别。
const kFrames = Array.from({ length: 3001 }, (_, nIdx) => nIdx * 1000);

const kEvents: AnnotationEvent[] = [
  { event_id: "e1", kind: "interval", label_id: "l1", start_us: 500_000, end_us: 1_500_000 },
  { event_id: "e2", kind: "interval", label_id: "l1", start_us: 1_800_000, end_us: 2_400_000 },
  { event_id: "e3", kind: "point", label_id: "l1", start_us: 800_000, end_us: 800_000 },
];

window.__spTimeline = { renders: 0, eventChanges: 0, gestures: 0, currentUs: 0 };

function Harness() {
  const [events, setEvents] = useState<AnnotationEvent[]>(kEvents);
  const [currentUs, setCurrentUs] = useState(0);
  const [selectedId, setSelectedId] = useState<string | null>(null);
  // 每提交一次 Harness 就 +1：父组件的提交次数即"整页重渲染次数"的代理。
  window.__spTimeline.renders += 1;
  return (
    <div style={{ width: 640, padding: 12 }}>
      <EventTimeline
        events={events}
        labels={kLabels}
        durationUs={3_000_000}
        frames={kFrames}
        currentUs={currentUs}
        editable={true}
        selectedId={selectedId}
        draftKind="interval"
        onEventsChange={(next) => {
          window.__spTimeline.eventChanges += 1;
          setEvents(next);
        }}
        onSelect={(id) => setSelectedId(id)}
        onSeek={(us) => {
          window.__spTimeline.currentUs = us;
          setCurrentUs(us);
        }}
        onRevealEvent={(us) => {
          window.__spTimeline.currentUs = us;
          setCurrentUs(us);
        }}
        onGestureStart={() => {
          window.__spTimeline.gestures += 1;
        }}
        onPendingSelection={() => {}}
        onLabelChange={() => {}}
        armedLabelId="l1"
      />
    </div>
  );
}

createRoot(document.getElementById("root")!).render(<Harness />);
