// 时间轴定位与 pointermove 合并的静态契约（P1-10）。
//
// 判据（docs/2026-10-21-multi-role-review-remediation-plan.md P1-10）：
//   - 事件块改 transform 定位（改前 EventTimeline.tsx 用 left/width），拖拽期间只改合成
//     属性、不触发布局；styles.css 顶注要求"动效只用 transform/opacity"；
//   - pointermove 用 requestAnimationFrame 合并：同一帧内的多次移动只执行最后一条，
//     每帧最多一次置位/提交；pointerup 前冲刷、卸载时取消。
//
// 这里做**静态形状**断言（无需浏览器，并入 npm test 快速回归）；外观/提交次数的行为
// 判据由 smoke_timeline_transform.mjs 在真实 Chromium 里断言（计算样式 + MutationObserver
// + 帧计数）。两者互补：静态用例保证"代码不退回 left 逐事件写"，浏览器用例证明运行时表现。
//
// 运行：node web/test_timeline_transform.mjs
// 判别性自证：
//   1) 把事件块 style 改回 left: `${left}px` → "事件块 style 不含 left" 失败；
//   2) 把 onEventMove 里的 scheduleMove 去掉、直接 onEventsChange → "handler 经
//      scheduleMove 合并" 失败；
//   3) 把 pointerup 的 flushMove 去掉 → "pointerup 前冲刷" 失败。

import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const strTsx = readFileSync(`${kRoot}/src/annotation/EventTimeline.tsx`, "utf8");
const strCss = readFileSync(`${kRoot}/src/styles/annotation.css`, "utf8");

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.error(`FAIL ${strWhat}`);
  }
};

// 取一个函数/箭头函数的函数体（从声明到下一个顶层 "  const " 或文件尾），
// 静态断言只看该 handler 自己的代码，不会把别处的实现混进来。
function sliceHandler(strName) {
  const nAt = strTsx.indexOf(`const ${strName} =`);
  if (nAt < 0) return "";
  const nNext = strTsx.indexOf("\n  const ", nAt + 1);
  return strTsx.slice(nAt, nNext < 0 ? strTsx.length : nNext);
}

