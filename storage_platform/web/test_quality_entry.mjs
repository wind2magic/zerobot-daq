// 质量工作流入口页契约（QualityEntry：capability 开启后的 tab 列表 / 翻页 / 回退）。
//
// 用真实组件（tsc 转 CJS + 最小 React 桩）驱动，只断言对外可观察行为：
//   - capability.enabled=true 时读取 quality 列表，MINE/PUBLIC 折叠成 state=RETURNED
//     加 mine/unassigned 参数，其余 tab 原样传 state；
//   - tab 计数、行内容（状态文案、接收人、动作按钮）与 actions 决定按钮文案；
//   - 点行动作按 state 归到 annotation / review；游标翻页与回到第一页；
//   - capability.enabled=false 时回退旧入口（annotation→AnnotationEntry，review→legacyQueue）；
//   - 读取失败把错误原样展示，不吞。
// 运行：node web/test_quality_entry.mjs

import { strict as assert } from "node:assert";
import { createRequire } from "node:module";
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import vm from "node:vm";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const require = createRequire(import.meta.url);
const ts = require("typescript");
const compile = (strFile) =>
  ts.transpileModule(readFileSync(join(kRoot, "src", strFile), "utf8"), {
    compilerOptions: {
      module: ts.ModuleKind.CommonJS,
      target: ts.ScriptTarget.ES2022,
      jsx: ts.JsxEmit.ReactJSX,
    },
  }).outputText;

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`FAIL ${strWhat}`); }
};

function createHooks() {
  const runtime = { active: { slots: [], cursor: 0 }, effects: [], dirty: false };
  const same = (a, b) => a && b && a.length === b.length && a.every((v, i) => Object.is(v, b[i]));
  const React = {
    useState(initial) {
      const f = runtime.active; const i = f.cursor++;
      if (!f.slots[i]) f.slots[i] = { value: typeof initial === "function" ? initial() : initial };
      return [f.slots[i].value, (next) => {
        f.slots[i].value = typeof next === "function" ? next(f.slots[i].value) : next;
        runtime.dirty = true;
      }];
    },
    useRef(initial) {
      const f = runtime.active; const i = f.cursor++;
      if (!f.slots[i]) f.slots[i] = { current: initial };
      return f.slots[i];
    },
    useMemo(fn, deps) {
      const f = runtime.active; const i = f.cursor++;
      if (!f.slots[i] || !same(f.slots[i].deps, deps)) f.slots[i] = { value: fn(), deps };
      return f.slots[i].value;
    },
    useCallback(fn, deps) { return React.useMemo(() => fn, deps); },
    memo: (component) => component,
    useEffect(fn, deps) {
      const f = runtime.active; const i = f.cursor++;
      if (!f.slots[i] || !same(f.slots[i].deps, deps)) {
        const old = f.slots[i];
        f.slots[i] = { deps, cleanup: old?.cleanup };
        runtime.effects.push(() => { old?.cleanup?.(); f.slots[i].cleanup = fn(); });
      }
    },
  };
  return { React, runtime };
}

const jsx = { jsx: (type, props) => ({ type, props }), jsxs: (type, props) => ({ type, props }), Fragment: "fragment" };

const nodes = (node, out = []) => {
  if (node === null || node === undefined || typeof node === "boolean") return out;
  if (Array.isArray(node)) { node.forEach((x) => nodes(x, out)); return out; }
  if (typeof node === "object") { out.push(node); nodes(node.props?.children, out); }
  return out;
};
const textOf = (node, out = []) => {
  if (node === null || node === undefined || typeof node === "boolean") return out;
  if (typeof node === "string" || typeof node === "number") { out.push(String(node)); return out; }
  if (Array.isArray(node)) { node.forEach((x) => textOf(x, out)); return out; }
  if (typeof node === "object") textOf(node.props?.children, out);
  return out;
};
const rowByText = (tree, str) =>
  nodes(tree).find((x) => x.type === "tr" && textOf(x).join("|").includes(str)) ?? null;
const buttonIn = (node, strText) =>
  nodes(node).find((x) => x.type === "button" && textOf(x).join("").trim() === strText) ?? null;
// tab 按钮内含计数 span，不能整串精确匹配；按稳定 id 定位。
const tabByKey = (tree, strKey) =>
  nodes(tree).find((x) => x.type === "button" && x.props?.id === `quality-tab-${strKey}`) ?? null;

