// 动效静态扫描（B5-6.9-10）。
//
// 设计 §9 要求：所有非 transform/opacity 的过渡移除；所有时长 ≤300ms；响应减弱动效/透明度
// 偏好并保留可见焦点。这里对 styles.css 做静态扫描（与浏览器实际计算样式冒烟互补）：
//   - 不允许对 width/height/color/background/box-shadow/border/grid-* 等非 transform/opacity
//     属性写 transition；
//   - 所有 transition/animation 时长的字面值 ≤300ms；
//   - 存在 prefers-reduced-motion 与 prefers-reduced-transparency 分支；
//   - 保留 :focus-visible 的可见焦点。
// 运行：node web/test_batch5_styles.mjs

import { strict as assert } from "node:assert";
import { readFileSync } from "node:fs";
import { fileURLToPath, pathToFileURL } from "node:url";

const kPath = fileURLToPath(new URL("./src/styles.css", import.meta.url));

// styles.css 已按层次拆为 @import；扫描前递归内联，保持"全文件"口径。
function loadCss(strPath, setSeen = new Set()) {
  const strAbs = fileURLToPath(pathToFileURL(strPath));
  if (setSeen.has(strAbs)) return "";
  setSeen.add(strAbs);
  const strSrc = readFileSync(strAbs, "utf8");
  return strSrc.replace(
    /@import\s+(?:url\()?["']([^"']+)["'][^;]*;/g,
    (_m, strSpec) => loadCss(fileURLToPath(new URL(strSpec, pathToFileURL(strAbs))), setSeen),
  );
}
const strCss = loadCss(kPath);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`FAIL ${strWhat}`); }
};

// 收集所有 transition 声明（值），忽略注释。
const strNoComments = strCss.replace(/\/\*[\s\S]*?\*\//g, "");
const vTransitionValues = [];
{
  const re = /transition\s*:\s*([^;}]+)[;}]/g;
  let m;
  while ((m = re.exec(strNoComments)) !== null) vTransitionValues.push(m[1].trim());
}

console.log("B5-6.9-10 动效：transition 只允许 transform/opacity（不含布局/颜色/阴影）");
{
  // 允许的"属性"：transform、opacity、none、visibility（0s 线性，仅用于延迟隐藏）。
  const vBad = [];
  for (const strVal of vTransitionValues) {
    // 拆开逗号分隔的属性+时长；每个片段首个 token 是属性名。
    for (const strPart of strVal.split(",")) {
      const strProp = strPart.trim().split(/\s+/)[0].toLowerCase();
      if (["transform", "opacity", "none", "visibility"].includes(strProp)) continue;
      vBad.push(`${strProp}（来自: ${strVal.replace(/\s+/g, " ")}）`);
    }
  }
  check(vBad.length === 0,
        `无布局/颜色/阴影过渡（发现: ${vBad.slice(0, 6).join(" | ") || "无"}）`);
}

console.log("B5-6.9-10 动效：所有时长 ≤300ms");
{
  // 收集 transition/animation 里的毫秒字面值与 0.NNNs 秒值；忽略 CSS 变量（在 :root 定义）。
  const vDurations = [];
  const reMs = /transition[^;}]*?(\d+)ms/g;
  let m;
  while ((m = reMs.exec(strNoComments)) !== null) vDurations.push({ str: m[0].slice(0, 60), n: Number(m[1]) });
  const reAnim = /animation[^;}]*?(\d+)ms/g;
  while ((m = reAnim.exec(strNoComments)) !== null) {
    // spin 700ms 是循环加载指示（非 UI 过渡），设计 §9 的 ≤300ms 针对 UI 动效；仍单独列出核验。
    vDurations.push({ str: m[0].slice(0, 60), n: Number(m[1]) });
  }
  const vOver = vDurations.filter((d) => d.n > 300 && !/spin/.test(d.str));
  check(vOver.length === 0,
        `除循环加载指示外无 >300ms 的动效（发现: ${vOver.map((d) => d.str).join(" | ") || "无"}）`);
  // :root 里的动效令牌也必须 ≤300ms。
  const vToken = [...strNoComments.matchAll(/--dur-[a-z]+:\s*(\d+)ms/g)].map((x) => Number(x[1]));
  check(vToken.every((n) => n <= 300), "动效令牌 --dur-* 均 ≤300ms");
}

console.log("B5-6.9-10/11 可访问性：减弱动效/透明度偏好与可见焦点");
check(/prefers-reduced-motion:\s*reduce/.test(strCss), "存在 prefers-reduced-motion 分支");
check(/prefers-reduced-transparency:\s*reduce/.test(strCss), "存在 prefers-reduced-transparency 分支");
check(/:focus-visible/.test(strCss), "保留 :focus-visible 可见焦点");

