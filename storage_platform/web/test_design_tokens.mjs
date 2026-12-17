// 设计令牌闭环契约（P2-7）。
//
// 缺陷：样式与 TSX 里散落硬编码——顶栏高度同时写在 .workbench 的高度算式与 .wb-bar 的
// 粘滞偏移里；时间轴轨道步长只写在 EventTimeline.tsx 的算式里；未命中标签定义的回退色
// #8e8e93 直接写在渲染逻辑里。改一处忘另一处就错行/错位，而且评审无法用一条 grep 对账。
//
// 判据（docs/2026-10-21-multi-role-review-remediation-plan.md P2-7）：
//   grep -n '52px\|34px\|#8e8e93' web/src/styles/annotation.css web/src/annotation/EventTimeline.tsx
//   只允许命中令牌/常量定义处。本用例把"grep 口径"与"规则里真的引用了令牌"一起钉住，
//   避免把字面值挪到注释里就算通过。
//
// 运行：node web/test_design_tokens.mjs
// 判别性自证：
//   1) 把 annotation.css 的 top: var(--top-bar-h) 改回 52px → "无硬编码"失败；
//   2) 把 EventTimeline.tsx 的 kTrackHeightPx 改成 30 → "令牌与常量一致"失败；
//   3) 把 .event 的 height 改回 26px → ".event 规则引用令牌"失败。

import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const strTokens = readFileSync(`${kRoot}/src/styles/tokens.css`, "utf8");
const strCss = readFileSync(`${kRoot}/src/styles/annotation.css`, "utf8");
const strTsx = readFileSync(`${kRoot}/src/annotation/EventTimeline.tsx`, "utf8");
const strPage = readFileSync(`${kRoot}/src/pages/Annotation.tsx`, "utf8");

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.error(`FAIL ${strWhat}`);
  }
};

const tokenValue = (strName) => {
  const m = new RegExp(`--${strName}:\\s*([^;]+);`).exec(strTokens);
  return m ? m[1].trim() : null;
};
const pxNumber = (strValue) => {
  const m = /^(-?\d+(?:\.\d+)?)px$/.exec(strValue ?? "");
  return m ? Number(m[1]) : NaN;
};
// rem 按根字号 16px 折算成 px，用于与既有 px 令牌对账；其它单位返回 NaN。
const remToPx = (strValue) => {
  const m = /^(-?\d+(?:\.\d+)?)rem$/.exec(String(strValue ?? "").trim());
  return m ? Number(m[1]) * 16 : pxNumber(strValue);
};
// 取某个选择器的规则块正文。选择器按字面匹配（转义正则元字符），要求 `{` 紧跟在
// 选择器之后，因此 .event 不会命中 .event.selected；选择器内部含空格/点（如
// ".event .handle.start"）同样成立。
function blockBody(strSource, strSelector) {
  const strEscaped = strSelector.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  const m = new RegExp(`(?:^|\\n)${strEscaped}\\s*\\{([\\s\\S]*?)\\n\\}`).exec(strSource);
  return m ? m[1] : "";
}
const declaresVar = (strSelector, strProp, strToken) =>
  new RegExp(`\\b${strProp}:\\s*var\\(--${strToken}\\)`).test(blockBody(strCss, strSelector));

console.log("P2-7 设计令牌：顶栏高度与时间轴几何在 tokens.css 有唯一定义");
{
  check(pxNumber(tokenValue("top-bar-h")) > 0,
        `tokens.css 定义 --top-bar-h（实际 ${tokenValue("top-bar-h")}）`);
  check(pxNumber(tokenValue("track-h")) > 0,
        `tokens.css 定义 --track-h（实际 ${tokenValue("track-h")}）`);
  check(pxNumber(tokenValue("track-pad")) > 0,
        `tokens.css 定义 --track-pad（实际 ${tokenValue("track-pad")}）`);
  for (const strName of ["event-h", "event-line-h", "event-radius"]) {
    check(pxNumber(tokenValue(strName)) > 0,
          `tokens.css 定义 --${strName}（实际 ${tokenValue(strName)}）`);
  }
  // 事件字号必须落在四档字阶内：引用 --type-aux-size，而不是再写一个 12px。
  check(tokenValue("event-font") === "var(--type-aux-size)",
        `--event-font 引用 --type-aux-size（实际 ${tokenValue("event-font")}）`);
}