async function renderPage(strFile, strExport, api, jsProps, jsExtraGlobals = {}) {
  const { React, runtime } = createHooks();
  const cache = new Map();
  const req = (name) => {
    if (name === "react") return React;
    if (name === "react/jsx-runtime") return jsx;
    if (name.includes("api/client")) {
      return { describeApiError: (e) => (e instanceof Error ? e.message : String(e)) };
    }
    if (name.includes("api/workflow")) return loadMod("api/workflow.ts");
    if (name.includes("AnnotationEntry")) return loadMod("pages/AnnotationEntry.tsx");
    if (name.includes("ReviewEntry")) return loadMod("pages/ReviewEntry.tsx");
    if (name.includes("transfers/filesystem")) return { supportsDirectoryDownload: () => false, supportsFileDownload: () => false };
    if (name.includes("queueProbe")) return loadMod("pages/queueProbe.ts");
    if (name.includes("qcDiscovery")) return loadMod("annotation/qcDiscovery.ts");
    if (name.includes("annotation/model")) return loadMod("annotation/model.ts");
    return new Proxy({}, { get: (_, key) => String(key) });
  };
  const loadMod = (strFile2) => {
    if (cache.has(strFile2)) return cache.get(strFile2);
    const module = { exports: {} };
    vm.runInNewContext(compile(strFile2), {
      module, exports: module.exports, require: req, Date, console,
      setInterval: () => 1, clearInterval() {},
      ...jsExtraGlobals,
    }, { filename: strFile2 });
    cache.set(strFile2, module.exports);
    return module.exports;
  };
  const Page = loadMod(strFile)[strExport];
  let page = null;
  const render = () => {
    runtime.active.cursor = 0;
    runtime.dirty = false;
    page = Page(jsProps);
    const vQueue = runtime.effects;
    runtime.effects = [];
    vQueue.forEach((fn) => fn());
    return page;
  };
  const update = async (nMax = 120) => {
    for (let i = 0; i < nMax; i += 1) {
      await Promise.resolve();
      if (runtime.dirty) render();
    }
    return page;
  };
  render();
  await update();
  // 暴露 loadMod：回退断言用「渲染树中出现旧入口组件元素（按模块身份）」判定，
  // 因为桩环境不会递归调用嵌套组件，其文本不可见。
  return { render, update, loadMod, get page() { return page; } };
}

const kWindowGlobals = {
  window: { setInterval: () => 1, clearInterval() {} },
  document: { hidden: true },
};

const A = "a".repeat(32);
const B = "b".repeat(32);
const C = "c".repeat(32);

// ---- 开启质量工作流：标注模式的 tab 请求参数 --------------------------------
{
  console.log("质量入口（标注）：MINE/PUBLIC 折叠成 state=RETURNED + mine/unassigned");
  const vCalls = [];
  const api = {
    qualityCapability: async () => ({ enabled: true, command_version: 7 }),
    listQuality: async (jsFilters) => {
      vCalls.push(jsFilters);
      return {
        enabled: true,
        items: [],
        counts: { UNSUBMITTED: 3, MINE: 1, PUBLIC: 2, SUBMITTED: 7 },
        next_cursor: null,
      };
    },
  };
  const r = await renderPage("pages/QualityEntry.tsx", "QualityEntryPage", api,
    { api, mode: "annotation", onOpen: () => {} }, kWindowGlobals);
  await r.update();
  check(vCalls.length >= 1, "capability 开启后读取列表");
  check(vCalls[0].state === "UNSUBMITTED" && vCalls[0].mine === undefined
        && vCalls[0].unassigned === undefined && vCalls[0].limit === 50,
        "默认 tab 请求 state=UNSUBMITTED、无 mine/unassigned、limit=50");
  check(textOf(r.page).join("|").includes("待标注"), "标注模式标题出现");

  // 切到 MINE：state 折叠为 RETURNED 且 mine=true；再切 PUBLIC：unassigned=true。
  tabByKey(r.page, "MINE").props.onClick();
  await r.update();
  const jsMine = vCalls[vCalls.length - 1];
  check(jsMine.state === "RETURNED" && jsMine.mine === true && jsMine.unassigned === undefined,
        "MINE tab 请求 state=RETURNED + mine=true");
  tabByKey(r.page, "PUBLIC").props.onClick();
  await r.update();
  const jsPublic = vCalls[vCalls.length - 1];
  check(jsPublic.state === "RETURNED" && jsPublic.mine === undefined && jsPublic.unassigned === true,
        "PUBLIC tab 请求 state=RETURNED + unassigned=true");

  // tab 计数来自 counts。
  const strText = textOf(r.page).join("|");
  check(strText.includes("3") && strText.includes("7"), "tab 计数如实显示");
}

