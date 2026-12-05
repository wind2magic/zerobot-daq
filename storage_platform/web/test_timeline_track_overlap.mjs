// 时间轴相邻轨道不重叠（回归）。
//
// 缺陷：事件块高由 tokens.css 的 --event-h 决定（44px，两行标注词），而 EventTimeline.tsx
// 的轨道步长 kTrackHeightPx 曾停在 34px。assignTracks 给每个事件各分一层轨道，所以任意
// 两个时间范围重叠的事件必然落在相邻轨道；步长 34 < 条高 44 时，上一层事件块的下沿压进
// 下一层 10px——重叠区间里调边界、点选、改标签都会命中错的那一块。
//
// 判据：轨道步长（--track-h / kTrackHeightPx）必须 ≥ 事件块高（--event-h），且按组件
// 实际使用的 top 算式，相邻轨道的事件块上下沿不得相交。
//
// 运行：node web/test_timeline_track_overlap.mjs
// 判别性自证：
//   1) 把 EventTimeline.tsx 的 kTrackHeightPx 改回 34 → "相邻轨道不重叠"失败（叠 10px）；
//   2) 把 tokens.css 的 --event-h 改成 56px → 同样失败（步长不随条高走就叠）；
//   3) 令牌与常量一起改成 34（旧用例只对账两者相等）→ 仍由"步长 ≥ 条高"兜住。
//
// 场景可达性：assignTracks 按排序后的下标逐个发轨道号，所以两个时间范围重叠的事件
// 各占一层且必然相邻 —— 本用例先跑 model.ts 断言这一点，再核对几何。

import { strict as assert } from "node:assert";
import { createRequire } from "node:module";
import { readFileSync } from "node:fs";
import vm from "node:vm";

const require = createRequire(import.meta.url);
const ts = require("typescript");

const kRoot = new URL(".", import.meta.url);
const strTokens = readFileSync(new URL("src/styles/tokens.css", kRoot), "utf8");
const strCss = readFileSync(new URL("src/styles/annotation.css", kRoot), "utf8");
const strTsx = readFileSync(new URL("src/annotation/EventTimeline.tsx", kRoot), "utf8");

// --- 几何来源：一律从源码解析，不在本用例里另写字面值 ---
const px = (strValue) => {
  const m = /^(-?\d+(?:\.\d+)?)px$/.exec(String(strValue ?? "").trim());
  return m ? Number(m[1]) : NaN;
};
const tokenPx = (strName) => {
  const m = new RegExp(`--${strName}:\\s*([^;]+);`).exec(strTokens);
  return m ? px(m[1]) : NaN;
};
function blockBody(strSource, strSelector) {
  const strEscaped = strSelector.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  const m = new RegExp(`(?:^|\\n)${strEscaped}\\s*\\{([\\s\\S]*?)\\n\\}`).exec(strSource);
  return m ? m[1] : "";
}
const declPx = (strSelector, strProp) => {
  const m = new RegExp(`\\b${strProp}:\\s*(-?\\d+(?:\\.\\d+)?)px`).exec(blockBody(strCss, strSelector));
  return m ? Number(m[1]) : NaN;
};
const constPx = (strName) => {
  const m = new RegExp(`const ${strName} = (\\d+);`).exec(strTsx);
  return m ? Number(m[1]) : NaN;
};

const nTrackStep = tokenPx("track-h");
const nTrackPad = tokenPx("track-pad");
const nEventH = tokenPx("event-h");
const nPointH = declPx(".event.point", "height");
const nTrackStepConst = constPx("kTrackHeightPx");
const nTrackPadConst = constPx("kTrackPadPx");

// 瞬时标记在轨道内下移的像素：取自组件 top 算式里的 (bPoint ? N : 0)。
const mPointShift = /\(bPoint \? (\d+) : 0\)/.exec(strTsx);
const nPointShift = mPointShift ? Number(mPointShift[1]) : NaN;

// 组件实际使用的 top 算式（每层轨道 = 轨道号 × 步长 + 上下留白）。
const reTop = /tracks\[nIdx\] \* kTrackHeightPx \+ kTrackPadPx/;
const topOf = (nTrack, bPoint) => nTrack * nTrackStepConst + nTrackPadConst + (bPoint ? nPointShift : 0);
const heightOf = (bPoint) => (bPoint ? nPointH : nEventH);

// --- 轨道分配：真的跑 model.ts，确认重叠事件会落到相邻轨道 ---
const module = { exports: {} };
vm.runInNewContext(
  ts.transpileModule(readFileSync(new URL("src/annotation/model.ts", kRoot), "utf8"), {
    compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2020 },
  }).outputText,
  { module, exports: module.exports },
);
const { assignTracks, trackCount } = module.exports;