console.log("P1-10 时间轴：事件块/预览/刻度/网格线用 transform 定位，不用 left");
{
  // 所有行内 style 对象（含多行）都不得出现 left 属性——位置统一交给 transform。
  const vStyleBodies = [...strTsx.matchAll(/style=\{\{([\s\S]*?)\}\}/g)]
    .map((m) => m[1])
    .filter((strBody) => strBody.includes("transform"));
  const vOffenders = vStyleBodies.filter((strBody) => /\bleft\s*:/.test(strBody));
  check(vStyleBodies.length >= 4,
        `至少 4 个 transform 定位的 style 对象（事件块/预览/刻度/网格线，实际 ${vStyleBodies.length}）`);
  check(vOffenders.length === 0,
        `行内 style 中不再有 left 定位（发现 ${vOffenders.length} 处：${vOffenders.join(" | ")}）`);

  const nEventAt = strTsx.indexOf('"event" + (bPoint');
  check(nEventAt >= 0, "能定位事件块的 className 分支");
  const strEventBlock = nEventAt < 0 ? "" : strTsx.slice(nEventAt, nEventAt + 900);
  check(strEventBlock.length > 0 && !/\bleft\s*:/.test(strEventBlock),
        "事件块 style 不含 left（位置只由 transform 提供）");
  check(/transform: `translateX\(\$\{left\}px\)`/.test(strEventBlock),
        "事件块用 transform: translateX(left) 定位");
  check(/width: `\$\{nWidth\}px`/.test(strEventBlock),
        "事件块宽度仍用 width（scaleX 会拉伸边框/手柄/文字）");
  check(/transform: `translateX\(\$\{toPx\(us\)\}px\) translateX\(-50%\)`/.test(strTsx),
        "刻度用 transform 定位并保留 -50% 居中");
  check(/className="grid-line"[\s\S]{0,160}?transform: `translateX\(\$\{toPx\(us\)\}px\)`/.test(strTsx),
        "网格竖线用 transform 定位");
  check(/className="event-preview"[\s\S]{0,600}?transform: `translateX/.test(strTsx),
        "拖拽预览带用 transform 定位");

  // CSS 侧的基准点：left 固定 0，避免静态位置/内边距把 transform 的起点带偏。
  for (const strSel of [".event", ".event-preview", ".grid-line", ".timeline-ruler .tick"]) {
    const nAt = strCss.indexOf(`${strSel} {`);
    const strBlock = nAt < 0 ? "" : strCss.slice(nAt, strCss.indexOf("}", nAt));
    check(/left:\s*0;/.test(strBlock), `${strSel} 的 CSS left 固定为 0（transform 是唯一位置来源）`);
  }
}

console.log("P1-10 时间轴：pointermove 经 requestAnimationFrame 按帧合并");
{
  check(/requestAnimationFrame/.test(strTsx), "使用 requestAnimationFrame");
  check(/pendingMoveRef\.current = fn;/.test(strTsx),
        "待办只保留最后一次移动（同一帧不排队多次置位）");
  const reSingleRaf = /if \(frameRef\.current !== null\) return;[\s\S]{0,120}?scheduleFrame/;
  check(reSingleRaf.test(strTsx), "同一帧只登记一个帧回调（已登记则直接覆盖待办）");

  const strCanvasMove = sliceHandler("onCanvasMove");
  const strEventMove = sliceHandler("onEventMove");
  check(strCanvasMove.length > 0 && /scheduleMove\(/.test(strCanvasMove),
        "画布 pointermove 经 scheduleMove 合并");
  check(strEventMove.length > 0 && /scheduleMove\(/.test(strEventMove),
        "事件块/手柄 pointermove 经 scheduleMove 合并");
  check(!/getBoundingClientRect/.test(strCanvasMove),
        "onCanvasMove 不读 getBoundingClientRect（用 pointerdown 缓存的左边界）");
  check(!/getBoundingClientRect/.test(strEventMove),
        "onEventMove 不读 getBoundingClientRect（用 pointerdown 缓存的左边界）");
  check(/gestureLeftRef\.current = rect\.left;/.test(strTsx),
        "pointerdown 时缓存手势左边界（拖拽期间不再强制同步布局）");

  // 标尺拖动定位播放头同样按帧合并、复用缓存的左边界（内联 handler，按块截取）。
  const nRulerAt = strTsx.indexOf('className="timeline-ruler"');
  const nRulerEnd = nRulerAt < 0 ? -1 : strTsx.indexOf("\n      >", nRulerAt);
  const strRuler = nRulerAt < 0 || nRulerEnd < 0 ? "" : strTsx.slice(nRulerAt, nRulerEnd);
  check(strRuler.length > 0 && /scheduleMove\(\(\) => scrubTo\(us\)\)/.test(strRuler),
        "标尺 pointermove 经 scheduleMove 合并并节流（拖动播放头不逐帧 seek）");
  check(!/onPointerMove[\s\S]{0,300}?getBoundingClientRect/.test(strRuler),
        "标尺 pointermove 不读 getBoundingClientRect（用 pointerdown 缓存的左边界）");

  // 事件条只用于选中：区间由"按下-拖动-松开"一次划定，已存在的事件不可整体平移/拉伸，
  // 因此 onEventDown 不设指针捕获、也不写拖动状态。
  const strEventDown = sliceHandler("onEventDown");
  check(/onSelect\(/.test(strEventDown) && /onRevealEvent\?\.\(/.test(strEventDown) &&
        !/setMenu\(/.test(strEventDown),
        "onEventDown 选中事件并定位画面，不弹菜单");
  check(/e\.preventDefault\(\)[\s\S]*?e\.currentTarget\.focus\(\{ preventScroll: true \}\)/.test(strEventDown),
        "指针选中事件时保留键盘焦点但不滚动时间轴");
  check(/current\.kind === "move" && !current\.bMoved\)\) return/.test(strEventMove),
        "事件指针未越过拖动阈值时不改动事件几何（避免点击定位后的映射变化误拖）");
  // 新契约：事件条是自由文本，点击/双击事件条直接编辑备注；标签菜单只由
  // 右键、条上 caret 或 Shift+Enter 等显式动作打开，不再由双击触发。
  check(/onDoubleClick=\{\(e\) => \{[\s\S]{0,240}?fnOpenEditor\(/.test(strTsx),
        "双击事件条打开文字编辑（不再弹标签菜单）");
  check(/onContextMenu=\{\(e\) => \{[\s\S]{0,240}?fnOpenMenu\(/.test(strTsx) &&
        /className="event-caret"/.test(strTsx),
        "标签菜单只由右键或条上 caret 等显式动作打开");
  check(/el\.focus\(\{ preventScroll: true \}\)/.test(strTsx),
        "打开事件行内编辑器时不触发时间轴滚动");
  check(/event-editor/.test(strTsx),
        "事件条文字用行内输入框编辑（自由文本，不再列预设标签按钮）");
  check(/trackRef\.current/.test(strEventDown) && /setPointerCapture\(e\.pointerId\)/.test(strEventDown) &&
        /dragRef\.current = \{[\s\S]*?kind: "move"/.test(strEventDown),
        "onEventDown 启动平移手势，指针捕获挂在轨道容器（事件块重排不丢捕获）");
  check(/className="handle start"/.test(strTsx) && /className="handle end"/.test(strTsx),
        "选中事件渲染 start/end 边界手柄");
  check(/onHandleDown/.test(strTsx) && /onHandleKeyDown/.test(strTsx),
        "边界手柄支持指针拖动与方向键帧级微调");
  const strTrackMove = sliceHandler("onTrackMove");
  const strTrackUp = sliceHandler("onTrackUp");
  check(/drag\.kind === "create"/.test(strTrackMove) && /onCanvasMove\(e\)/.test(strTrackMove) &&
        /onEventMove\(e\)/.test(strTrackMove),
        "onTrackMove 按手势类型分发（画布创建 / 事件平移或调边界）");
  check(/drag\.kind === "create"/.test(strTrackUp) && /onCanvasUp\(\)/.test(strTrackUp) &&
        /onEventUp\(\)/.test(strTrackUp),
        "onTrackUp 按手势类型收尾（画布创建 / 事件平移或调边界）");
  check(/onPointerMove=\{onTrackMove\}/.test(strTsx) && /onPointerUp=\{onTrackUp\}/.test(strTsx),
        "轨道 div 使用统一分发 handler");
  check(!/onPointerMove=\{onEventMove\}/.test(strTsx) && !/onPointerUp=\{onEventUp\}/.test(strTsx),
        "事件块/手柄不再各自挂 move/up（单一手势路径，避免重复处理）");

  const strEventUp = sliceHandler("onEventUp");
  check(/flushMove\(\)/.test(strEventUp), "pointerup 前冲刷最后一条待办（终点不丢帧）");
  const strCancel = /onPointerCancel=\{\(\) => \{([\s\S]*?)\}\}/.exec(strTsx);
  check(strCancel !== null && /cancelMove\(\)/.test(strCancel[1]),
        "pointercancel 取消在途帧回调（不把已取消手势的坐标写回界面）");
  check(/onLostPointerCapture=\{\(\) => \{[\s\S]{0,600}?dragRef\.current = \{ kind: "none" \};/.test(strTsx),
        "捕获被系统释放时结束手势（异常路径不残留旧 grabUs）");
  check(/useEffect\(\(\) => cancelMove, \[cancelMove\]\);/.test(strTsx),
        "组件卸载时取消在途帧回调");
  check(/const cancelMove = useCallback\(\(\) => \{[\s\S]*?pendingMoveRef\.current = null;/.test(strTsx),
        "取消时同时清空待办（新旧手势的坐标基准不串味）");
}

console.log("缩放方向、总览与事件导航");
{
  check(/value=\{100 - zoomPercent\(effectiveSpan, totalUs\)\}/.test(strTsx),
        "缩放滑块向右为放大（显示值反转）");
  check(/className="timeline-overview"/.test(strTsx) &&
        /className="overview-window"/.test(strTsx),
        "总览条同时渲染事件缩略与当前窗口");
  check(/上一事件/.test(strTsx) && /下一事件/.test(strTsx) &&
        /个事件在窗口外/.test(strTsx),
        "提供上一/下一事件与窗口外事件提示");
}

console.log("行内文字编辑：输入法组合与点事件字幕");
{
  // 中文标注词在候选未上屏时按 Enter/Escape 属于候选确认/取消，不能提交或关闭编辑器。
  check(/e\.nativeEvent\.isComposing \|\| e\.keyCode === 229/.test(strTsx),
        "编辑器按键处理先判输入法组合（isComposing / keyCode 229）再处理 Enter/Escape");
  check(/e\.key === "Enter" && !e\.shiftKey/.test(strTsx),
        "Enter 提交、Shift+Enter 换行仍然保留");
  // 瞬时事件只有 18px 命中区，字幕必须显示在菱形旁而不是被隐藏。
  check(!/\.event\.point \.event-text \{\s*display: none;/.test(strCss),
        "点事件不再隐藏字幕");
  check(/\.event\.point \.event-text \{[\s\S]*?position: absolute;/.test(strCss),
        "点事件字幕绝对定位在菱形旁，不改变命中区与布局");
  check(/point-label-left/.test(strTsx) && /\.event\.point\.point-label-left \.event-text/.test(strCss),
        "靠右边界时字幕翻到菱形左侧，避免被轨道裁掉");
}

console.log(nFailed === 0 ? "\n时间轴定位与合并契约全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