// ---- 开启质量工作流：行内容与动作路由 ---------------------------------------
{
  console.log("质量入口：行内容、动作按钮与 onOpen 的 mode 归属");
  const vOpened = [];
  const jsFlowReturned = {
    package_id: A, episode_index: 5, state: "RETURNED", annotation_version: 2,
    assignee_id: "u1", actions: ["annotate"],
  };
  const jsFlowReview = {
    package_id: B, episode_index: 1, state: "AWAITING_REVIEW", annotation_version: 3,
    assignee_id: null, actions: ["review"],
  };
  const jsFlowView = {
    package_id: C, episode_index: 2, state: "APPROVED",
    assignee_id: "u2", actions: [],
  };
  const api = {
    qualityCapability: async () => ({ enabled: true, command_version: 7 }),
    listQuality: async () => ({
      enabled: true,
      items: [jsFlowReturned, jsFlowReview, jsFlowView],
      counts: {}, next_cursor: null,
    }),
  };
  const r = await renderPage("pages/QualityEntry.tsx", "QualityEntryPage", api, {
    api, mode: "annotation", onOpen: (...vArgs) => vOpened.push(vArgs),
  }, kWindowGlobals);
  await r.update();
  // JSX 文本片段（"第 " + 5 + " 集"）由 join("") 拍平后再匹配。
  const strText = textOf(r.page).join("");
  check(strText.includes(A.slice(0, 8)) && strText.includes("第 5 集"), "行显示包前缀与集号");
  check(strText.includes("v2") && strText.includes("v—"), "标注版本如实显示（含缺失占位）");
  check(strText.includes("公共待领取"), "无接收人显示公共待领取");
  const rowBack = rowByText(r.page, A.slice(0, 8));
  const rowReview = rowByText(r.page, B.slice(0, 8));
  const rowView = rowByText(r.page, C.slice(0, 8));
  check(rowBack !== null && buttonIn(rowBack, "领取/修改") !== null, "annotate 动作显示领取/修改");
  check(rowReview !== null && buttonIn(rowReview, "审核") !== null, "review 动作显示审核");
  check(rowView !== null && buttonIn(rowView, "查看") !== null, "无动作显示查看");
  buttonIn(rowBack, "领取/修改").props.onClick();
  buttonIn(rowReview, "审核").props.onClick();
  await r.update();
  check(vOpened[0] && vOpened[0][0] === A && vOpened[0][1] === 2 && vOpened[0][2] === 5 && vOpened[0][3] === "annotation",
        "RETURNED 打开标注工作台（带版本与集号）");
  check(vOpened[1] && vOpened[1][0] === B && vOpened[1][3] === "review",
        "AWAITING_REVIEW 打开审核工作台");
}

// ---- 空态与翻页 -------------------------------------------------------------
{
  console.log("质量入口：空态、游标翻页与回到第一页");
  const vCalls = [];
  const api = {
    qualityCapability: async () => ({ enabled: true, command_version: 7 }),
    listQuality: async (jsFilters) => {
      vCalls.push(jsFilters);
      return {
        enabled: true,
        items: jsFilters.cursor === "cur-1"
          ? [{ package_id: B, episode_index: 9, state: "APPROVED", assignee_id: null, actions: [] }]
          : [{ package_id: A, episode_index: 1, state: "APPROVED", assignee_id: null, actions: [] }],
        counts: {},
        next_cursor: jsFilters.cursor === "cur-1" ? null : "cur-1",
      };
    },
  };
  const r = await renderPage("pages/QualityEntry.tsx", "QualityEntryPage", api, {
    api, mode: "review", onOpen: () => {},
  }, kWindowGlobals);
  await r.update();
  check(textOf(r.page).join("|").includes("待人工确认"), "审核模式默认 tab 为待人工确认");
  check(buttonIn(r.page, "下一页").props.disabled === false, "有 next_cursor 时下一页可点");
  check(buttonIn(r.page, "第一页").props.disabled === true, "无游标时第一页禁用");
  buttonIn(r.page, "下一页").props.onClick();
  await r.update();
  check(vCalls[vCalls.length - 1].cursor === "cur-1", "翻页携带游标请求下一页");
  check(textOf(r.page).join("").includes("第 9 集"), "第二页内容渲染");
  check(buttonIn(r.page, "下一页").props.disabled === true, "尾页下一页禁用");
  check(buttonIn(r.page, "第一页").props.disabled === false, "有游标时第一页可点");
  buttonIn(r.page, "第一页").props.onClick();
  await r.update();
  check(vCalls[vCalls.length - 1].cursor === undefined, "回到第一页清空游标");
}

