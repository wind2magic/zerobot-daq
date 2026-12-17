// 审核队列与路由行为回归（B5-6.9-02 D6 队列页口径、B5-6.9-08 非法 hash）。
//
// 设计 §12 要求复杂状态用行为回归。本用例用 tsc 把真实 pages/ReviewQueue.tsx 与 App.tsx
// 的 readHash 逻辑跑起来：
//   - 盲审已从审核流程移除（产品决定）：队列不再有盲审列，质检证据始终可见；
//   - ReviewQueue：缺失口径用**预览索引全集**回退，索引不可用 → 未确定（不用 statuses 子集）；
//   - ReviewQueue：按需请求游标页、重复游标报错、万集数据集只渲染当前窗口；
//   - 刷新不轮换种子：两处调用点都不传种子（源码静态检查）+ 连点刷新集合不变（渲染断言）；
//   - 路由：非法 packageId（非 32 小写 hex）→ invalid 页面，不发请求。
// 运行：node web/test_batch5_review_route.mjs

import { strict as assert } from "node:assert";
import { createRequire } from "node:module";
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import vm from "node:vm";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const require = createRequire(import.meta.url);
const ts = require("typescript");
const compile = (strFile) => {
  const strSource = readFileSync(join(kRoot, "src", strFile), "utf8");
  return ts.transpileModule(strSource, {
    compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2022,
                       jsx: ts.JsxEmit.ReactJSX },
  }).outputText;
};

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
    useRef(initial) { const f = runtime.active; const i = f.cursor++; if (!f.slots[i]) f.slots[i] = { current: initial }; return f.slots[i]; },
    useMemo(fn, deps) { const f = runtime.active; const i = f.cursor++; if (!f.slots[i] || !same(f.slots[i].deps, deps)) f.slots[i] = { value: fn(), deps }; return f.slots[i].value; },
    useCallback(fn, deps) { return React.useMemo(() => fn, deps); },
    // memo/forwardRef：源码里这些包装只影响 React 的协调决策，不改变渲染结果；
    // 桩里做成恒等透传，保持组件可被直接调用。forwardRef 需把 render 函数
    // 作为 type 暴露出来，否则调用方拿到的不是可调用组件。
    memo: (component) => component,
    forwardRef: (render) => { const fn = (props) => render(props, null); fn.displayName = render.displayName; return fn; },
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
const settle = async () => { for (let i = 0; i < 40; i += 1) await Promise.resolve(); };