console.log("P2-7 设计令牌：判据 grep 只命中定义处（与评审命令同一口径）");
{
  const vHardCoded = [];
  for (const [strFile, strSource] of [
    ["annotation.css", strCss],
    ["EventTimeline.tsx", strTsx],
  ]) {
    strSource.split("\n").forEach((strLine, nIdx) => {
      if (/52px|34px|#8e8e93/.test(strLine)) {
        vHardCoded.push(`${strFile}:${nIdx + 1}: ${strLine.trim()}`);
      }
    });
  }
  // 判据只针对固定令牌值（52px/34px/回退色 #8e8e93）：这三个字面值不允许再出现在
  // annotation.css 或 EventTimeline.tsx。事件配色表 kEventColors 是有意集中声明的
  // 调色板（每个事件一种颜色），不属于该 grep 口径。
  check(vHardCoded.length === 0,
        `annotation.css 与 EventTimeline.tsx 无 52px/34px/#8e8e93 字面值（发现 ${vHardCoded.length} 处：${vHardCoded.join(" | ") || "无"}）`);
  // 审核曲线画幅高：面板作用域的命名令牌唯一定义，规则一律引用变量。
  // 令牌值与时间轴轨道同高（--track-h），可用 rem 表达，避免再写一个固定 px 字面值。
  const strCurveBlock = blockBody(strCss, ".rcv-panel");
  const mCurveRow = /--curve-row-h:\s*([^;]+);/.exec(strCurveBlock);
  check(mCurveRow !== null && pxNumber(tokenValue("track-h")) === remToPx(mCurveRow[1]),
        `曲线画幅高与 --track-h 同高（${mCurveRow?.[1]?.trim()} / ${tokenValue("track-h")}）`);
  check(declaresVar(".rcv-svg", "height", "curve-row-h"), ".rcv-svg 高度引用 --curve-row-h");
}