// ---- 空列表空态 -------------------------------------------------------------
{
  console.log("质量入口：当前视图没有任务时的空态");
  const api = {
    qualityCapability: async () => ({ enabled: true, command_version: 7 }),
    listQuality: async () => ({ enabled: true, items: [], counts: {}, next_cursor: null }),
  };
  const r = await renderPage("pages/QualityEntry.tsx", "QualityEntryPage", api, {
    api, mode: "review", onOpen: () => {},
  }, kWindowGlobals);
  await r.update();
  check(textOf(r.page).join("|").includes("暂无任务"), "空列表显示暂无任务");
}

// ---- capability 关闭：回退旧入口 ---------------------------------------------
{
  console.log("质量入口：capability 关闭时回退旧入口");
  const apiAnno = {
    qualityCapability: async () => ({ enabled: false, command_version: 0 }),
    listPackages: async () => ({ items: [], next_cursor: null }),
    getAnnotationStatus: async () => ({ enabled: true, preparation: { state: "READY" } }),
  };
  const rAnno = await renderPage("pages/QualityEntry.tsx", "QualityEntryPage", apiAnno, {
    api: apiAnno, mode: "annotation", onOpen: () => {},
  }, kWindowGlobals);
  await rAnno.update();
  const AnnotationEntryPage = rAnno.loadMod("pages/AnnotationEntry.tsx").AnnotationEntryPage;
  check(nodes(rAnno.page).some((x) => x.type === AnnotationEntryPage),
        "标注模式回退 AnnotationEntry（旧入口组件按身份出现）");

  const apiReview = {
    qualityCapability: async () => ({ enabled: false, command_version: 0 }),
    listPackages: async () => ({ items: [], next_cursor: null }),
    getVersion: async () => ({ manifest: { entries: [] } }),
  };
  const rReview = await renderPage("pages/QualityEntry.tsx", "QualityEntryPage", apiReview, {
    api: apiReview, mode: "review", legacyQueue: { type: "div", props: { children: "legacy-queue-marker" } },
    onOpen: () => {},
  }, kWindowGlobals);
  await rReview.update();
  check(textOf(rReview.page).join("|").includes("legacy-queue-marker"),
        "审核模式回退调用方提供的 legacyQueue");

  const rReviewNoQueue = await renderPage("pages/QualityEntry.tsx", "QualityEntryPage", apiReview, {
    api: apiReview, mode: "review", onOpen: () => {},
  }, kWindowGlobals);
  await rReviewNoQueue.update();
  const ReviewEntryPage = rReviewNoQueue.loadMod("pages/ReviewEntry.tsx").ReviewEntryPage;
  check(nodes(rReviewNoQueue.page).some((x) => x.type === ReviewEntryPage),
        "审核模式未提供 legacyQueue 时回退 ReviewEntry");
}

// ---- 读取失败 ---------------------------------------------------------------
{
  console.log("质量入口：读取失败原样展示错误");
  const api = {
    qualityCapability: async () => { throw new Error("capability 网关 502"); },
  };
  const r = await renderPage("pages/QualityEntry.tsx", "QualityEntryPage", api, {
    api, mode: "annotation", onOpen: () => {},
  }, kWindowGlobals);
  await r.update();
  check(textOf(r.page).join("|").includes("capability 网关 502"), "错误文案出现在 alert 里");
}

if (nFailed > 0) {
  console.error(`质量入口契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("质量入口契约全部通过");