// ---- ReviewQueue ----------------------------------------------------------
async function renderQueue(api) {
  const { React, runtime } = createHooks();
  const cache = new Map();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  const req = (name) => {
    if (name === "react") return React;
    if (name === "react/jsx-runtime") return jsx;
    if (name.includes("transfers/filesystem")) return { supportsDirectoryDownload: () => false, supportsFileDownload: () => false };
    if (name.includes("api/client")) return { SpApiError };
    if (name.includes("annotation/model")) return loadMod("annotation/model.ts");
    if (name.includes("qcDiscovery")) return loadMod("annotation/qcDiscovery.ts");
    // usePopoverA11y 是真实模块：加载真实实现，否则兜底 Proxy 把 hook 名变成字符串。
    if (name.includes("usePopoverA11y")) return loadMod("components/usePopoverA11y.ts");
    return new Proxy({}, { get: (_, key) => String(key) });
  };
  const loadMod = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const module = { exports: {} };
    vm.runInNewContext(compile(strFile), {
      module, exports: module.exports, require: req, Date, console,
      AbortController, setInterval: () => 1, clearInterval() {},
      crypto: require("node:crypto").webcrypto,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  const Page = loadMod("pages/ReviewQueue.tsx").ReviewQueuePage;
  let page = null;
  const render = () => {
    runtime.active.cursor = 0;
    runtime.dirty = false;
    page = Page({ api, packageId: "a".repeat(32), version: 1,
                  onOpenEpisode() {}, onBack() {} });
    const queue = runtime.effects; runtime.effects = [];
    queue.forEach((fn) => fn());
    return page;
  };
  const update = async (nMax = 60) => {
    for (let i = 0; i < nMax; i += 1) { await Promise.resolve(); if (runtime.dirty) render(); }
    return page;
  };
  render();
  await update();
  return { render, update, get page() { return page; }, api };
}

// 提取渲染树文本。
const textOf = (node, out = []) => {
  if (node === null || node === undefined || typeof node === "boolean") return out;
  if (typeof node === "string" || typeof node === "number") { out.push(String(node)); return out; }
  if (Array.isArray(node)) { node.forEach((x) => textOf(x, out)); return out; }
  if (typeof node === "object") textOf(node.props?.children, out);
  return out;
};
const nodeByType = (node, strType, out = []) => {
  if (node === null || node === undefined || typeof node !== "object") return out;
  if (Array.isArray(node)) { node.forEach((x) => nodeByType(x, strType, out)); return out; }
  if (node.type === strType) out.push(node);
  nodeByType(node.props?.children, strType, out);
  return out;
};

// 一页一条 episode 状态的桩数据。
const mkStatus = (nEpisode, jsExtra = {}) => ({
  episode_index: nEpisode, episode_published_version: 0, has_draft: false, draft_revision: 0,
  draft_saved_at: null, review_seq: 0, lease: {}, ...jsExtra,
});
const kStatuses = { items: [mkStatus(0), mkStatus(1), mkStatus(2)], next_cursor: null };

// 队列页用到的 api 表面（与 ApiClient 同名同参），各用例只覆盖差异项。
const makeQueueApi = (jsOverrides = {}) => ({
  scopeId: "https://storage.test|p|u",
  listAnnotationEpisodes: async () => kStatuses,
  findQcPackage: async () => null,
  readQcEntry: async () => ({ schema_version: 1, episodes: [] }),
  readQcEntryOptional: async () => null,
  ...jsOverrides,
});

// 表格正文行：每行 8 个 td（优先级/判定/Episode/QC 分/发布版本/审核号/领取者/操作）。
const rowCells = (page) => {
  const vRows = [];
  for (const tr of nodeByType(page, "tr")) {
    const vCells = nodeByType(tr, "td").map((td) => textOf(td).join(""));
    if (vCells.length === 8) vRows.push(vCells);
  }
  return vRows;
};
// 集号取单元格前导 #N（单元格内还有窄屏二级行文本，不能整体转数字）。
const episodesOf = (page) => rowCells(page).map((vCells) =>
  Number(/^#(\d+)/.exec(String(vCells[2]))?.[1] ?? "NaN"));

console.log("队列刷新：连点刷新后行内容稳定");
{
  const api = makeQueueApi();
  const r = await renderQueue(api);
  const vFirst = rowCells(r.page).map((vCells) => vCells.join("|"));
  for (let i = 0; i < 2; i += 1) {
    const btn = nodeByType(r.page, "button").find((b) => textOf(b).join("").includes("刷新"));
    assert.ok(btn, "应能定位“刷新”按钮");
    btn.props.onClick();
    await r.update();
  }
  const vAfter = rowCells(r.page).map((vCells) => vCells.join("|"));
  check(JSON.stringify(vFirst) === JSON.stringify(vAfter),
        "连点刷新后队列行完全一致（刷新不换样本）");
}

console.log("队列刷新后游标变化：返回上一页使用新游标");
{
  let bRefreshed = false;
  const vCursors = [];
  const api = makeQueueApi({
    listAnnotationEpisodes: async (_strPackage, strCursor) => {
      vCursors.push(strCursor);
      if (strCursor === undefined) return { items: [mkStatus(0)], next_cursor: bRefreshed ? "p1-new" : "p1-old" };
      if (strCursor === "p1-old") return { items: [mkStatus(200)], next_cursor: "p2-old" };
      if (strCursor === "p1-new") return { items: [mkStatus(201)], next_cursor: "p2-new" };
      if (strCursor === "p2-new") return { items: [mkStatus(401)], next_cursor: null };
      throw new Error(`不应使用游标 ${strCursor}`);
    },
  });
  const r = await renderQueue(api);
  const click = async (strLabel) => {
    const button = nodeByType(r.page, "button").find((node) => textOf(node).join("") === strLabel);
    assert.ok(button && !button.props.disabled, `应可点击 ${strLabel}`);
    button.props.onClick();
    await r.update();
  };
  await click("下一页");
  await click("上一页");
  bRefreshed = true;
  await click("刷新");
  await click("下一页");
  await click("下一页");
  await click("上一页");
  check(vCursors.at(-1) === "p1-new", "上一页使用刷新后的游标");
  check(JSON.stringify(episodesOf(r.page)) === "[201]", "返回后显示新页内容而非旧页");
}

console.log("队列行只含状态存在的 episode");
{
  const api = makeQueueApi({
    listAnnotationEpisodes: async () => ({ items: [mkStatus(1), mkStatus(2), mkStatus(5)],
                                            next_cursor: null }),
  });
  const r = await renderQueue(api);
  check(JSON.stringify(episodesOf(r.page)) === "[1,2,5]",
        `队列行只含状态存在的 episode（实际 ${JSON.stringify(episodesOf(r.page))}）`);
}

const pageButton = (page, label) => nodeByType(page, "button")
  .find((node) => node.props.children === label);
console.log("审核队列分页：按需请求、前后翻页");
{
  const pages = { first: { items: [mkStatus(0), mkStatus(1)], next_cursor: "c2" },
                  c2: { items: [mkStatus(2)], next_cursor: "c3" },
                  c3: { items: [mkStatus(3), mkStatus(4)], next_cursor: null } };
  const cursors = [];
  const r = await renderQueue(makeQueueApi({
    listAnnotationEpisodes: async (_id, cursor) => { cursors.push(cursor); return pages[cursor ?? "first"]; },
  }));
  check(JSON.stringify(cursors) === "[null]", "首屏只请求一页");
  check(JSON.stringify(episodesOf(r.page)) === "[0,1]", "首屏展示当前页");
  pageButton(r.page, "下一页").props.onClick(); await r.update();
  check(JSON.stringify(episodesOf(r.page)) === "[2]", "下一页使用服务端游标");
  pageButton(r.page, "下一页").props.onClick(); await r.update();
  check(JSON.stringify(episodesOf(r.page)) === "[3,4]", "末页不截断");
  check(pageButton(r.page, "下一页").props.disabled, "末页禁用下一页");
  pageButton(r.page, "上一页").props.onClick(); await r.update();
  check(JSON.stringify(episodesOf(r.page)) === "[2]", "上一页重新读取对应游标");
  check(JSON.stringify(cursors) === '[null,"c2","c3","c2"]', "不预取全部状态");
}
console.log("审核队列分页：重复游标不进入循环");
{
  let calls = 0;
  const r = await renderQueue(makeQueueApi({ listAnnotationEpisodes: async () => {
    calls += 1; return { items: [mkStatus(calls)], next_cursor: "same" };
  } }));
  pageButton(r.page, "下一页").props.onClick(); await r.update();
  check(textOf(r.page).join("|").includes("游标重复"), "服务端重复游标有可见错误");
  check(calls === 2 && episodesOf(r.page).length === 0, "重复页不展示旧队列、不继续拉取");
}
console.log("审核队列：10000 集数据集，当前页 DOM 保持有界");
{
  let calls = 0;
  const r = await renderQueue(makeQueueApi({ listAnnotationEpisodes: async () => {
    calls += 1; return { items: Array.from({ length: 200 }, (_, n) => mkStatus(n)), next_cursor: "200" };
  }, getAnnotationPreviewEpisodeIndexes: async () => Array.from({ length: 10000 }, (_, n) => n) }));
  check(calls === 1, "万集数据首屏仍只拉一页状态");
  check(episodesOf(r.page).length <= 24, "表格仅渲染窗口内的行");
  const viewport = nodeByType(r.page, "div").find((node) => node.props.className === "review-viewport");
  viewport.props.onScroll({ currentTarget: { scrollTop: 52 * 180 } }); await r.update();
  check(episodesOf(r.page).includes(180), "滚动后展示对应 episode");
  check(episodesOf(r.page).length <= 24, "滚动后 DOM 仍有界");
}

// ---- App readHash ---------------------------------------------------------
// readHash 只依赖 annotation/model 的 isContractId/isEpisodeIndex 与 React 无关；用 Proxy
// 打桩 App.tsx 的其它导入（组件名退化为字符串，不参与本次调用），直接驱动真实 readHash。
async function loadReadHash() {
  const cache = new Map();
  const loadMod = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const module = { exports: {} };
    const req = (name) => {
      // App.tsx 的懒加载路由（P1-10）在模块求值时就调用 lazy()：只要求值期不抛错。
      // 本用例只驱动 readHash、不渲染路由，故 lazy 返回"永不渲染"的组件即可。
      if (name === "react") return { useEffect: () => {}, useMemo: () => null, useRef: () => ({ current: null }), useState: () => [null, () => {}], useSyncExternalStore: () => null, lazy: () => () => null, Suspense: () => null };
      if (name === "react/jsx-runtime") return jsx;
      if (name.includes("transfers/filesystem")) return { supportsDirectoryDownload: () => false, supportsFileDownload: () => false };
      if (name.includes("annotation/model")) return loadMod("annotation/model.ts");
      if (name.includes("qcDiscovery")) return loadMod("annotation/qcDiscovery.ts");
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(compile(strFile), {
      module, exports: module.exports, require: req, Date, console, AbortController,
      crypto: require("node:crypto").webcrypto, TextEncoder, window: { location: { hash: "" } },
      document: { addEventListener() {}, removeEventListener() {} },
      localStorage: { getItem: () => null, setItem() {} },
      setInterval: () => 1, clearInterval() {},
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  return loadMod("App.tsx");
}

console.log("B5-6.9-08 路由：非法 packageId 的 hash 段显示无效地址（不发请求）");
{
  const app = await loadReadHash();
  check(app.readHash(`#/annotation/package/1/0`).page === "invalid",
        "非 hex 段（如 'package'）→ invalid 页面（不发请求）");
  check(app.readHash(`#/package/../etc`).page === "invalid", "`..` 路径段 → invalid");
  check(app.readHash(`#/annotation/${"A".repeat(32)}/1/0`).page === "invalid",
        "大写 hex → invalid（契约要求小写）");
  const ok = app.readHash(`#/annotation/${"a".repeat(32)}/2/3`);
  check(ok.page === "annotation" && ok.packageId === "a".repeat(32) && ok.version === 2 && ok.episode === 3,
        "合法 32hex + 整数版本/集号 → 正常路由");
  check(app.readHash(`#/annotation/${"a".repeat(32)}/0/-1`).page === "invalid",
        "显式非法版本/集号 → invalid，绝不静默回落到 v1/e0");
  check(app.readHash(`#/annotation/${"a".repeat(32)}/1abc/0`).page === "invalid",
        "非整数版本 → invalid");
  check(app.readHash(`#/annotation/${"a".repeat(32)}/Infinity/0`).page === "invalid",
        "Infinity 版本 → invalid");
  check(app.readHash(`#/review/${"b".repeat(32)}/5`).page === "review", "合法 review 路由");
  check(app.readHash(`#/review/${"b".repeat(32)}/5`).episode === undefined,
        "仅 pkg/ver 的 review 路由仍是队列页（无集号）");
  check(app.readHash(`#/review/${"b".repeat(32)}/5/7`).episode === 7,
        "review 路由第三段解析为单集审核工作台");
  check(app.readHash(`#/review/${"b".repeat(32)}/5/x`).page === "invalid",
        "非法集号 → invalid，绝不落到 e0");
  check(app.readHash(`#/conversions/${"c".repeat(32)}/7`).version === 7,
        "转换路由保留用户选中的版本");
  check(app.readHash(`#/conversions/${"c".repeat(32)}/x`).page === "invalid",
        "转换路由非法版本 → invalid");
  check(app.readHash(`#/sampling/nope/1`).page === "invalid", "sampling 非法 ID → invalid");
  // 侧栏三入口的无参数落地路由（P0-5 方案⑤）：只认精确路径，不得吞掉非法包段。
  check(app.readHash("#/annotation").page === "annotation" &&
        app.readHash("#/annotation").packageId === undefined,
        "无参数 #/annotation → 落地路由（无 packageId，不发数据请求）");
  check(app.readHash("#/review").page === "review" &&
        app.readHash("#/review").packageId === undefined,
        "无参数 #/review → 落地路由（无 packageId）");
  check(app.readHash("#/sampling").page === "sampling" &&
        app.readHash("#/sampling").packageId === undefined,
        "无参数 #/sampling → 落地路由（无 packageId）");
  check(app.readHash("#/annotation/").page === "invalid",
        "空包段 #/annotation/ 仍是无效地址（落地路由只认精确路径）");
  check(app.readHash("#/home").page === "home", "普通页面路由不受影响");
  // 应用内操作说明：独立静态页，不需要项目上下文，也不接受多余路径段。
  check(app.readHash("#/manual").page === "manual" &&
        app.readHash("#/manual").packageId === undefined,
        "无参数 #/manual → 操作说明页（不要求项目上下文）");
  check(app.readHash("#/manual/extra").page !== "manual",
        "#/manual/extra 不误判为操作说明（只认精确路径）");
}

console.log("应用内操作说明：侧栏入口与懒加载路由");
{
  const strSidebar = readFileSync(join(kRoot, "src", "components", "Sidebar.tsx"), "utf8");
  check(/\{\s*key:\s*"manual",\s*label:\s*"操作说明"/.test(strSidebar),
        "侧栏导航项含 manual → 操作说明");
  check(/\{\s*label:\s*"帮助",\s*keys:\s*\["manual"\]\s*\}/.test(strSidebar),
        "操作说明归在「帮助」组（入口可达）");
  const strApp = readFileSync(join(kRoot, "src", "App.tsx"), "utf8");
  check(/lazy\(\s*\(\)\s*=>\s*import\("\.\/help\/OperationsManual"\)/.test(strApp),
        "操作说明仍是按路由懒加载（不占入口 chunk）");
  check(/page\.page === "manual"\s*\?\s*\(\s*<OperationsManual\s*\/>/.test(strApp),
        "manual 路由渲染 OperationsManual，不依赖当前项目");
}

console.log("功能解耦：三个工作台各有独立入口页，不再回落数据包列表");
{
  // 抽样曾是无参数落地页里唯一的"请去数据包列表"引导。这里钉住两件事：
  // 1) App 把无参数 sampling 路由接到 SamplingEntryPage（自己的质检包列表）；
  // 2) WorkspaceLanding 引导组件已删除，避免有人把某个功能又改回"去选数据包"。
  const strApp = readFileSync(join(kRoot, "src", "App.tsx"), "utf8");
  check(/SamplingEntryPage/.test(strApp) &&
        /import\("\.\/pages\/SamplingEntry"\)/.test(strApp),
        "App 懒加载并渲染 SamplingEntryPage");
  check(!/WorkspaceLanding/.test(strApp),
        "WorkspaceLanding（请选择数据包引导页）已移除");
  const strSampling = readFileSync(join(kRoot, "src", "pages", "SamplingEntry.tsx"), "utf8");
  check(/listPackages/.test(strSampling) && /lerobot-event-qc/.test(strSampling),
        "抽样入口自己拉取数据包并按质检包口径过滤");
  check(/#\/review/.test(strSampling),
        "抽样入口的空态指向审核列表（功能间平级跳转，不指向数据包页）");
}

if (nFailed > 0) { console.error(`\n批次 5 队列/路由行为回归：${nFailed} 项失败`); process.exit(1); }
console.log("\n批次 5 队列/路由行为回归全部通过");
