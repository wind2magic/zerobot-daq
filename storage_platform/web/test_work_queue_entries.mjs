// 标注 / 审核入口页契约（评审：不绕道数据包详情）。
//
// 用真实组件（tsc 转 CJS + 最小 React 桩）驱动，只断言对外可观察行为：
//   - 标注入口只列转换后的数据集（raw 与质检派生都不进），能力按 annotation status
//     的 enabled + preparation 呈现，未就绪的按钮禁用；
//   - 审核入口只列当前版本含 role=annotation 条目的数据集，按钮带对 pkg/version；
//   - 两个入口的空态文案（"还没有转换后的数据集" / "还没有标注后的数据"）。
// 运行：node web/test_work_queue_entries.mjs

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

async function renderPage(strFile, strExport, api, jsProps, jsExtraGlobals = {}) {
  const { React, runtime } = createHooks();
  const cache = new Map();
  const req = (name) => {
    if (name === "react") return React;
    if (name === "react/jsx-runtime") return jsx;
    if (name.includes("transfers/filesystem")) return { supportsDirectoryDownload: () => false, supportsFileDownload: () => false };
    if (name.includes("api/client")) {
      return { describeApiError: (e) => (e instanceof Error ? e.message : String(e)) };
    }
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
  return { render, update, get page() { return page; } };
}

const A = "a".repeat(32);
const B = "b".repeat(32);
const C = "c".repeat(32);
const D = "d".repeat(32);
const E = "e".repeat(32);

// ---- 标注入口 -------------------------------------------------------------
{
  console.log("标注入口：只列转换数据，能力决定按钮可用性");
  const api = {
    listPackages: async () => ({
      items: [
        { package_id: A, name: "已转换A", version: 2, latest_version: 2, kind: "derived",
          device: "d1", task: "t1", entry_count: 12, tags: {} },
        { package_id: B, name: "准备中B", version: 1, latest_version: 1, kind: "derived",
          device: null, task: null, entry_count: 3, tags: {} },
        { package_id: C, name: "原始C", version: 1, latest_version: 1, kind: "raw", tags: {} },
        { package_id: D, name: "质检D", version: 1, latest_version: 1, kind: "derived",
          tags: { converted_by: "lerobot-event-qc-1.0" } },
      ],
      next_cursor: null,
    }),
    getAnnotationStatus: async (strPkg) =>
      strPkg === A
        ? { enabled: true, preparation: { state: "READY" } }
        : { enabled: true, preparation: { state: "RUNNING", progress: 40 } },
  };
  const vOpened = [];
  const r = await renderPage("pages/AnnotationEntry.tsx", "AnnotationEntryPage", api, {
    api,
    onOpen: (strPkg, nVer) => vOpened.push([strPkg, nVer]),
  });
  const strText = textOf(r.page).join("|");
  check(strText.includes("已转换A") && strText.includes("准备中B"), "转换后的数据集出现在列表");
  check(!strText.includes("原始C"), "原始数据不进标注入口");
  check(!strText.includes("质检D"), "质检派生（converted_by=lerobot-event-qc）不算标注目标");
  check(strText.includes("准备中 40%"), "未就绪的能力如实显示准备进度");
  const rowA = rowByText(r.page, "已转换A");
  const rowB = rowByText(r.page, "准备中B");
  check(rowA !== null && buttonIn(rowA, "标注")?.props?.disabled === false,
        "就绪行的「标注」可点");
  check(rowB !== null && buttonIn(rowB, "标注")?.props?.disabled === true,
        "未就绪行的「标注」禁用");
  buttonIn(rowA, "标注").props.onClick();
  check(vOpened.length === 1 && vOpened[0][0] === A && vOpened[0][1] === 2,
        "点击「标注」打开对应数据包与版本的工作台");
}

// ---- 标注入口空态 ---------------------------------------------------------
{
  console.log("标注入口：没有转换数据时的空态");
  const api = { listPackages: async () => ({ items: [], next_cursor: null }) };
  const r = await renderPage("pages/AnnotationEntry.tsx", "AnnotationEntryPage", api, {
    api, onOpen: () => {},
  });
  check(textOf(r.page).join("|").includes("还没有转换后的数据集"), "空态提示去转换中心");
}

// ---- 审核入口 -------------------------------------------------------------
{
  console.log("审核入口：只列含 role=annotation 的数据集");
  const api = {
    listPackages: async () => ({
      items: [
        { package_id: A, name: "已标注A", version: 3, latest_version: 3, kind: "derived",
          device: "d1", task: "t1", tags: {} },
        { package_id: E, name: "未标注E", version: 1, latest_version: 1, kind: "derived",
          tags: {} },
      ],
      next_cursor: null,
    }),
    getVersion: async (strPkg) => ({
      manifest: {
        entries: strPkg === A
          ? [{ role: "data", path: "data/a.parquet" },
             { role: "annotation", path: "annotation/episodes/000000.jsonl" },
             { role: "annotation", path: "annotation/episodes/000001.jsonl" }]
          : [{ role: "data", path: "data/b.parquet" }],
      },
    }),
  };
  const vOpened = [];
  const r = await renderPage("pages/ReviewEntry.tsx", "ReviewEntryPage", api, {
    api,
    onOpen: (strPkg, nVer) => vOpened.push([strPkg, nVer]),
  });
  const strText = textOf(r.page).join("|");
  check(strText.includes("已标注A"), "含标注条目的数据集出现在审核入口");
  check(!strText.includes("未标注E"), "没有标注条目的数据集不出现");
  check(strText.includes("2"), "标注条目数如实显示");
  const rowA = rowByText(r.page, "已标注A");
  check(rowA !== null && buttonIn(rowA, "审核") !== null, "审核按钮存在");
  buttonIn(rowA, "审核").props.onClick();
  check(vOpened.length === 1 && vOpened[0][0] === A && vOpened[0][1] === 3,
        "点击「审核」打开对应版本的审核队列");
}

// ---- 审核入口空态 ---------------------------------------------------------
{
  console.log("审核入口：没有已标注数据时的空态");
  const api = {
    listPackages: async () => ({
      items: [{ package_id: E, name: "未标注E", version: 1, latest_version: 1, kind: "derived", tags: {} }],
      next_cursor: null,
    }),
    getVersion: async () => ({ manifest: { entries: [{ role: "data", path: "x" }] } }),
  };
  const r = await renderPage("pages/ReviewEntry.tsx", "ReviewEntryPage", api, {
    api, onOpen: () => {},
  });
  check(textOf(r.page).join("|").includes("还没有标注后的数据"), "空态提示去标注列表");
}

// ---- 运行质检 -------------------------------------------------------------
{
  console.log("运行质检：提交 lerobot-event-qc → 轮询 → 完成后通知上层刷新");
  const vTimers = [];
  const vCreated = [];
  const api = {
    scopeId: "scope-test",
    createConversion: async (jsBody) => {
      vCreated.push(jsBody);
      return { task_id: "t1234567890", state: "QUEUED" };
    },
    getConversion: async () => ({ task_id: "t1234567890", state: "SUCCEEDED", progress: 100 }),
  };
  let nFinished = 0;
  const r = await renderPage("components/RunQcAction.tsx", "RunQcAction", api, {
    api, packageId: A, version: 2, onFinished: () => { nFinished += 1; },
  }, {
    window: {
      setInterval: (fn) => { vTimers.push(fn); return vTimers.length; },
      clearInterval: () => {},
    },
  });
  check(vTimers.length === 0, "未提交前不轮询");
  const btnRun = nodes(r.page).find(
    (x) => x.type === "button" && textOf(x).join("").trim() === "运行质检");
  await btnRun.props.onClick();
  await r.update();
  check(vCreated.length === 1 && vCreated[0].converter === "lerobot-event-qc"
        && vCreated[0].source_package_id === A && vCreated[0].source_version === 2,
        "提交的是 lerobot-event-qc 任务（带包与版本）");
  check(vTimers.length === 1, "任务在跑时开始轮询");
  vTimers[0]();
  await r.update();
  check(nFinished === 1, "质检完成后通知上层重读结果");
  check(textOf(r.page).join("|").includes("已完成"), "任务状态如实显示为已完成");

  // 闸门拒绝（422 qc_not_standardized）：原样显示服务端原因，不静默失败
  const apiRejected = {
    scopeId: "scope-test",
    createConversion: async () => {
      const e = new Error("QC 输入未标准化：缺少 hdf5_digest");
      throw e;
    },
  };
  const r2 = await renderPage("components/RunQcAction.tsx", "RunQcAction", apiRejected, {
    api: apiRejected, packageId: A, version: 2,
  }, { window: { setInterval: () => 1, clearInterval: () => {} } });
  const btnRun2 = nodes(r2.page).find(
    (x) => x.type === "button" && textOf(x).join("").trim() === "运行质检");
  await btnRun2.props.onClick();
  await r2.update();
  check(textOf(r2.page).join("|").includes("未标准化"), "闸门拒绝原因原样展示");
}

if (nFailed > 0) {
  console.error(`工作队列入口契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("工作队列入口契约全部通过");