console.log("P2-7 设计令牌：TSX 常量与 CSS 令牌联动");
{
  const mTrack = /const kTrackHeightPx = (\d+);/.exec(strTsx);
  const mPad = /const kTrackPadPx = (\d+);/.exec(strTsx);
  check(mTrack !== null && Number(mTrack[1]) === pxNumber(tokenValue("track-h")),
        `kTrackHeightPx 与 --track-h 一致（${mTrack?.[1]} / ${tokenValue("track-h")}）`);
  check(mPad !== null && Number(mPad[1]) === pxNumber(tokenValue("track-pad")),
        `kTrackPadPx 与 --track-pad 一致（${mPad?.[1]} / ${tokenValue("track-pad")}）`);
  check(/nTracks \* kTrackHeightPx \+ kTrackPadPx \* 2/.test(strTsx),
        "内容总高由 kTrackHeightPx/kTrackPadPx 计算（无字面步长）");
  check(/tracks\[nIdx\] \* kTrackHeightPx \+ kTrackPadPx/.test(strTsx),
        "每层事件块的 top 由同一组常量计算");
  check(/const fnEventPaletteVars = \(/.test(strTsx) && /--ev-\$\{nSlot\}/.test(strTsx),
        "事件调色板集中声明（fnEventPaletteVars 引用 tokens.css 的 --ev-N 变量，JS 不持 hex）");
  check(/label\?\.color/.test(strTsx) && /--ev-color/.test(strTsx),
        "事件条颜色来自标签色（调色板与轨道共用同一颜色语义）");
  check(/-bg\$\{nIdx % 2 === 1 \? "-alt" : ""\}/.test(strTsx) || /color-mix/.test(strTsx),
        "相邻事件以深浅交替（-bg/-bg-alt 或 color-mix）区分，不改变颜色含义");
}

console.log("P2-7 设计令牌：样式规则引用令牌而非字面值");
{
  check(declaresVar(".event", "height", "event-h"), ".event 高度引用 --event-h");
  check(declaresVar(".event", "font-size", "event-font"), ".event 字号引用 --event-font");
  check(declaresVar(".event", "line-height", "event-line-h"), ".event 行高引用 --event-line-h");
  check(declaresVar(".event", "border-radius", "event-radius"), ".event 圆角引用 --event-radius");
  check(declaresVar(".event-preview", "height", "event-h"), ".event-preview 高度引用 --event-h");
  check(declaresVar(".event-preview", "border-radius", "event-radius"),
        ".event-preview 圆角引用 --event-radius");
  // 工作台视口高度是 calc 表达式，不能用 declaresVar 的字面匹配；单独断言 token 在其中。
  const strWorkbench = blockBody(strCss, ".workbench");
  check(/height:\s*calc\(100vh - var\(--top-bar-h\)/.test(strWorkbench),
        ".workbench 高度算式引用 --top-bar-h");
  // 顶部命令条已移入右栏，--top-bar-h 只剩工作台高度这一处消费；
  // 断言"至少一处"防止令牌定义后无人引用变成死代码。
  check((strCss.match(/var\(--top-bar-h\)/g) ?? []).length >= 1,
        "--top-bar-h 在 annotation.css 至少一处消费");
}

console.log("右栏层级：选中检查器置顶、一次性表单折叠、操作区粘性");
{
  check(/selected !== null && \(\s*<div className="wb-inspector wb-selected"/.test(strPage),
        "只有选中事件时才渲染检查器卡（置顶）");
  check(/<details className="wb-inspector wb-precheck"[^>]*>/.test(strPage),
        "结果与失败原因折叠为“提交前检查”");
  // 新契约：标签预设面板移除；标签数据仍由 useLabels 无条件加载（颜色/名称/AI 校验）。
  check(!/<details className="wb-labels/.test(strPage),
        "标签预设面板已移除（标签数据仍由 useLabels 加载）");
  check(/grid-column:\s*2/.test(blockBody(strCss, ".wb-actions")),
        "宽屏操作区在右栏顶部（与可滚动内容分离）");
  check(/@media \(max-width: 1180px\)[\s\S]*?position:\s*sticky[\s\S]*?top:\s*var\(--top-bar-h\)/
          .test(strCss),
        "≤1180 操作区收成粘在顶栏下的紧凑命令条");
  check(/\.wb-side::after/.test(strCss) && /linear-gradient/.test(strCss),
        "右栏有底部渐隐提示");
}

console.log("响应式：1024–1180 让视频优先");
{
  check(/grid-template-columns:[^;]*clamp\(300px, 24vw, 360px\)/.test(strCss),
        "右栏宽度随视口流体收缩（300–360px）");
  check(/@media \(max-width: 1180px\)/.test(strCss), "1180px 以下切换为上下布局");
  const strNarrow = strCss.slice(strCss.indexOf("@media (max-width: 1180px)"),
                                 strCss.indexOf("@media (min-width: 721px)"));
  check(/height:\s*auto/.test(strNarrow) && /grid-template-columns:\s*1fr/.test(strNarrow),
        "窄屏工作台改为自然高度 + 单列");
  check(/position:\s*sticky/.test(strNarrow) && /top:\s*var\(--top-bar-h\)/.test(strNarrow),
        "窄屏操作区粘在顶栏下，滚动时仍可保存/发布");
}

console.log("收尾：瞬时标记、标签菜单与焦点可见");
{
  check(/\.event\.point::before/.test(strCss), "瞬时事件绘制菱形标记而不是窄条");
  check(/className=\{?\"?event-menu-item/.test(strTsx) || /event-menu-item/.test(strTsx),
        "事件标签菜单是按钮列表，不再用原生 select");
  check(/event-editor/.test(strTsx),
        "事件条文字用行内输入框编辑（自由文本）");
  check(/\.workbench :focus-visible/.test(strCss) && /\.cam :focus-visible/.test(strCss),
        "键盘焦点在白色面板与黑色画面上都可见");
}

console.log("macOS 九档字阶、等宽数字与 4px 表格网格");
{
  for (const strName of ["page", "section", "body", "aux"]) {
    check(tokenValue(`type-${strName}-size`) !== null, `定义 --type-${strName}-size`);
  }
  // 2026-12 平台原生重设计：字阶换成 macOS Human Interface 九档。
  // 旧世界（34/19/14/13 四档 + 11 微型档）的断言已废止，语义别名由九档派生。
  const jsScale = {
    "large-title": "26px",
    "title1": "22px",
    "title2": "17px",
    "title3": "15px",
    "body": "13px",
    "headline": "13px",
    "callout": "12px",
    "footnote": "11px",
    "caption": "10px",
  };
  const vScaleWrong = Object.entries(jsScale)
    .filter(([strName, strPx]) => tokenValue(`type-${strName}-size`) !== strPx)
    .map(([strName, strPx]) => `--type-${strName}-size=${tokenValue(`type-${strName}-size`) ?? "(缺失)"}≠${strPx}`);
  check(vScaleWrong.length === 0,
        `九档字阶为 26/22/17/15/13/13/12/11/10（不符: ${vScaleWrong.join(" | ") || "无"}）`);
  // 衬线已删除：--font-display 不得再定义；界面字体必须是系统无衬线栈。
  check(tokenValue("font-display") === null,
        `--font-display 已删除（衬线不再存在；实际 ${tokenValue("font-display") ?? "未定义"}）`);
  check(/--font-ui:\s*[^;]*\bsystem-ui\b/.test(strTokens),
        "--font-ui 引用 system-ui");
  const strFontUi = tokenValue("font-ui") ?? "";
  check(/-apple-system\b/.test(strFontUi) && /\bsystem-ui\b/.test(strFontUi),
        "系统无衬线栈同时含 -apple-system 与 system-ui");
  const vCssFiles = ["home.css", "login.css", "shell.css", "annotation.css"];
  const vHard = [];
  for (const strFile of vCssFiles) {
    const strBody = readFileSync(`${kRoot}/src/styles/${strFile}`, "utf8");
    for (const m of strBody.matchAll(/font-size:\s*(\d+(?:\.\d+)?)px/g)) {
      vHard.push(`${strFile}:${m[1]}px`);
    }
  }
  check(vHard.length === 0, `面样式无硬编码字号（发现 ${vHard.join(" | ") || "无"}）`);
  check(/\.num \{[^}]*font-family: var\(--font-mono\)[^}]*font-variant-numeric: tabular-nums/s.test(strTokens),
        "数字/ID 使用 --font-mono + tabular-nums");
  check(/\.unit \{[^}]*font-size: var\(--type-aux-size\)[^}]*color: var\(--text-2\)/s.test(strTokens),
        "量纲降一级并弱化为 --text-2");
  check(/padding: var\(--space-2\) var\(--space-3\)/.test(blockBody(strTokens, "table.list th,\ntable.list td")) ||
        /padding: var\(--space-2\) var\(--space-3\)/.test(strTokens),
        "表格单元格内边距落在 4px 网格");
}

// ---------------------------------------------------------------------------
// macOS 世界锁（2026-12 平台原生重设计）。
//
// 这一组只钉住"换世界之后必须仍然成立"的 macOS 事实，与上面 50 条通用契约互不重叠：
//   a) 选中色必须是不透明色：半透明叠色会随底材变化，实测把白字压到 2.69:1；
//   b) 材质与三级阴影存在，且深色单独取值（深色复用浅色值 = 没做深色模式）；
//   c) 圆角档位 10/12/5 不能漂移（卡片/弹层/控件三档是 macOS 的实际档）；
//   d) 旧世界色相（纸面米白与陶土橙）必须从源码里消失，防回滚。
//      范围仅限 src/styles 下的样式表：设计令牌与面板样式不得再写死旧色相。
//      冒烟脚本里的接口桩数据（如 annotation-labels 的 label.color: '#D97757'）不在此列——
//      那是用户可自定义的标签业务数据，不是设计色；真实库里完全可能存在旧色标签，
//      改桩去迁就设计反而会掩盖这个场景。Lead 2026-12-02 裁决。
// ---------------------------------------------------------------------------

// 取 :root 主块（不含任何 @media 子块）里的令牌值。
// 注意顶注里也写着 "@media (prefers-color-scheme: dark)"，所以必须定位真正的
// 条件块（"@media" 后紧跟 "{" 结构），不能简单按第一个 "@media" 截断。
function rootBlock(strSource) {
  const nRoot = strSource.indexOf(":root {");
  const nOpen = nRoot === -1 ? -1 : strSource.indexOf("{", nRoot);
  if (nOpen === -1) return "";
  let nDepth = 1;
  let i = nOpen + 1;
  while (i < strSource.length && nDepth > 0) {
    if (strSource[i] === "{") nDepth += 1;
    else if (strSource[i] === "}") nDepth -= 1;
    i += 1;
  }
  return nDepth === 0 ? strSource.slice(nOpen + 1, i - 1) : "";
}
// 取 @media (prefers-color-scheme: dark) 顶层块正文（括号配平，含内部 :root 包裹）。
function mediaBlock(strSource, strQuery) {
  // 逐行定位前缀，跳过注释里的同名条件（注释行不含 "@media ... {"）。
  const reHead = new RegExp(`^\\s*${strQuery.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")}\\s*\\{`, "m");
  const mHead = reHead.exec(strSource);
  if (mHead === null) return null;
  const nAt = mHead.index;
  const nOpen = strSource.indexOf("{", nAt);
  if (nOpen === -1) return null;
  let nDepth = 1;
  let i = nOpen + 1;
  while (i < strSource.length && nDepth > 0) {
    if (strSource[i] === "{") nDepth += 1;
    else if (strSource[i] === "}") nDepth -= 1;
    i += 1;
  }
  return nDepth === 0 ? strSource.slice(nOpen + 1, i - 1) : null;
}
// 取**最终生效**的声明：同一块内重复声明后者覆盖前者（CSS 层叠），所以取最后一处。
// 若只取第一处，深色块里"先写旧值再写修正值"的写法会被误判成不达标/不透明。
const valueIn = (strSource, strName) => {
  const re = new RegExp(`--${strName}:\\s*([^;]+);`, "g");
  let strLast = null;
  for (const m of (strSource ?? "").matchAll(re)) strLast = m[1].trim();
  return strLast;
};
// 令牌可能是别名（--accent-selected 被 --accent-select 引用），顺链解到字面值。
const resolveToken = (strSource, strName, nHop = 0) => {
  const strValue = valueIn(strSource, strName);
  if (strValue === null || nHop > 4) return strValue;
  const m = /^var\(--([\w-]+)\)$/.exec(strValue);
  return m ? resolveToken(strSource, m[1], nHop + 1) : strValue;
};
// 不透明色：十六进制 / rgb()/hsl() 无 alpha / 具名色。rgba() 或带第四分量的
// rgb(a b c / d) 一律算半透明——这正是本次回归的形态。
const isOpaqueColor = (strValue) => {
  const str = String(strValue ?? "").trim().toLowerCase();
  if (str === "") return false;
  if (/^#[0-9a-f]{3}$|^#[0-9a-f]{6}$/.test(str)) return true;
  if (/^rgb\([\s\d.,%]+\)$/.test(str) && !str.includes("/")) return true;
  if (/^hsl\([\s\d.,%]+\)$/.test(str) && !str.includes("/")) return true;
  if (/^(transparent|currentcolor)$/.test(str)) return false;
  if (/^[a-z]+$/.test(str)) return true;
  return false;
};

const strRoot = rootBlock(strTokens);
const strDark = mediaBlock(strTokens, "@media (prefers-color-scheme: dark)");
const strReducedTransparency = mediaBlock(strTokens, "@media (prefers-reduced-transparency: reduce)");

console.log("macOS 世界锁：选中色必须是不透明色（半透明叠色会把白字压到 4.5:1 以下）");
{
  check(strDark !== null, "能解析到 prefers-color-scheme: dark 块（否则下面的深色断言会空转）");
  const strLightSelected = resolveToken(strRoot, "accent-selected");
  const strDarkSelected = resolveToken(strDark, "accent-selected");
  check(strLightSelected !== null && isOpaqueColor(strLightSelected),
        `浅色 --accent-selected 为不透明色（实际 ${strLightSelected ?? "(缺失)"}）`);
  check(strDarkSelected !== null && isOpaqueColor(strDarkSelected),
        `深色 --accent-selected 为不透明色（实际 ${strDarkSelected ?? "(缺失)"}）`);
  check(!/^rgba?\(/i.test(strLightSelected ?? "") && !/^rgba?\(/i.test(strDarkSelected ?? ""),
        "两模式都不以 rgba( 开头（防 rgba(9,129,255,.749) 这类叠色回归）");
  check(strLightSelected !== strDarkSelected,
        `深色选中色单独取值（浅 ${strLightSelected} / 深 ${strDarkSelected}）`);
  // 选中项文字一律纯白：深蓝实底 + 白字是裁决 1 的唯一达标组合。
  const strOnAccent = valueIn(strRoot, "on-accent");
  check(/^#fff(df|fff)?$/i.test(String(strOnAccent ?? "").trim()),
        `选中项文字为纯白 --on-accent（实际 ${strOnAccent ?? "(缺失)"}）`);
}

console.log("macOS 世界锁：材质与 reduced-transparency 降级");
{
  check(valueIn(strRoot, "material") !== null, "--material 存在");
  check(strReducedTransparency !== null, "能解析到 prefers-reduced-transparency: reduce 块");
  const strBlur = valueIn(strReducedTransparency, "material-blur");
  check(strBlur !== null && /^none$/i.test(strBlur),
        `reduced-transparency 下 --material-blur 为 none（实际 ${strBlur ?? "(未覆盖)"}）`);
  check(valueIn(strRoot, "material-blur") !== null &&
        !/^none$/i.test(valueIn(strRoot, "material-blur")),
        `默认模式保留真模糊（实际 ${valueIn(strRoot, "material-blur")}）`);
}

console.log("macOS 世界锁：三级阴影存在且深色单独取值");
{
  const vWrong = [];
  for (const strName of ["shadow-card", "shadow-pop", "shadow-drawer"]) {
    const strLight = valueIn(strRoot, strName);
    const strDarkValue = valueIn(strDark, `${strName}`);
    // 阴影值形如 "0 1px 3px rgba(...)" 或带多重阴影（逗号分隔）。按数字解析前三个分量：
    // offsetX 允许 0，offsetY/blur 必须是 px 正数；这样 "none"/纯色/空值都会被挡下。
    const vParts = String(strLight ?? "").trim().split(/\s+/);
    const nPx = (s) => {
      const m = /^(-?\d+(?:\.\d+)?)px$/.exec(s);
      return m ? Number(m[1]) : NaN;
    };
    // 无单位 0 是合法 offset（"0 1px 3px …"）；其余分量必须带 px 且为正。
    const bZeroOffset = vParts[0] === "0";
    const bShadowShape = (bZeroOffset || nPx(vParts[0]) === 0 || Number.isFinite(nPx(vParts[0])))
      && nPx(vParts[1]) > 0 && nPx(vParts[2]) > 0;
    if (strLight === null) vWrong.push(`${strName} 浅色缺失`);
    else if (!bShadowShape) vWrong.push(`${strName} 浅色不是阴影值（${strLight}）`);
    if (strDarkValue === null) vWrong.push(`${strName} 深色缺失`);
    else if (strDarkValue === strLight) vWrong.push(`${strName} 深色复用浅色值`);
  }
  check(vWrong.length === 0, `三级阴影齐备且深色单独取值（问题: ${vWrong.join(" | ") || "无"}）`);
}

console.log("macOS 世界锁：圆角档位 10/12/5");
{
  check(tokenValue("radius-card") === "10px",
        `--radius-card=10px（实际 ${tokenValue("radius-card")}）`);
  check(tokenValue("radius-pop") === "12px",
        `--radius-pop=12px（实际 ${tokenValue("radius-pop")}）`);
  check(tokenValue("radius-control") === "5px",
        `--radius-control=5px（实际 ${tokenValue("radius-control")}）`);
}

// WCAG 2.1 相对亮度与对比度：形状与裁决 4/裁决 1 的复算口径一致，不做近似。
const srgbToLinear = (n) => (n <= 0.03928 ? n / 12.92 : ((n + 0.055) / 1.055) ** 2.4);
const relativeLuminance = (strHex) => {
  const str = String(strHex ?? "").trim().replace(/^#/, "");
  if (!/^[0-9a-f]{6}$/i.test(str)) return NaN;
  const v = [0, 2, 4].map((i) => parseInt(str.slice(i, i + 2), 16) / 255).map(srgbToLinear);
  return 0.2126 * v[0] + 0.7152 * v[1] + 0.0722 * v[2];
};
const contrastRatio = (strA, strB) => {
  const a = relativeLuminance(strA);
  const b = relativeLuminance(strB);
  if (!Number.isFinite(a) || !Number.isFinite(b)) return NaN;
  const [hi, lo] = a > b ? [a, b] : [b, a];
  return (hi + 0.05) / (lo + 0.05);
};
// 取某个选择器（多选择器时逐个试）的规则块；跳过 @media 前缀，直接在全文中按行首找。
function ruleBlockNear(strSource, strSelector) {
  const vResults = [];
  const re = new RegExp(`(?:^|\\n)\\s*${strSelector.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")}\\s*\\{[^}]*\\}`, "g");
  for (const m of strSource.matchAll(re)) vResults.push(m[0]);
  return vResults;
}

console.log("macOS 世界锁：窗口等效底 --window-backdrop（深浅各自取值）");
{
  const strLightWindow = valueIn(strRoot, "window-backdrop");
  const strDarkWindow = valueIn(strDark, "window-backdrop");
  check(strLightWindow !== null && isOpaqueColor(strLightWindow),
        `浅色 --window-backdrop 存在且为不透明色（实际 ${strLightWindow ?? "(缺失)"}）`);
  check(strDarkWindow !== null && isOpaqueColor(strDarkWindow),
        `深色 --window-backdrop 存在且为不透明色（实际 ${strDarkWindow ?? "(缺失)"}）`);
  check(strLightWindow !== strDarkWindow,
        `深浅窗口底各自取值（浅 ${strLightWindow} / 深 ${strDarkWindow}）`);
}

console.log("macOS 世界锁：主按钮是纯色实心（裁决 2：不采用渐变）");
{
  // 主按钮的底必须是单一 var(--accent-fill)，不能是 linear-gradient(...)。
  const vPrimary = [...strTokens.matchAll(/(?:^|\n)\s*button\.primary,[\s\S]{0,80}?\{[^}]*\}/g)].map((m) => m[0]);
  const strPrimaryBlock = vPrimary[0] ?? "";
  check(strPrimaryBlock !== "", "能定位 button.primary 规则块（否则下面的断言会空转）");
  check(/background:\s*var\(--accent-fill\);/.test(strPrimaryBlock),
        "主按钮 background 为单一 var(--accent-fill)");
  check(!/gradient\(/i.test(strPrimaryBlock),
        "主按钮规则块内不出现 gradient()（渐变不属于 macOS 语言）");
  // 全局兜底：任何主按钮规则都不得用渐变铺底。
  const vAllPrimary = [...strTokens.matchAll(/(?:^|\n)\s*[^\n{]*\.primary[^\n{]*\{[^}]*\}/g)].map((m) => m[0]);
  const vGradients = vAllPrimary.filter((s) => /background[^;]*gradient/i.test(s));
  check(vGradients.length === 0,
        `没有任何 .primary 规则用渐变铺底（发现 ${vGradients.length} 处）`);
  check(valueIn(strRoot, "brand-gradient") === null,
        "--brand-gradient 死令牌已删除");
}

console.log("macOS 世界锁：--accent-fill 白字对比度达标（浅 / 深）");
{
  const strLightFill = resolveToken(strRoot, "accent-fill");
  const strDarkFill = resolveToken(strDark, "accent-fill");
  check(strLightFill === "#0071e3",
        `浅色 --accent-fill=#0071e3（实际 ${strLightFill ?? "(缺失)"}）`);
  check(strDarkFill === "#0070e8",
        `深色 --accent-fill=#0070e8（实际 ${strDarkFill ?? "(缺失)"}）`);
  const nLight = contrastRatio(strLightFill, "#ffffff");
  const nDark = contrastRatio(strDarkFill, "#ffffff");
  check(nLight >= 4.5, `浅色主按钮白字对比度 ≥4.5:1（实测 ${nLight.toFixed(2)}:1）`);
  check(nDark >= 4.5, `深色主按钮白字对比度 ≥4.5:1（实测 ${nDark.toFixed(2)}:1）`);
  // 按下态也必须是纯色且同样达标。
  const strLightPressed = resolveToken(strRoot, "accent-fill-pressed");
  const strDarkPressed = resolveToken(strDark, "accent-fill-pressed");
  const nPressedLight = contrastRatio(strLightPressed, "#ffffff");
  const nPressedDark = contrastRatio(strDarkPressed, "#ffffff");
  check(nPressedLight >= 4.5 && nPressedDark >= 4.5,
        `按下态白字同样 ≥4.5:1（浅 ${nPressedLight.toFixed(2)}:1 / 深 ${nPressedDark.toFixed(2)}:1）`);
}

console.log("macOS 世界锁：旧世界色相不得残留在源码里");
{
  // 分辨率放到具体文件与行号，失败时能直接定位，而不是只说"有一处"。
  const vFiles = ["home.css", "login.css", "shell.css", "annotation.css", "dialog.css",
                  "quality.css", "training.css", "users.css", "tokens.css"];
  const vHits = [];
  for (const strFile of vFiles) {
    const vLines = readFileSync(`${kRoot}/src/styles/${strFile}`, "utf8").split("\n");
    vLines.forEach((strLine, nIdx) => {
      const m = /(faf9f5|d97757|b5522f|a8492b)/i.exec(strLine);
      if (m) vHits.push(`${strFile}:${nIdx + 1} ${m[1]}`);
    });
  }
  check(!/(faf9f5|d97757|b5522f|a8492b)/i.test(strTokens),
        `tokens.css 不含旧世界色相 faf9f5/d97757/b5522f/a8492b（命中 ${vHits.filter((s) => s.startsWith("tokens.css")).join(" | ") || "无"}）`);
  // 另外四份面样式（非令牌层）不得把旧色相写回任何属性。
  const vPanels = vHits.filter((s) => !s.startsWith("tokens.css"));
  check(vPanels.length === 0,
        `面样式不含旧世界色相（命中: ${vPanels.join(" | ") || "无"}）`);
}

console.log("发布审核：不可逆动作必须二次确认");
{
  check(/className="publish-review"/.test(strPage) &&
        /role="dialog"/.test(strPage) && /aria-modal="true"/.test(strPage),
        "发布前打开发布审核 dialog");
  check(/确认提交质检/.test(strPage) && /disabled=\{bOutcomeMissing/.test(strPage),
        "未填写结果时确认按钮禁用");
  check(/\.publish-review \{/.test(strCss) && /position: fixed/.test(blockBody(strCss, ".publish-review")),
        "审核单以固定层覆盖工作台");
  check(/\.banner\.ok \{[^}]*background: var\(--tint-green-bg\)/.test(strCss),
        "发布成功提示使用绿色背景而非警告色");
}

console.log(nFailed === 0 ? "\n设计令牌契约全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