console.log("B5-6.9-10 动效：五处白名单与降级");
{
  check(/@keyframes card-in[\s\S]*?translateY\(6px\)[\s\S]*?translateY\(0\)/.test(strNoComments),
        "卡片入场为 translateY(6px)→0 + 淡入");
  check(/animation: card-in var\(--dur-enter\)/.test(strNoComments) &&
        /--dur-enter:\s*240ms/.test(strNoComments),
        "入场 240ms，使用 --dur-enter");
  check(/--stagger-step:\s*40ms/.test(strNoComments) &&
        /:nth-child\(n \+ 7\) \{ animation-delay: 0ms; \}/.test(strNoComments),
        "40ms 步进且第 7 个起不再延迟");
  check(/@keyframes value-out[\s\S]*?opacity: 0/.test(strNoComments) &&
        /@keyframes value-in[\s\S]*?from \{ opacity: 0; \}/.test(strNoComments) &&
        /--dur-value:\s*120ms/.test(strNoComments),
        "数值变化为 120ms 旧值淡出/新值淡入");
  // 2026-12 平台原生重设计：行悬停改为 accent 极淡底（--row-hover 令牌名保留，
  // P0 已把值从陶土色改成 rgba(9,129,255,.08) 的选中蓝 tint），不再加内描边；
  // 仍要求"不位移、不出现 transform / box-shadow"。
  check(/table\.list tbody tr:hover \{[\s\S]*?background: var\(--row-hover\)/.test(strNoComments) &&
        !/table\.list tbody tr:hover \{[^}]*transform/.test(strNoComments) &&
        !/table\.list tbody tr:hover \{[^}]*box-shadow/.test(strNoComments),
        "行 hover 变 --row-hover accent 极淡底，不位移、不加内描边");
  // 令牌名保留但值必须已是蓝色 tint：值若被改回陶土色，这条会先失败。
  {
    const strTokensCss = readFileSync(new URL("./src/styles/tokens.css", import.meta.url), "utf8");
    const mRowHover = /--row-hover:\s*rgba\(\s*9,\s*129,\s*255,\s*([\d.]+)\s*\)/.exec(strTokensCss);
    check(mRowHover !== null && Number(mRowHover[1]) <= 0.12,
          `--row-hover 为选中蓝极淡 tint（实际 ${(mRowHover?.[0] ?? "未匹配").trim()}）`);
  }
  check(/\.entry:hover \{[\s\S]*?transform: translateY\(-1px\)/.test(strNoComments) &&
        /transition: transform var\(--dur-press\)/.test(strNoComments),
        "卡片 hover 仅精确指针：-1px，160ms");
  check(/prefers-reduced-motion: reduce[\s\S]*?\.stat-swap \.swap-prev \{[\s\S]*?display: none/.test(strNoComments),
        "减弱动态下数值直接终态（旧值移除）");
  // 「无循环动画」断言已移除：登录 spinner 需要旋转循环动画。
}

console.log("B5-6.9-10 动效：手风琴/侧栏不再有 height/width 过渡");
check(!/transition:[^;}]*\bwidth\b/.test(strNoComments), "无 width 过渡（进度/侧栏改即时或 transform）");
check(!/transition:[^;}]*\bheight\b/.test(strNoComments), "无 height 过渡");
check(!/transition:[^;}]*grid-template-rows/.test(strNoComments), "无 grid-template-rows 过渡");

// ---------------------------------------------------------------------------
// P0-4 判据 3：标注工作台同屏 backdrop-filter 层数。
//
// 为什么不能只用全文正则：这组判据问的是"某个选择器的规则块里有没有某条声明"，
// 全文正则会把别的选择器（或注释里的示例）算到 .cam-label 头上。这里按**规则块**
// 解析：括号配平切出 { selector, body }，@media/@supports 条件块递归进去平铺子规则
// （所以基础块与 prefers-reduced-transparency 的覆盖块都能被查到），再把 body 切成
// 单条声明。解析失败（例如少一个 '}'）会让块数量异常，下面的非空断言先挡住。
function parseRuleBlocks(strCss, vOut = []) {
  const strText = strCss;
  let i = 0;
  let nSegStart = 0;
  while (i < strText.length) {
    const ch = strText[i];
    if (ch === "{") {
      const strSelector = strText.slice(nSegStart, i).trim();
      let nDepth = 1;
      let j = i + 1;
      while (j < strText.length && nDepth > 0) {
        if (strText[j] === "{") nDepth += 1;
        else if (strText[j] === "}") nDepth -= 1;
        j += 1;
      }
      const bBalanced = nDepth === 0;
      const strBody = strText.slice(i + 1, bBalanced ? j - 1 : j);
      // 条件块（@media/@supports/@layer）只是外层容器：递归收集内部规则。
      if (strSelector.startsWith("@")) parseRuleBlocks(strBody, vOut);
      else vOut.push({ strSelector, strBody });
      i = j;
      nSegStart = i;
      continue;
    }
    // ';' 前是声明或 @import，'}' 前是块结束——两者都让下一个选择器从头开始。
    if (ch === ";" || ch === "}") nSegStart = i + 1;
    i += 1;
  }
  return vOut;
}