const ev = (strId, nStart, nEnd, strKind = "interval") => ({
  event_id: strId,
  kind: strKind,
  label_id: "lbl",
  start_us: nStart,
  end_us: nEnd,
});

const vOverlap = [ev("a", 0, 2_000_000), ev("b", 1_000_000, 3_000_000)];
const vTracks = assignTracks(vOverlap);
assert.equal(trackCount(vTracks), 2, "时间范围重叠的两个事件必须分到两层轨道");
assert.equal(Math.abs(vTracks[0] - vTracks[1]), 1, "且必须是相邻轨道（场景可达）");

// --- 判据 ---
assert.ok(Number.isFinite(nTrackStep) && nTrackStep > 0, `tokens.css 定义 --track-h（实际 ${nTrackStep}）`);
assert.ok(Number.isFinite(nEventH) && nEventH > 0, `tokens.css 定义 --event-h（实际 ${nEventH}）`);
assert.ok(Number.isFinite(nPointH) && nPointH > 0, `annotation.css 的 .event.point 有确定高度（实际 ${nPointH}）`);
assert.ok(Number.isFinite(nPointShift), "组件 top 算式给出瞬时标记的下移量");
assert.ok(Number.isFinite(nTrackStepConst) && Number.isFinite(nTrackPadConst),
  "EventTimeline.tsx 定义 kTrackHeightPx / kTrackPadPx");
assert.ok(reTop.test(strTsx), "每层事件块的 top 由 kTrackHeightPx/kTrackPadPx 计算（无字面步长）");

// 核心不变量：步长必须容得下条高，否则相邻轨道必然叠住。步长取组件实际使用的常量
// （它驱动每一层的 top），令牌一致性在下面单独对账。
assert.ok(nTrackStepConst >= nEventH,
  `轨道步长 ≥ 事件块高（${nTrackStepConst}px ≥ ${nEventH}px，否则相邻轨道事件块相叠 ` +
  `${nEventH - nTrackStepConst}px）`);

// 逐对按组件算式核对相邻轨道的实际上下沿。
const vKinds = [
  { strWhat: "区间 + 区间", vEvents: [vOverlap[0], vOverlap[1]], vPoints: [false, false] },
  { strWhat: "区间 + 瞬时", vEvents: [vOverlap[0], ev("p", 1_000_000, 1_000_000, "point")], vPoints: [false, true] },
  { strWhat: "瞬时 + 瞬时", vEvents: [ev("p1", 0, 0, "point"), ev("p2", 0, 0, "point")], vPoints: [true, true] },
];
for (const { strWhat, vEvents, vPoints } of vKinds) {
  const vTr = assignTracks(vEvents);
  const vOrder = vEvents
    .map((_, i) => i)
    .sort((a, b) => vTr[a] - vTr[b]);
  for (let i = 0; i + 1 < vOrder.length; i += 1) {
    const nUp = vOrder[i];
    const nDown = vOrder[i + 1];
    const nUpBottom = topOf(vTr[nUp], vPoints[nUp]) + heightOf(vPoints[nUp]);
    const nDownTop = topOf(vTr[nDown], vPoints[nDown]);
    assert.ok(nUpBottom <= nDownTop,
      `相邻轨道不重叠（${strWhat}）：上层下沿 ${nUpBottom}px ≤ 下层上沿 ${nDownTop}px` +
      `（相叠 ${nUpBottom - nDownTop}px）`);
  }
}

// 内容总高必须覆盖最后一层事件块的下沿，否则最后一块会被轨道容器裁掉。
const nContentPx = trackCount(vTracks) * nTrackStepConst + nTrackPadConst * 2;
const nLastBottom = topOf(trackCount(vTracks) - 1, false) + nEventH;
assert.ok(nLastBottom <= nContentPx,
  `内容总高覆盖最后一层事件块（${nLastBottom}px ≤ ${nContentPx}px）`);

// 令牌与常量对账：只改一处会让事件块错行，两处一起改则由上面的不变量兜底。
assert.equal(nTrackStepConst, nTrackStep,
  `kTrackHeightPx 与 --track-h 一致（${nTrackStepConst} / ${nTrackStep}px）`);
assert.equal(nTrackPadConst, nTrackPad,
  `kTrackPadPx 与 --track-pad 一致（${nTrackPadConst} / ${nTrackPad}px）`);

console.log(
  `ok 相邻轨道不重叠：步长 ${nTrackStepConst}px / 区间条高 ${nEventH}px / 瞬时标记 ${nPointH}px` +
  `（轨道留白 ${nTrackPadConst}px）`,
);