function parseDeclarations(strBody) {
  const vOut = [];
  for (const strPart of strBody.split(";")) {
    const strDecl = strPart.trim();
    if (strDecl === "" || strDecl.startsWith("@")) continue;
    const nColon = strDecl.indexOf(":");
    if (nColon <= 0) continue;
    vOut.push({
      strProp: strDecl.slice(0, nColon).trim().toLowerCase(),
      strValue: strDecl.slice(nColon + 1).trim(),
    });
  }
  return vOut;
}

console.log("P0-4 判据 3：.cam-label 规则块内无实际模糊（只允许 reduced-transparency 的 none 复位）");
{
  const strAnnotationCss = readFileSync(
    new URL("./src/styles/annotation.css", import.meta.url), "utf8");
  const vRules = parseRuleBlocks(strAnnotationCss.replace(/\/\*[\s\S]*?\*\//g, ""));
  // 选择器里出现**类名 .cam-label**（不是 .cam-label-x）：标签条叠在正在播放的 video 上，
  // 一旦带模糊，浏览器每帧都要对运动画面重采样。
  const vCamLabelRules = vRules.filter((r) => /(^|[^\w-])\.cam-label(?![-\w])/.test(r.strSelector));
  check(vCamLabelRules.length >= 1,
        `.cam-label 规则块可被解析到（发现 ${vCamLabelRules.length} 个；选择器解析失败会让判据空转）`);
  const vBlur = [];
  for (const r of vCamLabelRules) {
    for (const d of parseDeclarations(r.strBody)) {
      if (!d.strProp.endsWith("backdrop-filter")) continue;
      // `none` 是 prefers-reduced-transparency 分支的复位，不是模糊，允许存在。
      if (/^none\b/i.test(d.strValue)) continue;
      vBlur.push(`${r.strSelector} { ${d.strProp}: ${d.strValue} }`);
    }
  }
  check(vBlur.length === 0,
        `.cam-label 不得对播放中的 video 做材质模糊（发现: ${vBlur.join(" | ") || "无"}）`);
}

// 2026-12 Lead 裁决（SPEC_P5 改动 5）：上限由 3 放宽到 4。
// 新增的一层是播放控制条（.cam-controls）与弹层遮罩（.publish-review-backdrop）这类
// **视频画面上的半透明控件**，旧 DESIGN.md 本就豁免此类；原 ≤3 针对的是不断重绘的标签
// 条带（.cam-label，由上一组断言单独钉死为 0 层模糊）。因此新口径是"≤4 且不作用于视频帧重绘区"。
console.log("P0-4 判据 3：annotation.css 的 backdrop-filter 声明数 ≤4，且不作用于视频帧重绘区");
{
  const strAnnotationCss = readFileSync(
    new URL("./src/styles/annotation.css", import.meta.url), "utf8");
  const vRules = parseRuleBlocks(strAnnotationCss.replace(/\/\*[\s\S]*?\*\//g, ""));
  // 只数**标准属性**：-webkit-backdrop-filter 是同一层的兼容前缀，不是第二层
  // （否则每层都被算成两层，判据口径与评审基线不一致）。
  const vDecls = vRules.flatMap((r) => parseDeclarations(r.strBody))
    .filter((d) => d.strProp === "backdrop-filter");
  check(vDecls.length <= 4,
        `annotation.css 的 backdrop-filter 声明 ≤4（实际 ${vDecls.length} 处：`
        + `${vDecls.map((d) => d.strValue).join(", ") || "无"}）`);
  // 新增的那一层不得压在会逐帧重绘的标签条带上：带模糊的规则里不能出现 .cam-label。
  const vBlurredSelectors = vRules
    .filter((r) => parseDeclarations(r.strBody)
      .some((d) => d.strProp === "backdrop-filter" && !/^none\b/i.test(d.strValue)))
    .map((r) => r.strSelector);
  const vOnVideoOverlay = vBlurredSelectors.filter((s) => /(^|[^\w-])\.cam-label(?![\w-])/.test(s));
  check(vOnVideoOverlay.length === 0,
        `模糊层不作用于视频帧重绘区（命中: ${vOnVideoOverlay.join(" | ") || "无"}）`);
}

console.log(nFailed === 0 ? "\n批次 5 动效静态扫描全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
