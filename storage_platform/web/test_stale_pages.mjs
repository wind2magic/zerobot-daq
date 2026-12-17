// 切换会话后旧项目的迟到响应不得覆盖新界面。
//
// 缺陷：Home / Conversions / SystemStatus / ReviewQueue / SamplingReport 的异步加载没有
// 序号或存活守卫。切换项目后 App 重建 api（X-Project-ID 指向新项目），但旧 api 发出的
// 请求仍在途；其迟到响应会把旧项目的数据写进新项目界面（ReviewQueue 还要翻最多 50 页 +
// findQcPackage，窗口很长）。
//
// 做法（同 test_annotation_submit.mjs 风格）：tsc 把真实页面源码转成可跑的 CommonJS，
// 配最小 React hooks 运行时；把 3 个 mock api 的响应做成可控 deferred。先以旧 api 渲染
// （请求 #1 挂着），再以新 api 重新渲染（请求 #2），**先**让新请求返回、**后**让旧请求
// 返回；断言界面只保留新数据。撤销守卫（去掉 nSeq 检查）后旧响应会覆盖 → 用例失败。
// 运行：node web/test_stale_pages.mjs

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
    compilerOptions: {
      module: ts.ModuleKind.CommonJS,
      target: ts.ScriptTarget.ES2022,
      jsx: ts.JsxEmit.ReactJSX,
    },
  }).outputText;
};

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`FAIL ${strWhat}`); }
};

// ---- 最小 React 运行时（同 test_annotation_submit.mjs）----
function createHooks() {
  const runtime = { active: { slots: [], cursor: 0 }, effects: [], dirty: false };
  const same = (a, b) =>
    a && b && a.length === b.length && a.every((v, i) => Object.is(v, b[i]));
  const React = {
    useState(initial) {
      const f = runtime.active;
      const i = f.cursor++;
      if (!f.slots[i]) f.slots[i] = { value: typeof initial === "function" ? initial() : initial };
      return [f.slots[i].value, (next) => {
        f.slots[i].value = typeof next === "function" ? next(f.slots[i].value) : next;
        runtime.dirty = true;
      }];
    },
    useRef(initial) {
      const f = runtime.active;
      const i = f.cursor++;
      if (!f.slots[i]) f.slots[i] = { current: initial };
      return f.slots[i];
    },
    useMemo(fn, deps) {
      const f = runtime.active;
      const i = f.cursor++;
      if (!f.slots[i] || !same(f.slots[i].deps, deps)) f.slots[i] = { value: fn(), deps };
      return f.slots[i].value;
    },
    useCallback(fn, deps) { return React.useMemo(() => fn, deps); },
    // memo/forwardRef：源码里这些包装只影响 React 的协调决策，不改变渲染结果；
    // 桩里做成恒等透传，保持组件可被直接调用。forwardRef 需把 render 函数
    // 作为 type 暴露出来，否则调用方拿到的不是可调用组件。
    memo: (component) => component,
    forwardRef: (render) => { const fn = (props) => render(props, null); fn.displayName = render.displayName; return fn; },
    useEffect(fn, deps) {
      const f = runtime.active;
      const i = f.cursor++;
      if (!f.slots[i] || !same(f.slots[i].deps, deps)) {
        const old = f.slots[i];
        f.slots[i] = { deps, cleanup: old?.cleanup };
        runtime.effects.push(() => { old?.cleanup?.(); f.slots[i].cleanup = fn(); });
      }
    },
  };
  return { React, runtime };
}

const jsx = {
  jsx: (type, props) => ({ type, props }),
  jsxs: (type, props) => ({ type, props }),
  Fragment: "fragment",
};

const settle = async (n = 40) => {
  for (let i = 0; i < n; i += 1) await Promise.resolve();
};

// 可控响应控制器：每次调用 api 方法都挂起，直到调用者按名称 resolve。
// resolve 只解决**已提供名称**的挂起调用，其余保持挂起（用于依次触发链式请求）。
function makeCtl() {
  const calls = [];
  return {
    calls,
    p(strName) { return new Promise((fnResolve) => calls.push({ strName, fnResolve })); },
    resolve(map) {
      for (let i = calls.length - 1; i >= 0; i -= 1) {
        const jsCall = calls[i];
        if (Object.prototype.hasOwnProperty.call(map, jsCall.strName)) {
          jsCall.fnResolve(map[jsCall.strName]);
          calls.splice(i, 1);
        }
      }
    },
    get nCalls() { return calls.length; },
  };
}

function makeLoader(React, session, jsAuthExtra = {}, jsTimerExtra = {}) {
  const cache = new Map();
  class SpApiError extends Error {
    constructor(status, code) { super(code); this.status = status; this.code = code; }
  }
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const output = compile(strFile);
    const module = { exports: {} };
    const req = (name) => {
      if (name === "react") return React;
      if (name === "react/jsx-runtime") return jsx;
      if (name.includes("components/useModalA11y")) return { useModalA11y: () => {} };
      if (name.includes("auth/permissions")) return load("auth/permissions.ts");
      if (name.includes("components/ConfirmDialog")) return { useConfirmAction: () => ({ elConfirm: null, request: async () => true }) };
      if (name.includes("components/useModalA11y")) return { useModalA11y: () => {} };
      if (name.includes("auth/permissions")) return load("auth/permissions.ts");
      if (name.includes("components/ConfirmDialog")) return { useConfirmAction: () => ({ elConfirm: null, request: async () => true }) };
      if (name.includes("api/client")) return { SpApiError, describeApiError: (err) => String(err.message ?? err) };
      if (name.includes("api/workflow")) return load("api/workflow.ts");
      if (name.includes("actionPayload")) { const m = load("quality/actionPayload.ts"); return m; }
      if (name.includes("quality/stagingArchive")) return load("quality/stagingArchive.ts");
      if (name.includes("auth/AuthProvider")) return { useAuth: () => ({ session, ...jsAuthExtra }) };
      if (name.includes("transfers/filesystem")) return { supportsDirectoryDownload: () => false };
      if (name.includes("state/settings")) return jsAuthExtra.settings;
      if (name.includes("/model")) return load("annotation/model.ts");
      if (name.includes("navGuard")) return load("annotation/navGuard.ts");
      if (name.includes("useNavGuardState")) return load("annotation/useNavGuardState.ts");
      // usePopoverA11y 是真实模块：加载真实实现，否则兜底 Proxy 把 hook 名变成字符串。
      if (name.includes("usePopoverA11y")) return load("components/usePopoverA11y.ts");
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(output, {
      AbortController,
      performance: { now: () => Date.now() },
      document: { visibilityState: "visible", addEventListener() {}, removeEventListener() {} },
      module, exports: module.exports, require: req, window: { location: { hash: "" }, setInterval: () => 1, clearInterval() {}, setTimeout, clearTimeout },
      Date, console, TextEncoder, Promise, setInterval: () => 1, clearInterval() {},
      crypto: require("node:crypto").webcrypto,
      ...jsTimerExtra,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  return { load, SpApiError };
}

// 渲染并冲刷 effect，返回树。
function render(treeFn, runtime, args) {
  runtime.active.cursor = 0;
  runtime.dirty = false;
  let tree;
  try {
    tree = treeFn(args);
  } catch (err) {
    runtime.renderError = err;
    throw err;
  }
  const queue = runtime.effects;
  runtime.effects = [];
  queue.forEach((fn) => fn());
  return tree;
}

function collectText(node, out = []) {
  if (node === null || node === undefined || typeof node === "boolean") return out;
  if (typeof node === "string" || typeof node === "number") { out.push(String(node)); return out; }
  if (Array.isArray(node)) { node.forEach((x) => collectText(x, out)); return out; }
  if (typeof node === "object") collectText(node.props?.children, out);
  return out;
}
const pageText = (tree) => collectText(tree).join(" | ");
function nodeByName(node, strName, out = []) {
  if (node === null || node === undefined || typeof node !== "object") return out;
  if (Array.isArray(node)) { node.forEach((x) => nodeByName(x, strName, out)); return out; }
  if (node.type === strName || (typeof node.type === "function" && node.type.name === strName)) {
    out.push(node);
  }
  nodeByName(node.props?.children, strName, out);
  return out;
}

// 触发全部 effect 清理（等价于组件卸载）。
function unmount(runtime) {
  for (const slot of runtime.active.slots) {
    if (slot && typeof slot.cleanup === "function") {
      const fnCleanup = slot.cleanup;
      slot.cleanup = undefined;
      fnCleanup();
    }
  }
}

// ============================================================================
// Home：旧 api 迟到响应不得覆盖新项目
// ============================================================================
async function testHome(session) {
  console.log("§4.3.3 Home：旧项目迟到响应不得覆盖新界面");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, session);
  const { HomePage } = load("pages/Home.tsx");

  const ctlOld = makeCtl();
  const ctlNew = makeCtl();
  const api = (ctl, nCount, strHealth) => ({
    projectSummary: () => ctl.p("summary"),
    healthReady: () => ctl.p("ready"),
    isAdmin: false, hasPermission: () => true,
    _nCount: nCount, _health: strHealth,
  });
  const apiOld = api(ctlOld, 1, "old-status");
  const apiNew = api(ctlNew, 2, "new-status");

  let tree = render(HomePage, runtime, { api: apiOld, onNavigate() {} });
  await settle();
  // 切换会话：App 重建 api，页面以新 api 重新渲染。
  tree = render(HomePage, runtime, { api: apiNew, onNavigate() {} });
  await settle();

  // 先返回新请求（值 2 / ok），后返回旧请求（值 1 / down）。
  ctlNew.resolve({ summary: { packages_total: 2,
                              conversions: { RUNNING: 0, QUEUED: 0, FAILED: 0, SUCCEEDED: 0, CANCELED: 0 } },
                   ready: { status: "ok", database: true, storage: true } });
  await settle();
  tree = render(HomePage, runtime, { api: apiNew, onNavigate() {} });
  ctlOld.resolve({ summary: { packages_total: 1,
                              conversions: { RUNNING: 0, QUEUED: 0, FAILED: 0, SUCCEEDED: 0, CANCELED: 0 } },
                   ready: { status: "down", database: false, storage: false } });
  await settle();
  tree = render(HomePage, runtime, { api: apiNew, onNavigate() {} });

  const stat = nodeByName(tree, "Stat").find((n) => n.props.label === "数据包");
  check(stat !== undefined && stat.props.value === "2",
        `数据包数应为新项目的 2（旧迟到响应 1 不得覆盖），实际 ${stat?.props.value}`);
  const statHealth = nodeByName(tree, "Stat").find((n) => n.props.label === "API 服务");
  check(statHealth !== undefined && statHealth.props.value === "正常" &&
        String(statHealth.props.hint).includes("数据库 正常"),
        `健康卡应为新项目状态（正常），旧项目迟到响应（异常）不得覆盖，实际 ${statHealth?.props.hint}`);
}

// ============================================================================
// SystemStatus
// ============================================================================
async function testStatus(session) {
  console.log("§4.3.3 SystemStatus：旧端点迟到响应不得覆盖新界面");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, session);
  const { SystemStatusPage } = load("pages/SystemStatus.tsx");
  const ctlOld = makeCtl();
  const ctlNew = makeCtl();
  const api = (ctl) => ({ healthLive: () => ctl.p("live"), healthReady: () => ctl.p("ready") });
  const apiOld = api(ctlOld);
  const apiNew = api(ctlNew);

  let tree = render(SystemStatusPage, runtime, { api: apiOld });
  await settle();
  tree = render(SystemStatusPage, runtime, { api: apiNew });
  await settle();
  // healthLive → healthReady 是链式调用，需分两阶段 resolve。
  ctlNew.resolve({ live: { status: "ok" } });
  await settle();
  ctlNew.resolve({ ready: { status: "ok", database: true, storage: true } });
  await settle();
  tree = render(SystemStatusPage, runtime, { api: apiNew });
  ctlOld.resolve({ live: { status: "down" } });
  await settle();
  ctlOld.resolve({ ready: { status: "down", database: false, storage: false } });
  await settle();
  tree = render(SystemStatusPage, runtime, { api: apiNew });

  const strText = pageText(tree);
  check(strText.includes("ok") && !strText.includes("down"),
        `存活/就绪状态为新值 ok，旧端点迟到响应 down 不得覆盖（实际 ${strText}）`);
}

// ============================================================================
// Conversions
// ============================================================================
async function testConversions(session) {
  console.log("§4.3.3 Conversions：旧项目迟到列表不得覆盖新界面");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, session);
  const { ConversionsPage } = load("pages/Conversions.tsx");
  const ctlOld = makeCtl();
  const ctlNew = makeCtl();
  // 转换中心现在会先读取可选输入（数据包/版本）再拉任务列表：桩必须给出这两个方法，
  // 否则 effect 里直接 TypeError，测的就不是"迟到响应"这条契约了。
  const api = (ctl) => ({
    listConversions: () => ctl.p("list"),
    listPackages: () => Promise.resolve({ items: [], next_cursor: null }),
    listVersions: () => Promise.resolve({ items: [], next_cursor: null }),
  });
  const apiOld = api(ctlOld);
  const apiNew = api(ctlNew);

  let tree = render(ConversionsPage, runtime, { api: apiOld });
  await settle();
  tree = render(ConversionsPage, runtime, { api: apiNew });
  await settle();
  ctlNew.resolve({ list: { items: [{ task_id: "new-task-0000000000000000000000000", state: "QUEUED" }], next_cursor: null } });
  await settle();
  tree = render(ConversionsPage, runtime, { api: apiNew });
  ctlOld.resolve({ list: { items: [{ task_id: "old-task-1111111111111111111111111", state: "RUNNING" }], next_cursor: null } });
  await settle();
  tree = render(ConversionsPage, runtime, { api: apiNew });

  const strText = pageText(tree);
  check(strText.includes("new-task") && !strText.includes("old-task"),
        "任务列表为新项目内容，旧项目迟到列表不得覆盖");
}

async function testConversionProgress(session) {
  console.log("Conversions：随机 ID、慢轮询、跨页终态与输出可见性");
  const { React, runtime } = createHooks();
  const vTicks = [];
  const { load, SpApiError } = makeLoader(React, session, {}, {
    setInterval: (fnTick) => { vTicks.push(fnTick); return vTicks.length; },
  });
  const { ConversionsPage } = load("pages/Conversions.tsx");
  const ctl = makeCtl();
  const vListCalls = [];
  const vDetailCalls = [];
  const vCreateCalls = [];
  const jsCreated = { task_id: "f".repeat(32), state: "QUEUED", progress: 0,
    created_at: "2026-10-23T10:00:00Z", source_package_id: "a".repeat(32), source_version: 1,
    converter: "hdf5-to-lerobot-v3", parameters: { profile_id: "test-profile" } };
  const jsHead = { task_id: "0".repeat(32), state: "SUCCEEDED", progress: 100 };
  let jsDetail = { ...jsCreated, state: "RUNNING", progress: 50 };
  let optDetailError = null;
  const api = {
    listPackages: async () => ({ items: [{ package_id: jsCreated.source_package_id, version: 1 }], next_cursor: null }),
    listVersions: async () => ({ items: [{ version: 1, state: "PUBLISHED" }], next_cursor: null }),
    listConversions: (jsParams) => {
      vListCalls.push(jsParams);
      return ctl.p(`list-${vListCalls.length}`);
    },
    createConversion: (jsBody, strKey) => {
      vCreateCalls.push({ jsBody, strKey });
      return ctl.p("create");
    },
    getConversion: async (strId) => {
      vDetailCalls.push(strId);
      if (optDetailError) throw optDetailError;
      return jsDetail;
    },
    cancelConversion: () => ctl.p("cancel"),
  };
  const draw = () => render(ConversionsPage, runtime, { api });
  const button = (strName) => nodeByName(draw(), "button")
    .find((node) => pageText(node) === strName);
  draw();
  await settle();
  draw();
  await settle();
  ctl.resolve({ "list-1": { items: [jsHead], next_cursor: "manual-cursor" } });
  await settle();
  let tree = draw();
  nodeByName(tree, "select")[2].props.onChange({ target: { value: "hdf5-to-lerobot-v3" } });
  button("创建任务").props.onClick();
  await settle();
  button("立即刷新").props.onClick();
  ctl.resolve({ create: jsCreated });
  await settle();
  tree = draw();
  check(pageText(nodeByName(tree, "tbody")).includes("ffffffff"),
    "创建响应立即入表，即使任务不在首页且提交期间点过刷新");
  check(!button("创建任务").props.disabled, "提交完成后创建按钮恢复");
  check(pageText(tree).includes("当前任务：") && pageText(tree).includes("运行中") &&
    !pageText(nodeByName(tree, "tbody")).includes("排队中"),
    "POST 重放排队快照后立即 GET 当前状态，顶部提示与任务列表同步");
  ctl.resolve({ "list-2": { items: [jsHead], next_cursor: "manual-cursor" } });
  await settle();

  vTicks[0]();
  await settle();
  const nSlowCalls = vListCalls.length;
  vTicks[0](); vTicks[0]();
  await settle();
  check(vListCalls.length === nSlowCalls, "慢请求跨越多个 tick 时不重叠也不作废");
  ctl.resolve({ [ `list-${nSlowCalls}` ]: { items: [jsHead], next_cursor: "scan-next" } });
  await settle();
  check(vDetailCalls.includes(jsCreated.task_id), "首页之外的已知活跃任务通过详情接口更新");
  ctl.resolve({ [ `list-${vListCalls.length}` ]: { items: [], next_cursor: "scan-last" } });
  await settle();
  tree = draw();
  check(pageText(nodeByName(tree, "tbody")).includes("转换中"), "50% 对应正在转换，不误显示为上传");

  jsDetail = { ...jsCreated, state: "SUCCEEDED", progress: 100,
    result_package_id: "b".repeat(32), result_version: 2 };
  vTicks[0]();
  await settle();
  ctl.resolve({ [ `list-${vListCalls.length}` ]: { items: [jsHead], next_cursor: "scan-next" } });
  await settle();
  check(vListCalls.at(-1).cursor === "scan-last", "发现扫描保留独立游标，继续后续页");
  const jsExternal = { task_id: "e".repeat(32), state: "FAILED", error: "missing timestamps" };
  ctl.resolve({ [ `list-${vListCalls.length}` ]: { items: [jsExternal], next_cursor: null } });
  await settle();
  tree = draw();
  const vOutput = nodeByName(nodeByName(tree, "tbody"), "a").filter((node) =>
    node.props.href === `#/package/${jsDetail.result_package_id}`);
  check(vOutput.length === 1 && pageText(vOutput).includes("查看转换结果"),
    "跨页任务完成后显示成功状态和结果包入口");
  check(pageText(nodeByName(tree, "details")).includes("missing timestamps"),
    "其它页面创建的失败任务可发现，错误可展开完整读取");

  button("加载更多任务").props.onClick();
  await settle();
  check(vListCalls.at(-1).cursor === "manual-cursor", "后台发现扫描不改变手动翻页游标");
  ctl.resolve({ [ `list-${vListCalls.length}` ]: { items: [jsDetail], next_cursor: null } });
  await settle();
  tree = draw();
  check(nodeByName(tree, "tbody")[0].props.children[1].length === 3, "轮询与手动分页合并去重");

  button("创建任务").props.onClick();
  ctl.resolve({ create: jsCreated });
  await settle();
  tree = draw();
  check(pageText(tree).includes("打开当前任务的转换结果") &&
    !pageText(nodeByName(tree, "tbody")).includes("排队中"),
    "重复提交已成功任务：忽略旧 QUEUED 快照，立即显示真实成功与结果");

  jsDetail = { ...jsCreated, state: "RUNNING", progress: 50 };
  button("创建任务").props.onClick();
  ctl.resolve({ create: { ...jsCreated, state: "RUNNING", progress: 50 } });
  await settle(); draw();
  optDetailError = new SpApiError(404, "not_found");
  vTicks[0]();
  await settle();
  ctl.resolve({ [ `list-${vListCalls.length}` ]: { items: [jsHead], next_cursor: null } });
  await settle();
  tree = draw();
  check(pageText(tree).includes("刷新失败") && !pageText(tree).includes("当前部署未启用转换服务（"),
    "单任务 404 只报告刷新错误，不误判服务未部署或清空任务");
  optDetailError = null;
  jsDetail = { ...jsCreated, state: "FAILED", error: "profile invalid" };
  vTicks[0]();
  await settle();
  ctl.resolve({ [ `list-${vListCalls.length}` ]: { items: [jsHead], next_cursor: null } });
  await settle();
  tree = draw();
  check(!pageText(tree).includes("刷新失败") && pageText(tree).includes("profile invalid"),
    "刷新恢复清除旧网络错误并显示任务真正失败原因");
  button("创建任务").props.onClick();
  ctl.resolve({ create: jsCreated });
  await settle();
  tree = draw();
  check(pageText(tree).includes("转换失败") && pageText(tree).includes("profile invalid") &&
    !pageText(nodeByName(tree, "tbody")).includes("排队中"),
    "重复提交已失败任务：立即显示真实失败原因，不停留在排队提示");
  jsDetail = { ...jsCreated, state: "RUNNING", progress: 50, cancel_requested: true };
  button("创建任务").props.onClick();
  ctl.resolve({ create: jsCreated });
  await settle();
  tree = draw();
  check(pageText(tree).includes("取消中") && button("取消中…").props.disabled,
    "已请求取消的运行任务显示取消中，阻止重复取消");
  jsDetail = { ...jsDetail, state: "CANCELED" };
  vTicks[0]();
  await settle();
  ctl.resolve({ [ `list-${vListCalls.length}` ]: { items: [jsHead], next_cursor: null } });
  await settle();
  tree = draw();
  check(pageText(tree).includes("已取消，无结果") && pageText(tree).includes("任务已取消，不会生成转换结果"),
    "取消完成后顶部与任务列表解释没有转换结果");
  nodeByName(tree, "select")[2].props.onChange({ target: { value: "jsonl-compact" } });
  const elRetry = button("重新转换当前任务");
  elRetry.props.onClick();
  await settle();
  const jsRetryCall = vCreateCalls.at(-1);
  check(jsRetryCall.strKey?.startsWith(`web-conv-retry-${jsCreated.task_id}-`) &&
    jsRetryCall.jsBody.converter === jsCreated.converter &&
    jsRetryCall.jsBody.source_package_id === jsCreated.source_package_id &&
    jsRetryCall.jsBody.source_version === jsCreated.source_version &&
    jsRetryCall.jsBody.parameters.profile_id === jsCreated.parameters.profile_id,
    "显式重新转换使用新幂等键并保留原任务输入、转换器和参数");
  jsDetail = { ...jsCreated, task_id: "d".repeat(32) };
  ctl.resolve({ create: jsDetail });
  await settle(); draw();
  elRetry.props.onClick();
  await settle();
  check(vCreateCalls.at(-1).strKey === jsRetryCall.strKey,
    "重复点击同一旧任务的重新转换复用本轮幂等键，不重复创建");
  ctl.resolve({ create: jsDetail });
  await settle();
  unmount(runtime);
}

// ============================================================================
// ReviewQueue（P1 点名：在途窗口最长）
// ============================================================================
async function testReviewQueue(session) {
  console.log("§4.3.3 ReviewQueue：旧项目迟到响应不得覆盖新界面");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, session);
  const { ReviewQueuePage } = load("pages/ReviewQueue.tsx");
  const ctlOld = makeCtl();
  const ctlNew = makeCtl();
  // 队列页按客户端归属（scopeId）判定"是否换了上下文"：CSRF 轮换重建 ApiClient 时
  // scopeId 不变（不重拉），切项目时 scopeId 变（必须重载）。桩要带上真实客户端形状。
  const api = (ctl, strScope) => ({
    scopeId: strScope,
    listAnnotationEpisodes: () => ctl.p("episodes"),
    findQcPackage: () => ctl.p("qc"),
    getAnnotationPreviewEpisodeIndexes: () => ctl.p("preview"),
  });
  const apiOld = api(ctlOld, "https://storage.test|p-old|u");
  const apiNew = api(ctlNew, "https://storage.test|p-new|u");
  const props = (a) => ({ api: a, packageId: "3".repeat(32), version: 1,
                          onOpenEpisode() {}, onBack() {} });

  let tree = render(ReviewQueuePage, runtime, props(apiOld));
  await settle();
  tree = render(ReviewQueuePage, runtime, props(apiNew));
  await settle();
  // 旧请求在途时新 api 先返回：episode 状态带可识别领取者。
  ctlNew.resolve({ episodes: { items: [{ episode_index: 5, episode_published_version: 0,
                    has_draft: false, draft_revision: 0, draft_saved_at: null,
                    review_seq: 0, lease: { display_name: "NEW-HOLDER" } }], next_cursor: null },
                   qc: null });
  await settle();
  tree = render(ReviewQueuePage, runtime, props(apiNew));
  ctlOld.resolve({ episodes: { items: [{ episode_index: 1, episode_published_version: 0,
                    has_draft: false, draft_revision: 0, draft_saved_at: null,
                    review_seq: 0, lease: { display_name: "OLD-HOLDER" } }], next_cursor: null },
                   qc: null });
  await settle();
  tree = render(ReviewQueuePage, runtime, props(apiNew));

  const strText = pageText(tree);
  check(strText.includes("NEW-HOLDER") && !strText.includes("OLD-HOLDER"),
        "队列为新项目内容，旧项目迟到响应不得覆盖");
  // P0-5 判据 1：审核队列必须有页面主标题 h1（撤销标签/降回 h2 即失败）。
  const vH1 = nodeByName(tree, "h1");
  check(vH1.length === 1, `审核队列恰有 1 个 h1（实际 ${vH1.length}）`);
  check(pageText(vH1[0]).includes("审核队列"),
        `h1 文本点明页面（实际 "${pageText(vH1[0])}"）`);
}

// ============================================================================
// ReviewQueue：CSRF 轮换重建客户端不得清表重拉
// ============================================================================
async function testReviewQueueCsrf(session) {
  console.log("§4.3.3 ReviewQueue：CSRF 轮换重建客户端（归属不变）不得清表重拉");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, session);
  const { ReviewQueuePage } = load("pages/ReviewQueue.tsx");
  let nCalls = 0;
  // 每次渲染都给一个新客户端对象（CSRF 轮换就是这样重建 ApiClient 的），归属不变。
  const mkApi = () => ({
    scopeId: "https://storage.test|p|u",
    listAnnotationEpisodes: async () => {
      nCalls += 1;
      return { items: [{ episode_index: 7, episode_published_version: 0, has_draft: false,
                         draft_revision: 0, draft_saved_at: null, review_seq: 0,
                         lease: { display_name: "HOLDER-7" } }], next_cursor: null };
    },
    getAnnotationPreviewEpisodeIndexes: async () => [7],
    findQcPackage: async () => null,
  });
  const props = (a) => ({ api: a, packageId: "3".repeat(32), version: 1,
                          onOpenEpisode() {}, onBack() {} });
  const apiFresh = mkApi();
  let tree = render(ReviewQueuePage, runtime, props(apiFresh));
  await settle();
  tree = render(ReviewQueuePage, runtime, props(apiFresh));
  check(nCalls === 1, `首次加载只拉一次状态（实际 ${nCalls}）`);
  check(pageText(tree).includes("HOLDER-7"), "首屏已显示队列内容");
  // 新一轮渲染传入身份相同、对象不同的客户端：不得清表重拉。
  const apiRotated = mkApi();
  tree = render(ReviewQueuePage, runtime, props(apiRotated));
  await settle();
  tree = render(ReviewQueuePage, runtime, props(apiRotated));
  check(nCalls === 1, `归属不变 → 不重新加载（状态请求仍为 1 次，实际 ${nCalls}）`);
  check(pageText(tree).includes("HOLDER-7"), "已加载的队列内容保留（不清表）");
}

// ============================================================================
// ReviewQueue：卸载后不得继续拉后续分页
// ============================================================================
async function testReviewQueueUnmount(session) {
  console.log("§4.3.3 ReviewQueue：卸载后不再请求后续分页");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, session);
  const { ReviewQueuePage } = load("pages/ReviewQueue.tsx");
  let nCalls = 0;
  let fnResolvePage2 = null;
  const api = {
    scopeId: "https://storage.test|p|u",
    listAnnotationEpisodes: async (_strPackageId, strCursor) => {
      nCalls += 1;
      if (strCursor === undefined) {
        return { items: [{ episode_index: 0, episode_published_version: 0, has_draft: false,
                           draft_revision: 0, draft_saved_at: null, review_seq: 0, lease: {} }],
                 next_cursor: "c2" };
      }
      return new Promise((fnResolve) => { fnResolvePage2 = fnResolve; });
    },
    getAnnotationPreviewEpisodeIndexes: async () => [0, 1],
    findQcPackage: async () => null,
  };
  let tree = render(ReviewQueuePage, runtime, { api, packageId: "3".repeat(32), version: 1,
                                     onOpenEpisode() {}, onBack() {} });
  await settle();
  // 分页现在是显式「下一页」（每次交互仅一页）：点一次才会发起第二页请求。
  // 仍要覆盖「第二页在途时卸载」的契约，所以先触发它。
  // 状态更新不会自动刷新我们手里的树快照：重新渲染一次再取按钮，否则拿到的是
  // 第一页渲染时 nextCursor 仍为空的那份树。
  tree = render(ReviewQueuePage, runtime, { api, packageId: "3".repeat(32), version: 1,
                                     onOpenEpisode() {}, onBack() {} });
  const btnNext = nodeByName(tree, "button").find((n) => n.props.children === "下一页");
  assert.ok(btnNext !== undefined, "应有下一页按钮");
  btnNext.props.onClick();
  await settle();
  check(nCalls === 2, `点下一页后请求第二页（实际 ${nCalls} 次）`);
  unmount(runtime);
  // 卸载后第二页才返回（并且还带 next_cursor）：不得再请求第三页，也不得写状态。
  fnResolvePage2({ items: [{ episode_index: 1, episode_published_version: 0, has_draft: false,
                             draft_revision: 0, draft_saved_at: null, review_seq: 0, lease: {} }],
                   next_cursor: "c3" });
  await settle();
  check(nCalls === 2, `卸载后不再请求后续分页（实际 ${nCalls} 次）`);
}

// ============================================================================
// SamplingReport
// ============================================================================
async function testSampling(session) {
  console.log("§4.3.3 SamplingReport：旧项目迟到响应不得覆盖新界面");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, session);
  const { SamplingReportPage } = load("pages/SamplingReport.tsx");
  const ctlOld = makeCtl();
  const ctlNew = makeCtl();
  const api = (ctl) => ({
    findQcPackage: () => ctl.p("qc"),
    readQcEntry: () => ctl.p("entry"),
  });
  const apiOld = api(ctlOld);
  const apiNew = api(ctlNew);
  const props = (a) => ({ api: a, packageId: "3".repeat(32), version: 1, onBack() {} });
  const jsQc = (strRule) => ({ qc_rule_version: strRule, robot_profile_version: "p",
                               episodes: [{ episode_index: 0, decision: "PASS", score: 1,
                                            annotation_digest: "e".repeat(64), priority: "P2" }] });

  let tree = render(SamplingReportPage, runtime, props(apiOld));
  await settle();
  tree = render(SamplingReportPage, runtime, props(apiNew));
  await settle();
  ctlNew.resolve({ qc: { qcPackageId: "4".repeat(32), qcVersion: 1 } });
  await settle();
  ctlNew.resolve({ entry: jsQc("R-NEW") });
  await settle();
  tree = render(SamplingReportPage, runtime, props(apiNew));
  ctlOld.resolve({ qc: { qcPackageId: "5".repeat(32), qcVersion: 1 } });
  await settle();
  ctlOld.resolve({ entry: jsQc("R-OLD") });
  await settle();
  tree = render(SamplingReportPage, runtime, props(apiNew));

  const strText = pageText(tree);
  check(strText.includes("R-NEW") && !strText.includes("R-OLD"),
        "报表规则版本为新项目值，旧项目迟到响应不得覆盖");
  // P0-5 判据 1：抽检报表必须有页面主标题 h1（撤销标签/降回 h2 即失败）。
  const vH1 = nodeByName(tree, "h1");
  check(vH1.length === 1, `抽检报表恰有 1 个 h1（实际 ${vH1.length}）`);
  check(pageText(vH1[0]).includes("抽检与质量报表"),
        `h1 文本点明页面（实际 "${pageText(vH1[0])}"）`);
}

const session = { current_project_id: "p", user: { id: "u", username: "anna", display_name: "Anna" } };
await testHome(session);
await testStatus(session);
await testConversions(session);
await testConversionProgress(session);
await testReviewQueue(session);
await testReviewQueueCsrf(session);
await testReviewQueueUnmount(session);
await testSampling(session);
await testLoginEndpoint();
await testLoginA11y();

// ============================================================================
// Login：应用端点必须落盘——只调 onEndpointChange 会在刷新后回到旧端点。
// ============================================================================
async function testLoginEndpoint() {
  console.log("§6.9 Login：应用端点必须调用 saveEndpoint（刷新后仍生效）");
  const { React, runtime } = createHooks();
  const vSaved = [];
  let strOnChange = null;
  const { load } = makeLoader(React, null, {
    login: async () => {},
    settings: { loadEndpoint: () => "", saveEndpoint: (v) => vSaved.push(v) },
  });
  const { LoginPage } = load("pages/Login.tsx");

  let tree = render(LoginPage, runtime, { endpoint: "", onEndpointChange: (v) => { strOnChange = v; } });
  await settle();
  // 展开"服务端点设置…"入口。
  const btnOpen = nodeByName(tree, "button").find((n) => n.props.children === "服务端点设置…");
  assert.ok(btnOpen !== undefined, "应有端点设置入口");
  btnOpen.props.onClick();
  await settle();
  tree = render(LoginPage, runtime, { endpoint: "", onEndpointChange: (v) => { strOnChange = v; } });
  // 填入端点并点"应用端点"。
  const input = nodeByName(tree, "input").find((n) => String(n.props.placeholder ?? "").includes("storage.internal"));
  assert.ok(input !== undefined, "应有端点输入框");
  input.props.onChange({ target: { value: "https://new-endpoint.example" } });
  await settle();
  tree = render(LoginPage, runtime, { endpoint: "", onEndpointChange: (v) => { strOnChange = v; } });
  const btnApply = nodeByName(tree, "button").find((n) => n.props.children === "应用端点");
  assert.ok(btnApply !== undefined, "应有应用端点按钮");
  btnApply.props.onClick();
  await settle();
  check(strOnChange === "https://new-endpoint.example", "onEndpointChange 收到修剪后的端点");
  check(vSaved.length === 1 && vSaved[0] === "https://new-endpoint.example",
        `应用端点必须落盘 saveEndpoint（实际调用 ${vSaved.length} 次）`);
}

// ============================================================================
// Login：登录失败态必须让读屏可感知（P0-5 判据 1：错误 role="alert" + 密码框 aria-invalid）
// ============================================================================
async function testLoginA11y() {
  console.log("P0-5 判据 1：登录失败渲染 role=alert，密码框标出 aria-invalid/aria-describedby");
  const { React, runtime } = createHooks();
  const props = { endpoint: "", onEndpointChange() {} };
  const { load, SpApiError } = makeLoader(React, null, {
    // 统一失败提示：服务端对"账号不存在/密码错误"返回同一错误，页面直接展示。
    login: async () => { throw new SpApiError(401, "invalid_credentials"); },
    settings: { loadEndpoint: () => "", saveEndpoint() {} },
  });
  const { LoginPage } = load("pages/Login.tsx");

  let tree = render(LoginPage, runtime, props);
  await settle();
  const vInputs = nodeByName(tree, "input");
  const elUser = vInputs.find((n) => n.props.type === undefined);
  const elPwd = vInputs.find((n) => n.props.type === "password");
  assert.ok(elUser !== undefined && elPwd !== undefined, "登录页应有用户名与密码输入框");
  elUser.props.onChange({ target: { value: "alice" } });
  elPwd.props.onChange({ target: { value: "wrong-password" } });
  await settle();
  tree = render(LoginPage, runtime, props);
  // 提交失败：错误必须立刻进入 role="alert"（隐含 assertive，读屏立即播报）。
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  tree = render(LoginPage, runtime, props);

  const vAlert = nodeByName(tree, "p").filter((n) => n.props.role === "alert");
  check(vAlert.length === 1, `登录失败恰有 1 个 role=alert 节点（实际 ${vAlert.length}）`);
  check(pageText(vAlert[0]).includes("登录失败"),
        `错误提示文本可读（实际 "${pageText(vAlert[0])}"）`);
  // 密码框要能解释"为什么错了"：aria-invalid 标出不合法，aria-describedby 指向错误节点。
  const elPwdFailed = nodeByName(tree, "input").find((n) => n.props.type === "password");
  check(elPwdFailed.props["aria-invalid"] === true, "失败后密码框 aria-invalid=true");
  check(elPwdFailed.props["aria-describedby"] === "login-error",
        `失败后密码框 aria-describedby 指向错误节点（实际 ${elPwdFailed.props["aria-describedby"]}）`);
  check(vAlert[0].props.id === "login-error", "错误节点的 id 与 aria-describedby 一致");
}


async function testQualityReworkAndLateResponse() {
  console.log("返工回应：草稿保存、修改前对照和旧轮次迟到响应");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, null);
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  let fnResolveAction; let jsAction; let nSaves = 0; let nChanged = 0; let nBeforeVersion = 0;
  const flow = { package_id: "a".repeat(32), episode_index: 0, round: 1, revision: 5, annotation_version: 2, state: "RETURNED", return_issues: [{ issue_id: "issue-1", reason: "修正抓取边界", t_us: 100 }], issues: [], actions: ["annotate", "escalate"] };
  const api = { scopeId: "project-1", hasPermission: () => true,
    qualityHistory: async () => ({ items: [flow], actions: [] }),
    qualityAction: async (...args) => { jsAction = args; return new Promise((resolve) => { fnResolveAction = resolve; }); },
    getAnnotationEpisode: async (_pkg, nVersion) => { nBeforeVersion = nVersion; return { version: nVersion }; },
  };
  const props = (jsFlow) => ({ api, flow: jsFlow, leaseToken: "lease", onChanged: () => { ++nChanged; }, onRelease() {}, onJump() {}, onSaveDraft: async () => { ++nSaves; } });
  let tree = render(WorkflowEpisodePanel, runtime, props(flow)); await settle(); tree = render(WorkflowEpisodePanel, runtime, props(flow));
  const arrText = nodeByName(tree, "textarea");
  arrText[0].props.onChange({ target: { value: "已核对并调整" } }); arrText[1].props.onChange({ target: { value: "修正边界" } });
  tree = render(WorkflowEpisodePanel, runtime, props(flow));
  const elSave = nodeByName(tree, "button").find((el) => pageText(el) === "保存草稿及修改回应");
  elSave.props.onClick(); elSave.props.onClick(); await settle();
  check(nSaves === 1, "同一时刻连续保存只执行一次，并保存标注草稿");
  check(jsAction[3].rework.summary === "修正边界" && jsAction[3].rework.responses[0].response === "已核对并调整", "逐项回应和修改说明发送到后端");
  check(jsAction[3].expected_revision === 5 && jsAction[3].round === 1, "返工写入绑定当前流转版本和轮次");
  const flow2 = { ...flow, round: 2, revision: 8, previous_annotation_version: 2, annotation_version: 3, state: "AWAITING_REVIEW", previous_issues: flow.return_issues, submitted_rework: { summary: "修正边界", responses: [{ issue_id: "issue-1", response: "已核对并调整" }] }, actions: ["review"] };
  render(WorkflowEpisodePanel, runtime, props(flow2)); await settle(); tree = render(WorkflowEpisodePanel, runtime, props(flow2));
  fnResolveAction(flow); await settle();
  check(nChanged === 0, "上一轮保存迟到不覆盖第二轮界面");
  check(pageText(tree).includes("已提交修改，等待复核") && pageText(tree).includes("尚未人工确认解决"), "复检显示已提交回应，但不提前认定问题解决");
  nodeByName(tree, "button").find((el) => pageText(el) === "读取被检标注").props.onClick(); await settle();
  check(nBeforeVersion === 2, "复检对照读取上一轮被退回版本");
}

async function testTrainingFreezeFailureKeepsSelection() {
  console.log("训练冻结：服务端阻断后保留草稿与成员");
  const { React, runtime } = createHooks();
  const { load, SpApiError } = makeLoader(React, null);
  const { TrainingPage } = load("pages/Training.tsx");
  let nCreates = 0; let nFreezes = 0;
  const member = { package_id: "b".repeat(32), episode_index: 0 };
  const api = { scopeId: "training-project", hasPermission: () => true,
    listQuality: async () => ({ enabled: true, items: [{ ...member, state: "APPROVED", round: 1, training: { eligible: true, reasons: [] } }], counts: {}, next_cursor: null }),
    createSnapshot: async (jsInput) => { ++nCreates; return { ...jsInput, snapshot_id: "snap", state: "DRAFT", revision: 1 }; },
    snapshotAction: async () => { ++nFreezes; const err = new SpApiError(409, "training_ineligible"); err.details = { details: { blockers: [{ ...member, reasons: ["已退回修改"] }] } }; throw err; },
  };
  const props = { api, onOpen() {} };
  let tree = render(TrainingPage, runtime, props); await settle(); tree = render(TrainingPage, runtime, props);
  nodeByName(tree, "input").find((el) => el.props.type === "checkbox").props.onChange({ target: { checked: true } });
  tree = render(TrainingPage, runtime, props);
  const elFreeze = nodeByName(tree, "button").find((el) => pageText(el) === "冻结交付清单"); elFreeze.props.onClick(); elFreeze.props.onClick(); await settle();
  tree = render(TrainingPage, runtime, props);
  check(nCreates === 1 && nFreezes === 1, "重复点击只保存一个草稿并冻结一次");
  check(nodeByName(tree, "input").find((el) => el.props.type === "checkbox").props.checked === true, "冻结失败保留用户原来的选择");
  check(pageText(tree).includes("当前草稿") && pageText(tree).includes("已退回修改"), "保留服务器草稿并逐集显示阻断原因");
}

async function testTrainingDraftSelectionIndependentFromFilters() {
  console.log("训练草稿：打开/冻结保留草稿来源条件，不被当前列表筛选改写");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, null);
  const { TrainingPage } = load("pages/Training.tsx");
  const member = { package_id: "d".repeat(32), episode_index: 2 };
  const jsSnapshot = {
    snapshot_id: "snap-open", name: "原始草稿", state: "DRAFT", revision: 7,
    members: [member], selection: { task_id: "saved-task", scene_id: "saved-scene" },
    delivery_status: "ACTIVE", withdrawals: [],
  };
  const vQuality = [];
  const vUpdates = [];
  const vFreezes = [];
  const api = {
    scopeId: "training-project", hasPermission: () => true,
    listQuality: async (jsQuery) => {
      vQuality.push(jsQuery);
      return { enabled: true, counts: {}, next_cursor: null,
        items: [{ ...member, state: "APPROVED", round: 1, training: { eligible: true, reasons: [] } }] };
    },
    listSnapshots: async () => ({ items: [jsSnapshot] }),
    getSnapshot: async () => jsSnapshot,
    createSnapshot: async (jsInput) => ({ ...jsInput, snapshot_id: "new", state: "DRAFT", revision: 1 }),
    snapshotAction: async (_strId, strAction, jsPayload) => {
      if (strAction === "update") vUpdates.push(jsPayload);
      if (strAction === "freeze") vFreezes.push(jsPayload);
      return { ...jsSnapshot, state: strAction === "freeze" ? "FROZEN" : "DRAFT",
        revision: 8, selection: jsSnapshot.selection };
    },
  };
  const props = { api, onOpen() {} };
  let tree = render(TrainingPage, runtime, props); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  const fnInputs = () => nodeByName(tree, "input").filter((el) => el.props.type !== "checkbox");
  // 在“可选数据”页把可见筛选改成与草稿保存条件不同的值。
  fnInputs()[0].props.onChange({ target: { value: "visible-task" } });
  tree = render(TrainingPage, runtime, props); await settle();
  check(fnInputs()[0].props.value === "visible-task", "列表筛选已改为可见值");
  // 切到草稿页并打开已保存的草稿。
  nodeByName(tree, "button").find((el) => pageText(el) === "选数草稿").props.onClick();
  tree = render(TrainingPage, runtime, props); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  const elOpen = nodeByName(tree, "button").find((el) => pageText(el) === "打开");
  check(elOpen !== undefined, "草稿列表出现打开入口");
  elOpen.props.onClick(); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  // 切回可选数据页确认可见筛选没被草稿打开覆盖。
  nodeByName(tree, "button").find((el) => pageText(el) === "可选数据").props.onClick();
  tree = render(TrainingPage, runtime, props); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  check(fnInputs()[0].props.value === "visible-task", "打开草稿不覆盖当前可见列表筛选");
  // 直接冻结：不得因筛选差异把草稿选择条件改写成可见筛选。
  const elFreeze = nodeByName(tree, "button").find((el) => pageText(el) === "冻结交付清单");
  elFreeze.props.onClick(); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  check(vUpdates.length === 0, "打开后未因列表筛选差异触发草稿更新");
  check(vFreezes.length === 1 && vFreezes[0].expected_revision === 7, "以打开的草稿修订号冻结");
  check(vQuality.every((q) => q.task_id === undefined || q.task_id === "visible-task"),
    "列表查询仍使用当前可见筛选");
}

async function testTrainingDirtySaveKeepsDraftSelection() {
  console.log("训练草稿：修改后保存沿用已恢复的来源条件，不写回可见筛选");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, null);
  const { TrainingPage } = load("pages/Training.tsx");
  const member = { package_id: "e".repeat(32), episode_index: 3 };
  const jsSnapshot = {
    snapshot_id: "snap-2", name: "草稿二", state: "DRAFT", revision: 5,
    members: [member], selection: { task_id: "saved" }, delivery_status: "ACTIVE",
  };
  const vUpdates = [];
  const api = {
    scopeId: "training-project", hasPermission: () => true,
    listQuality: async () => ({ enabled: true, counts: {}, next_cursor: null,
      items: [{ ...member, state: "APPROVED", round: 1, training: { eligible: true, reasons: [] } }] }),
    listSnapshots: async () => ({ items: [jsSnapshot] }),
    getSnapshot: async () => jsSnapshot,
    createSnapshot: async (jsInput) => ({ ...jsInput, snapshot_id: "new", state: "DRAFT", revision: 1 }),
    snapshotAction: async (_strId, strAction, jsPayload) => {
      if (strAction === "update") vUpdates.push(jsPayload);
      return { ...jsSnapshot, ...jsPayload, revision: jsSnapshot.revision + 1 };
    },
  };
  const props = { api, onOpen() {} };
  let tree = render(TrainingPage, runtime, props); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  const fnInputs = () => nodeByName(tree, "input").filter((el) => el.props.type !== "checkbox");
  // 可见筛选与草稿保存条件不同。
  fnInputs()[0].props.onChange({ target: { value: "visible-other" } });
  tree = render(TrainingPage, runtime, props); await settle();
  nodeByName(tree, "button").find((el) => pageText(el) === "选数草稿").props.onClick();
  tree = render(TrainingPage, runtime, props); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  nodeByName(tree, "button").find((el) => pageText(el) === "打开").props.onClick(); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  const elName = fnInputs().find((el) => el.props.value === "草稿二");
  check(elName !== undefined, "名称输入已恢复");
  elName.props.onChange({ target: { value: "草稿二改名" } });
  tree = render(TrainingPage, runtime, props); await settle();
  nodeByName(tree, "button").find((el) => pageText(el) === "保存选数草稿").props.onClick();
  await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  tree = render(TrainingPage, runtime, props); await settle();
  check(vUpdates.length === 1, "修改名称后保存发出一次更新");
  check(JSON.stringify(vUpdates[0].selection) === '{"task_id":"saved"}',
    "保存沿用草稿恢复的来源条件，而不是可见筛选");
  check(vUpdates[0].name === "草稿二改名", "名称修改被保存");
}

async function testUserGrantsLoadingAndPagination() {
  console.log("用户授权：读取完成前禁止保存，并支持游标翻页");
  const { React, runtime } = createHooks();
  const ctl = makeCtl(); const vCursors = []; let nWrites = 0;
  const { load } = makeLoader(React, { projects: [{ project_id: "project", name: "项目" }] }, { refreshSession: async () => {} });
  const { UsersPage } = load("pages/Users.tsx");
  const api = { isAdmin: true, hasPermission: () => true,
    qualityCapability: async () => ({ enabled: true, command_version: 7 }),
    listUsers: async (_signal, strCursor) => { vCursors.push(strCursor); return { items: [{ user_id: "editor", username: "编辑员" }], next_cursor: strCursor ? null : "page-two" }; },
    listUserProjects: () => ctl.p("grants"),
    setUserPermissions: async () => { ++nWrites; },
  };
  let tree = render(UsersPage, runtime, { api }); await settle(); tree = render(UsersPage, runtime, { api });
  nodeByName(tree, "button").find((el) => pageText(el) === "项目授权").props.onClick();
  tree = render(UsersPage, runtime, { api });
  check(nodeByName(tree, "button").find((el) => pageText(el) === "保存此项目授权").props.disabled, "授权未读取完成时不能用空勾选覆盖已有权限");
  ctl.resolve({ grants: { items: [{ project_id: "project", permissions: ["data.read", "annotation.edit"] }] } }); await settle();
  tree = render(UsersPage, runtime, { api });
  check(!nodeByName(tree, "button").find((el) => pageText(el) === "保存此项目授权").props.disabled, "授权读取完成后允许保存");
  check(nodeByName(tree, "input").filter((el) => el.props.type === "checkbox" && el.props.checked).length === 2, "显示服务器已有项目权限");
  nodeByName(tree, "button").find((el) => pageText(el) === "下一页用户").props.onClick();
  render(UsersPage, runtime, { api }); await settle();
  check(vCursors.includes("page-two") && nWrites === 0, "下一页使用服务器游标，读取过程不写入权限");
}

// ============================================================================
// 分页补齐：第 201 条只能经第 2 页进入表单，且能作为 accepted_limitation 提交
// ============================================================================
function makeIssue(strId, nIndex, jsExtra = {}) {
  return { issue_id: strId, reason: `问题 ${strId}`, rule_id: "R-TIME",
           t_us: nIndex * 1000, must_handle: true, ...jsExtra };
}

// 分页客户端：返回端变立即给出页响应，只记录请求参数。
function makeIssuesApi(vPages, jsReportExtra = {}) {
  const vCalls = [];
  const api = {
    scopeId: "https://storage.test|p|reviewer",
    hasPermission: () => true,
    qualityHistory: async () => ({ items: [], actions: [] }),
    readQcEntry: async (_strPkg, _nVersion, strPath) => (String(strPath).startsWith("qc/episodes/")
      ? { evidence_index: [{ evidence_id: "EV-201", kind: "frame", path: "qc/e/201.jpg",
                             sha256: "c".repeat(64), size: 12, event_id: "E-201",
                             range_us: [1000, 2000] }], ...jsReportExtra }
      : {}),
    getAnnotationEpisode: async () => ({ events: [] }),
    qualityIssues: async (strPkg, nEpisode, jsOptions) => {
      vCalls.push({ strPkg, nEpisode, ...jsOptions });
      const strPage = jsOptions.cursor ?? "P1";
      if (!(strPage in vPages)) throw new Error(`未准备的页 ${strPage}`);
      return vPages[strPage];
    },
    qualityAction: async () => ({ state: "APPROVED", round: 1, revision: 9, actions: [] }),
  };
  return { api, vCalls };
}

// 200 条内联 + 第 201 条只在第 2 页的对象上进入表单。
function makePagedFlow(vInline, vPagedIds, jsExtra = {}) {
  return {
    project_id: "p", package_id: "a".repeat(32), episode_index: 0, state: "AWAITING_REVIEW",
    round: 1, revision: 5, annotation_version: 1, annotation_digest: "d".repeat(64),
    quality_mode: "annotated_multimodal_v1", quality_report_schema_version: "2", generation: 1,
    qc_ref: { package_id: "qc-pkg", version: 1, report_sha256: "b".repeat(64) },
    machine_decision: "PASS", actions: ["review", "assign"],
    must_handle_issues: vInline, issues_truncated: true,
    must_handle_ids: [...vInline.map((js) => js.issue_id), ...vPagedIds],
    issue_summary: { count: vInline.length + vPagedIds.length,
                     must_handle_count: vInline.length + vPagedIds.length,
                     by_rule: { "R-TIME": vInline.length + vPagedIds.length } },
    training: { eligible: false, reasons: [] },
    ...jsExtra,
  };
}

// 面板会渲染问题逐条表单；提交 ACCEPT 需要逐项结论 + 依据 + 规则处置 + 事件确认。
function fillMatrix(tree, strDecide, vEvents) {
  const vButtons = () => nodeByName(tree, "button");
  const vTexts = () => nodeByName(tree, "textarea");
  // 事件确认（本集已发布事件）：语义/开始/结束/手臂 + 依据。
  (vEvents ?? []).forEach((strId) => {
    nodeByName(tree, "select").forEach((el) => {
      const strLabel = String(el.props["aria-label"] ?? "");
      if (strLabel === `${strId}语义确认`) strDecide.semantic(el.props);
      if (strLabel === `${strId}开始确认`) strDecide.start(el.props);
      if (strLabel === `${strId}结束确认`) strDecide.end(el.props);
      if (strLabel === `${strId}手臂确认`) strDecide.arm(el.props);
    });
    nodeByName(tree, "input")
      .filter((el) => el.props["aria-label"] === `${strId}确认依据`)
      .forEach((el) => strDecide.reason(el.props));
  });
  vTexts().forEach((el) => {
    if (String(el.props["aria-label"] ?? "").includes("确认其为空")) strDecide.emptyBasis(el.props);
  });
  return { vButtons, vTexts };
}

async function testIssuePaginationEntry201() {
  console.log("§7.4 分页补齐：第 201 条经第 2 页进入表单并以 accepted_limitation 提交");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, null);
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");

  const vInline = Array.from({ length: 200 }, (_, n) => makeIssue(`IS-${n}`, n));
  // 内联首 200 与第 1 页完全重叠（服务端合法行为）：不得判为跨页重复。
  const vPage1 = { items: vInline.map((js) => ({ ...js })), next_cursor: "C2", total: 201 };
  const vPage2 = { items: [makeIssue("IS-201", 201, { acceptable_limitation: true })],
                   next_cursor: null, total: 201 };
  const flow = makePagedFlow(vInline, ["IS-201"]);
  const { api, vCalls } = makeIssuesApi({ P1: vPage1, C2: vPage2 });
  let jsSubmitted = null;
  api.qualityAction = async (strPkg, nEpisode, strAction, jsInput) => {
    jsSubmitted = { strAction, jsInput };
    return { ...flow, state: "APPROVED", revision: 9, actions: [] };
  };
  const props = (jsFlow = flow) => ({ api, flow: jsFlow, leaseToken: "lease",
    onChanged() {}, onRelease() {}, onJump() {},
    currentEvents: [{ event_id: "E-201", label_id: "l".repeat(32), start_us: 0, end_us: 1000 }] });

  let tree = render(WorkflowEpisodePanel, runtime, props());
  await settle(); tree = render(WorkflowEpisodePanel, runtime, props());
  check(vCalls.length === 2, `读到末页即停（实际请求 ${vCalls.length} 页）`);
  check(vCalls.every((js) => js.mustHandle === true && js.qcRef
      && js.qcRef.report_sha256 === "b".repeat(64)),
        "每页都带 must_handle=1 与当前 report_sha256");
  check(vCalls[0].cursor === undefined && vCalls[1].cursor === "C2", "按 next_cursor 翻到第 2 页");
  const strText = pageText(tree);
  check(strText.includes("IS-201"), "第 201 条出现在表单（只能经第 2 页进入）");
  check(!strText.includes("待处理问题集合未校验通过"), "合法重叠不被误判为重复");
  check(nodeByName(tree, "select").filter((el) => el.props.value === "accepted_limitation").length === 0,
        "未选择结论时不下发 accepted_limitation 选项值");

  // 逐项处置：200 条已核实 + 第 201 条接受限制。
  // 控件的事件处理器绑定的是本次渲染的 `mapStatuses` 快照：逐条 onChange 后再渲染一次，
  // 否则同一次快照会把前一条覆盖掉（真实浏览器里每次交互都有一次重渲染）。
  const byAria = (strTag, regAria) => nodeByName(tree, strTag)
    .filter((el) => regAria.test(String(el.props["aria-label"] ?? "")));
  for (let n = 0; n < 201; n += 1) {
    const elDecide = byAria("select", /^问题\d+处理结论$/)[n];
    elDecide.props.onChange({ target: { value: "verified" } });
    tree = render(WorkflowEpisodePanel, runtime, props());
    byAria("input", /^问题\d+处理依据$/)[n].props.onChange({ target: { value: "已核对画面" } });
    tree = render(WorkflowEpisodePanel, runtime, props());
  }
  check(byAria("select", /^问题\d+处理结论$/).every((el) => el.props.value === "verified"),
        "201 项逐条结论均已写入");
  // 内联 200 条在表单里稳定排序，分页补齐的第 201 条排在最后，编号即行号。
  const vDecide = nodeByName(tree, "select")
    .filter((el) => /问题\d+处理结论/.test(String(el.props["aria-label"] ?? "")));
  check(vDecide.length === 201, `逐条表单共 201 项（实际 ${vDecide.length}）`);
  const el201 = vDecide.find((el) => String(el.props["aria-label"]) === "问题201处理结论");
  check(el201 !== undefined, "第 201 条有独立的处理结论控件");
  el201.props.onChange({ target: { value: "accepted_limitation" } });
  tree = render(WorkflowEpisodePanel, runtime, props());
  // 接受限制的 6 个字段共用同一草稿快照：逐字段输入后重渲染。
  const fnField = (strTag, strAria, value) => {
    nodeByName(tree, strTag).filter((el) => String(el.props["aria-label"] ?? "") === strAria)
      .forEach((el) => el.props.onChange({ target: { value } }));
    tree = render(WorkflowEpisodePanel, runtime, props());
  };
  fnField("input", "问题201限制起", "0.5");
  fnField("input", "问题201限制止", "2.5");
  fnField("textarea", "问题201已确认事实", "整段动作完整");
  fnField("textarea", "问题201未知事实", "夹爪遮挡末端局部");
  fnField("input", "问题201训练影响", "只影响末端精定位");
  nodeByName(tree, "input")
    // 证据勾选框的可见文字来自外层 label 的子节点，不是 input 自己的 children。
    .filter((el) => el.props.type === "checkbox" && String(el.props["aria-label"] ?? "") === "问题201证据EV-201")
    .forEach((el) => el.props.onChange({ target: { checked: true } }));
  tree = render(WorkflowEpisodePanel, runtime, props());
  check(nodeByName(tree, "input").filter((el) => el.props["aria-label"] === "问题201限制起").length === 1,
        "接受限制表单按问题编号定位");

  // 规则批量处置（by_rule 覆盖全部规则）。
  nodeByName(tree, "select").filter((el) => String(el.props["aria-label"] ?? "") === "规则R-TIME处置结论")
    .forEach((el) => el.props.onChange({ target: { value: "verified" } }));
  tree = render(WorkflowEpisodePanel, runtime, props());
  nodeByName(tree, "input").filter((el) => el.props["aria-label"] === "规则R-TIME处置依据")
    .forEach((el) => el.props.onChange({ target: { value: "整段复核" } }));
  tree = render(WorkflowEpisodePanel, runtime, props());
  // 事件确认同样逐项渲染：四条确认与依据共用一个草稿对象快照。
  const fnPickOne = (strAria, strValue) => {
    nodeByName(tree, "select").filter((el) => String(el.props["aria-label"] ?? "") === strAria)
      .forEach((el) => el.props.onChange({ target: { value: strValue } }));
    tree = render(WorkflowEpisodePanel, runtime, props());
  };
  fnPickOne("E-201语义确认", "confirmed");
  fnPickOne("E-201开始确认", "confirmed");
  fnPickOne("E-201结束确认", "confirmed");
  fnPickOne("E-201手臂确认", "confirmed");
  nodeByName(tree, "input").filter((el) => el.props["aria-label"] === "E-201确认依据")
    .forEach((el) => el.props.onChange({ target: { value: "整段已看" } }));
  tree = render(WorkflowEpisodePanel, runtime, props());

  const elAccept = nodeByName(tree, "button").find((el) => pageText(el) === "确认合格");
  elAccept.props.onClick();
  await settle();
  check(jsSubmitted !== null, "合法分页补齐后允许提交 ACCEPT");
  const vRes = jsSubmitted?.jsInput.issue_resolutions ?? [];
  check(vRes.length === 201, `issue_resolutions 逐条覆盖 201 项（实际 ${vRes.length}）`);
  const jsLimit = vRes.find((js) => js.issue_id === "IS-201");
  check(jsLimit?.status === "accepted_limitation", "第 201 条以 accepted_limitation 提交");
  check(JSON.stringify(jsLimit?.window_us) === "[500000,2500000]",
        `接受限制区间按微秒提交（实际 ${JSON.stringify(jsLimit?.window_us)}）`);
  check(JSON.stringify(jsLimit?.confirmed_facts) === '["整段动作完整"]',
        "已确认事实随请求提交");
  check(JSON.stringify(jsLimit?.unknown_facts) === '["夹爪遮挡末端局部"]', "未知事实随请求提交");
  check(Array.isArray(jsLimit?.evidence) && jsLimit.evidence[0]?.path === "qc/e/201.jpg"
        && jsLimit.evidence[0]?.sha256 === "c".repeat(64),
        "接受限制证据取报告 evidence_index 的路径与摘要");
  check(jsLimit?.training_impact === "只影响末端精定位", "训练影响随请求提交");
}

async function testIssuePaginationFailClosed() {
  console.log("§7.4 分页失败：拦 ACCEPT 但不阻退回，且不注入不完整集合");

  const vInline = [makeIssue("IS-0", 0), makeIssue("IS-1", 1)];
  // 每种失败形态一轮：分页必须 fail-closed，但只拦 ACCEPT。
  const jsCases = [
    ["重复游标", { P1: { items: vInline.map((js) => ({ ...js })), next_cursor: "C2", total: 5 },
                   C2: { items: [makeIssue("IS-2", 2)], next_cursor: "C2", total: 5 } }],
    ["页内重复编号", { P1: { items: [{ ...vInline[0] }], next_cursor: "C2", total: 5 },
                       C2: { items: [makeIssue("IS-2", 2), makeIssue("IS-2", 2)], next_cursor: null } },
     true],
    ["缺问题编号", { P1: { items: [{ ...vInline[0] }], next_cursor: "C2", total: 5 },
                     C2: { items: [{ reason: "无编号" }], next_cursor: null } }],
    ["零新增（无进展）", { P1: { items: vInline.map((js) => ({ ...js })), next_cursor: "C2", total: 5 },
                          C2: { items: vInline.map((js) => ({ ...js })), next_cursor: "C3" } }],
    ["期望集合不齐", { P1: { items: vInline.map((js) => ({ ...js })), next_cursor: "C2", total: 5 },
                       C2: { items: [makeIssue("IS-2", 2)], next_cursor: null, total: 5 } }],
  ];
  for (const [strCase, jsPages, bPartialOk] of jsCases) {
    const { React, runtime } = createHooks();
    const { load } = makeLoader(React, null);
    const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
    const flow = makePagedFlow(vInline, ["IS-2", "IS-3", "IS-4"]);
    const { api } = makeIssuesApi(jsPages);
    let jsSubmitted = null;
    api.qualityAction = async (strPkg, nEpisode, strAction, jsInput) => {
      jsSubmitted = { strAction, jsInput };
      return { ...flow, state: "RETURNED", revision: 9, actions: [] };
    };
    const props = { api, flow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {},
                    currentEvents: [{ event_id: "E-1", label_id: "l".repeat(32), start_us: 0, end_us: 10 }] };
    let tree = render(WorkflowEpisodePanel, runtime, props);
    await settle(); tree = render(WorkflowEpisodePanel, runtime, props);
    let strText = pageText(tree);
    // 集合不齐时清空补齐结果：审核不能把"读到一半"当成已看全，未取到的编号更不能进表单。
    check(strText.includes("待处理问题集合未校验通过"), `${strCase}：界面可见分页失败原因`);
    check(!strText.includes("IS-2") || bPartialOk === true,
          `${strCase}：不注入不完整的补齐集合`);
    check(!strText.includes("IS-3") && !strText.includes("IS-4"),
          `${strCase}：未取到的编号不出现在表单`);
    nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
    await settle();
    check(jsSubmitted === null, `${strCase}：不能确认合格`);
    strText = pageText(tree);
    check(strText.includes("不能确认合格") && /未校验通过|未取全/.test(strText),
          `${strCase}：错误提示指向集合不齐`);
    // 退回修改不受分页失败影响：填原因后必须能提交。
    nodeByName(tree, "textarea").filter((el) => el.props.maxLength === 4096)
      .forEach((el) => el.props.onChange({ target: { value: "画面有遮挡，请重采集" } }));
    tree = render(WorkflowEpisodePanel, runtime, props);
    nodeByName(tree, "input").filter((el) => el.props["aria-label"] === "修改要求1")
      .forEach((el) => el.props.onChange({ target: { value: "补齐遮挡段" } }));
    tree = render(WorkflowEpisodePanel, runtime, props);
    nodeByName(tree, "button").find((el) => pageText(el) === "退回修改").props.onClick();
    await settle();
    check(jsSubmitted?.strAction === "review"
          && jsSubmitted?.jsInput.decision === "RETURN_FOR_EDIT",
          `${strCase}：分页失败仍可退回修改`);
  }
}

async function testIssuePaginationMissingQcRef() {
  console.log("§7.4 缺报告身份：不发分页请求，直接阻断 ACCEPT");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, null);
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const flow = makePagedFlow([makeIssue("IS-0", 0)], ["IS-1", "IS-2"]);
  delete flow.qc_ref;
  const { api, vCalls } = makeIssuesApi({});
  let nActions = 0;
  api.qualityAction = async () => { nActions += 1; return flow; };
  const props = { api, flow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {} };
  let tree = render(WorkflowEpisodePanel, runtime, props);
  await settle(); tree = render(WorkflowEpisodePanel, runtime, props);
  check(vCalls.length === 0, `缺 report_sha256 不发起分页请求（实际 ${vCalls.length} 次）`);
  check(pageText(tree).includes("qc_ref.report_sha256"), "界面说明缺少报告摘要");
  nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
  await settle();
  check(nActions === 0, "缺报告身份时不提交 ACCEPT");
}

async function testIssuePaginationManyPages() {
  console.log("§7.4 分页不截断：多页一路读到末页才结束");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, null);
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const vInline = [makeIssue("IS-0", 0)];
  const vPages = {};
  for (let n = 1; n <= 30; n += 1) {
    vPages[n === 1 ? "P1" : `C${n}`] = {
      items: [makeIssue(`IS-${n}`, n)], next_cursor: n < 30 ? `C${n + 1}` : null, total: 31,
    };
  }
  const vPaged = Array.from({ length: 30 }, (_, i) => `IS-${i + 1}`);
  const flow = makePagedFlow(vInline, vPaged);
  const { api, vCalls } = makeIssuesApi(vPages);
  // 真实请求每页至少一次往返：在响应前让出微任务，避免同步循环耗尽 settle 预算。
  const fnIssues = api.qualityIssues;
  api.qualityIssues = async (...args) => { await Promise.resolve(); await Promise.resolve(); return fnIssues(...args); };
  const props = { api, flow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {} };
  let tree = render(WorkflowEpisodePanel, runtime, props);
  await settle(400); tree = render(WorkflowEpisodePanel, runtime, props);
  check(vCalls.length === 30, `读到末页才停（实际 ${vCalls.length} 页，期望 30）`);
  const strText = pageText(tree);
  check(strText.includes("IS-30") && !strText.includes("待处理问题集合未校验通过"),
        "30 页全部并入表单且不报错");
}

// 确认框异步返回：返回时用发起时的审核身份与当前流转比对，不一致就丢弃结论。
// ConfirmDialog 桩改为可控：render 时重新挂上"待确认"的 resolver。
function createDeferredConfirm() {
  let jsPending = null;
  const useConfirmAction = () => ({
    elConfirm: null,
    request: (jsOptions) => new Promise((fnResolve) => { jsPending = { jsOptions, fnResolve }; }),
  });
  return {
    useConfirmAction,
    async answer(bConfirmed) {
      const jsNow = jsPending;
      jsPending = null;
      jsNow?.fnResolve(bConfirmed);
      await settle();
    },
    get pending() { return jsPending; },
  };
}

// 独立的最小渲染环境：ConfirmDialog 换成可控的 defer，其余模块与页面共用真实实现。
function makeScopePanel() {
  const { React, runtime } = createHooks();
  const cache = new Map();
  const jsxRt = { jsx: (type, props) => ({ type, props }), jsxs: (type, props) => ({ type, props }), Fragment: "fragment" };
  const fnConfirm = createDeferredConfirm();
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const output = compile(strFile);
    const module = { exports: {} };
    // 只解析浏览器可用的相对模块：本次用例不经过 Node 解析器。
    const req = (name) => {
      if (name === "react") return React;
      if (name === "react/jsx-runtime") return jsxRt;
      if (!name.startsWith(".")) throw new Error(`unexpected bare import ${name}`);
      if (name.includes("components/ConfirmDialog")) return { useConfirmAction: fnConfirm.useConfirmAction };
      if (name.includes("api/client")) {
        class SpApiError extends Error {
          constructor(status, code) { super(code); this.status = status; this.code = code; }
        }
        return { SpApiError, describeApiError: (err) => String(err.message ?? err), ApiClient: class {} };
      }
      if (name.includes("api/workflow")) return load("api/workflow.ts");
      if (name.includes("actionPayload")) { const m = load("quality/actionPayload.ts"); return m; }
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(output, {
      AbortController, Date, console, Promise, TextEncoder,
      crypto: require("node:crypto").webcrypto,
      document: { visibilityState: "visible", addEventListener() {}, removeEventListener() {} },
      window: { location: { hash: "" }, setInterval: () => 1, clearInterval() {}, setTimeout, clearTimeout },
      setInterval: () => 1, clearInterval() {},
      // actionPayload 是真实模块：不注入 fetch 时它会取到 vm 里的 Proxy 桩，buildQualityActionPayload 变成字符串。
      fetch: async () => ({ ok: true, status: 200, json: async () => ({}) }),
      // 真实页面运行在浏览器里，这些全局由宿主提供；缺了会让整个组件函数在运行时抛错，
      // 渲染结果退化成"只有部分子节点"的残树，断言就会在错误的地方失败。
      URLSearchParams, URL, Blob, Headers, AbortSignal, setTimeout, clearTimeout,
      module, exports: module.exports, require: req,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  return { runtime, load, fnConfirm };
}

// 同组件实例 rerender：确认框仍是旧 render 的 Promise，但实例已用新流转重渲染。
// 旧闭包里 `strExpectScope` 与 `strReviewScope` 来自同一份渲染，直接比较永远相等；
// 只有与 ref 里的"最近一次渲染身份"比较才能识别换代。
async function testReviewConfirmScopeGuard() {
  console.log("审核确认：同实例 rerender 换代后，旧确认 Promise 不得提交");
  const { runtime, load, fnConfirm } = makeScopePanel();
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const flowA = { project_id: "p", package_id: "a".repeat(32), episode_index: 0, round: 1,
                  revision: 5, generation: 1, state: "AWAITING_REVIEW", machine_decision: "PASS",
                  qc_ref: { package_id: "qc", version: 1, report_sha256: "b".repeat(64),
                            task_id: "task-1", annotation_digest: "1".repeat(64) },
                  quality_mode: "legacy", issues: [], actions: ["review"] };
  // 关键：report_sha256 完全相同，只有 qc_ref 的其它字段变化（任务/标注摘要/配置摘要）。
  // 只看报告摘要的守卫会漏掉这一代。
  const flowB = { ...flowA, revision: 6,
                  qc_ref: { ...flowA.qc_ref, task_id: "task-2",
                            annotation_digest: "2".repeat(64), config_digest: "3".repeat(64) } };
  const vSubmits = [];
  const api = { scopeId: "https://storage.test|p|reviewer", hasPermission: () => true,
                qualityHistory: async () => ({ items: [], actions: [] }),
                qualityIssues: async () => ({ items: [], next_cursor: null }),
                qualityAction: async (strPkg, nEpisode, strAction, jsInput) => {
                  vSubmits.push({ strAction, jsInput });
                  return flowB;
                } };
  const props = (jsFlow) => ({ api, flow: jsFlow, leaseToken: "lease",
                               onChanged() {}, onRelease() {}, onJump() {} });
  const fillEmptyBasis = () => {
    nodeByName(tree, "textarea").find((el) => String(el.props.placeholder ?? "").includes("本集没有抓放"))
      .props.onChange({ target: { value: "已核对为空事件集" } });
    tree = render(WorkflowEpisodePanel, runtime, props(flowA));
  };
  let tree = render(WorkflowEpisodePanel, runtime, props(flowA));
  await settle(); tree = render(WorkflowEpisodePanel, runtime, props(flowA));
  fillEmptyBasis();
  nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
  await settle();
  check(fnConfirm.pending !== null, "确认框已打开（结论待确认）");
  // 确认框未返回时，同一实例用新流转重渲染（ref 同步到新身份）。
  tree = render(WorkflowEpisodePanel, runtime, props(flowB));
  await settle();
  // 再让**旧**确认 Promise 返回 true：旧 fnReview/act 闭包必须被身份比对拦下。
  await fnConfirm.answer(true);
  await settle(200);
  tree = render(WorkflowEpisodePanel, runtime, props(flowB));
  check(vSubmits.length === 0,
        `同摘要换代后旧确认不提交（实际提交 ${vSubmits.length} 次）`);
  check(pageText(tree).includes("本集流转在确认期间已变化"), "界面说明本次结论未提交");
  check(pageText(tree).includes("请重新核对问题后再操作"), "提示重新核对后再操作");

  // 对照：身份未变时同一路径必须能提交，避免守卫把正常提交也拦住。
  const flowC = { ...flowA };
  tree = render(WorkflowEpisodePanel, runtime, props(flowC));
  await settle(); tree = render(WorkflowEpisodePanel, runtime, props(flowC));
  fillEmptyBasis();
  nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
  await settle();
  await fnConfirm.answer(true);
  await settle(200);
  tree = render(WorkflowEpisodePanel, runtime, props(flowC));
  check(vSubmits.length === 1 && vSubmits[0].jsInput.decision === "ACCEPT",
        "同一身份下照常提交 ACCEPT");
  check(vSubmits[0].jsInput.generation === 1
        && vSubmits[0].jsInput.qc_ref.report_sha256 === "b".repeat(64)
        && vSubmits[0].jsInput.qc_ref.task_id === "task-1",
        "提交体携带当前代次与完整 qc_ref");
}

// 分页在途时强身份变化：旧页必须丢弃，不能把旧集合注入新身份。
// 旧页 payload 必须"合法且数量齐备"——否则旧页会因数量不足自己被 finish 判失败，
// 用例就退化成在测 finish 而不是测取消（这正是上一轮断言不敏感的原因）。
async function testIssuePaginationScopeReset() {
  console.log("强身份：换 task_id（同 report_sha256）后旧页不得注入，且草稿整体清空");
  const { runtime, load } = makeScopePanel();
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const vInline = Array.from({ length: 2 }, (_, n) => makeIssue(`IS-${n}`, n));
  const strSha = "b".repeat(64);
  const mkFlow = (strTask, jsExtra = {}) => makePagedFlow(vInline, ["IS-2", "IS-3"], {
    qc_ref: { package_id: "qc-pkg", version: 1, report_sha256: strSha, task_id: strTask },
    ...jsExtra,
  });
  const flowA = mkFlow("task-1");
  const flowB = mkFlow("task-2", { revision: 4 });
  const vPending = [];
  const vCalls = [];
  const api = { scopeId: "https://storage.test|p|reviewer", hasPermission: () => true,
                qualityHistory: async () => ({ items: [], actions: [] }),
                getAnnotationEpisode: async () => ({ events: [] }),
                readQcEntry: async () => ({}),
                // 每页挂起：由用例按身份放行，模拟真实网络往返。
                qualityIssues: (strPkg, nEpisode, jsOptions) => {
                  vCalls.push({ strTask: jsOptions.qcRef?.task_id, strCursor: jsOptions.cursor });
                  return new Promise((fnResolve) => vPending.push({
                    strTask: jsOptions.qcRef?.task_id, fnResolve }));
                },
                qualityAction: async () => flowB };
  const props = (jsFlow) => ({ api, flow: jsFlow, leaseToken: "lease",
                               onChanged() {}, onRelease() {}, onJump() {} });
  let tree = render(WorkflowEpisodePanel, runtime, props(flowA));
  await settle();
  check(vCalls.length === 1 && vCalls[0].strTask === "task-1", "首轮按 task-1 发起分页");
  // 旧身份下用户已填写审核依据（草稿）：换身份后必须清空。
  nodeByName(tree, "textarea").filter((el) => el.props.maxLength === 4096)
    .forEach((el) => el.props.onChange({ target: { value: "旧身份的填写" } }));
  tree = render(WorkflowEpisodePanel, runtime, props(flowA));
  // pageText 只递归 props.children，读不到受控 textarea 的 value；草稿断言必须按 value 断言。
  check(nodeByName(tree, "textarea").filter((el) => el.props.maxLength === 4096)
    .some((el) => el.props.value === "旧身份的填写"), "旧身份草稿已写入（对照）");
  // 在途期间同一实例换到 task-2（report_sha256 不变）：强身份变化必须重置。
  tree = render(WorkflowEpisodePanel, runtime, props(flowB));
  await settle();
  check(vCalls.length === 2 && vCalls[1].strTask === "task-2",
        `身份变化后按新身份重新分页（实际 ${vCalls.map((js) => js.strTask).join(",")}）`);
  check(!pageText(tree).includes("旧身份的填写"), "强身份变化清空草稿");
  const jsOld = vPending.find((js) => js.strTask === "task-1");
  const jsNew = vPending.find((js) => js.strTask === "task-2");
  check(jsOld !== undefined && jsNew !== undefined, "新旧身份各有一个在途请求");
  // 旧页：合法且数量齐备（2 条，摘要 M=4 时单独看也会失败——所以只喂 4 条中它自己那 2 条
  // 会让它自己被判失败；这里喂**齐备的旧集合**，验证点是完全不注入）。
  jsOld.fnResolve({ items: [makeIssue("IS-OLD-2", 2), makeIssue("IS-OLD-3", 3)],
                    next_cursor: null, total: 4 });
  await settle(200);
  tree = render(WorkflowEpisodePanel, runtime, props(flowB));
  check(!pageText(tree).includes("IS-OLD-2") && !pageText(tree).includes("IS-OLD-3"),
        "旧身份的齐备旧页同样不得注入新身份界面");
  // 新页返回后才允许补齐。
  jsNew.fnResolve({ items: [makeIssue("IS-2", 2), makeIssue("IS-3", 3)],
                    next_cursor: null, total: 4 });
  await settle(200);
  tree = render(WorkflowEpisodePanel, runtime, props(flowB));
  check(pageText(tree).includes("IS-3"), "新身份的分页照常补齐");
}

// 切集：同一 WorkflowEpisodePanel 实例只改 episode_index，旧集的在途问题页与已填草稿
// 都必须丢弃；新集的问题 ID 才能进入表单。仅依赖 package/qc_ref 的弱作用域会在此失败。
async function testEpisodeChangeDropsPendingIssuesAndDraft() {
  console.log("切集：旧集在途问题页与草稿不得进入新集");
  const { runtime, load } = makeScopePanel();
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const vAInline = [makeIssue("A-0", 0), makeIssue("A-1", 1)];
  const vBInline = [makeIssue("B-0", 0), makeIssue("B-1", 1)];
  const flowA = makePagedFlow(vAInline, ["A-2", "A-3"], { episode_index: 0 });
  const flowB = makePagedFlow(vBInline, ["B-2", "B-3"], { episode_index: 1 });
  const vCalls = [];
  const vOldPending = [];
  const api = {
    scopeId: "https://storage.test|p|reviewer",
    hasPermission: () => true,
    qualityHistory: async () => ({ items: [], actions: [] }),
    getAnnotationEpisode: async () => ({ events: [] }),
    readQcEntry: async () => ({}),
    qualityIssues: (strPkg, nEpisode, jsOptions) => {
      vCalls.push({ nEpisode, cursor: jsOptions.cursor ?? null });
      if (nEpisode === 0) {
        return new Promise((fnResolve) => vOldPending.push(fnResolve));
      }
      const jsPages = {
        B1: { items: vBInline.map((js) => ({ ...js })), next_cursor: "B2", total: 4 },
        B2: { items: [makeIssue("B-2", 2), makeIssue("B-3", 3)],
              next_cursor: null, total: 4 },
      };
      const strKey = jsOptions.cursor ?? "B1";
      if (!(strKey in jsPages)) throw new Error(`未准备的新集页 ${strKey}`);
      return Promise.resolve(jsPages[strKey]);
    },
    qualityAction: async () => flowB,
  };
  const props = (jsFlow) => ({ api, flow: jsFlow, leaseToken: "lease",
    onChanged() {}, onRelease() {}, onJump() {} });
  let tree = render(WorkflowEpisodePanel, runtime, props(flowA));
  await settle();
  tree = render(WorkflowEpisodePanel, runtime, props(flowA));
  check(vOldPending.length === 1, `旧集首页请求在途（实际 ${vOldPending.length}）`);

  // 旧集草稿：逐项结论/依据 + 空事件集依据。
  nodeByName(tree, "select").filter((el) => el.props["aria-label"] === "问题1处理结论")
    .forEach((el) => el.props.onChange({ target: { value: "verified" } }));
  tree = render(WorkflowEpisodePanel, runtime, props(flowA));
  nodeByName(tree, "input").filter((el) => el.props["aria-label"] === "问题1处理依据")
    .forEach((el) => el.props.onChange({ target: { value: "OLD-DRAFT-A" } }));
  tree = render(WorkflowEpisodePanel, runtime, props(flowA));
  nodeByName(tree, "textarea").filter((el) =>
    String(el.props.placeholder ?? "").includes("本集没有抓放"))
    .forEach((el) => el.props.onChange({ target: { value: "OLD-BASIS-A" } }));
  tree = render(WorkflowEpisodePanel, runtime, props(flowA));
  check(nodeByName(tree, "select").some((el) =>
    el.props["aria-label"] === "问题1处理结论" && el.props.value === "verified"),
  "切集前旧集已保存逐项结论草稿");
  check(nodeByName(tree, "input").some((el) =>
    el.props["aria-label"] === "问题1处理依据" && el.props.value === "OLD-DRAFT-A"),
  "切集前旧集已保存逐项依据草稿");
  check(nodeByName(tree, "textarea").some((el) => el.props.value === "OLD-BASIS-A"),
        "切集前旧集已保存空事件集依据草稿");

  // 同一实例只切 episode_index；新集问题页先读完。
  tree = render(WorkflowEpisodePanel, runtime, props(flowB));
  for (let n = 0; n < 8; n += 1) {
    await settle(60);
    tree = render(WorkflowEpisodePanel, runtime, props(flowB));
  }
  check(vCalls.some((js) => js.nEpisode === 1 && js.cursor === "B2"),
        `新集翻到第二页（调用 ${JSON.stringify(vCalls)}）`);

  // 旧集首页最后才返回：旧 IDs 与旧草稿都不得进入新集。
  vOldPending.forEach((fnResolve) => fnResolve({
    items: vAInline.map((js) => ({ ...js })), next_cursor: "A2", total: 4,
  }));
  await settle(200);
  tree = render(WorkflowEpisodePanel, runtime, props(flowB));
  const strText = pageText(tree);
  check(!/A-[0-3]/.test(strText), `旧集问题 ID 不泄漏：${strText}`);
  check(["B-0", "B-1", "B-2", "B-3"].every((strId) => strText.includes(strId)),
        "新集 4 条问题全部进入表单");
  check(!/未校验通过|重复|无进展/.test(strText), "旧页迟到不制造新集集合错误");
  check(!vCalls.some((js) => js.nEpisode === 0 && js.cursor === "A2"),
        "旧集取消后不再请求其第 2 页");
  check(nodeByName(tree, "select")
    .filter((el) => /问题\d+处理结论/.test(String(el.props["aria-label"] ?? "")))
    .every((el) => el.props.value === ""), "新集逐项结论草稿为空");
  check(nodeByName(tree, "input")
    .filter((el) => /问题\d+处理依据/.test(String(el.props["aria-label"] ?? "")))
    .every((el) => el.props.value === ""), "新集逐项依据草稿为空");
  check(nodeByName(tree, "textarea")
    .filter((el) => String(el.props.placeholder ?? "").includes("本集没有抓放"))
    .every((el) => el.props.value === ""), "新集空事件集依据草稿为空");
  check(!strText.includes("OLD-DRAFT-A") && !strText.includes("OLD-BASIS-A"),
        "旧集草稿文本不泄漏");
}

// 第 2 页挂起时的 ACCEPT fail-closed：初始无任何错误也必须拦住。
async function testAcceptBlockedWhilePageInFlight() {
  console.log("分页在途：填完内联 200 条也不能提交 ACCEPT");
  const { runtime, load, fnConfirm } = makeScopePanel();
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const vInline = Array.from({ length: 200 }, (_, n) => makeIssue(`IS-${n}`, n));
  const flow = makePagedFlow(vInline, ["IS-201"]);
  const vPending = [];
  let nSubmits = 0;
  const api = { scopeId: "https://storage.test|p|reviewer", hasPermission: () => true,
                qualityHistory: async () => ({ items: [], actions: [] }),
                getAnnotationEpisode: async () => ({ events: [] }),
                readQcEntry: async () => ({ evidence_index: [] }),
                qualityIssues: (strPkg, nEpisode, jsOptions) => new Promise((fnResolve) => {
                  vPending.push({ strCursor: jsOptions.cursor, fnResolve });
                }),
                qualityAction: async () => { nSubmits += 1; return flow; } };
  const props = { api, flow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {},
                  currentEvents: [{ event_id: "E-1", label_id: "l".repeat(32), start_us: 0, end_us: 10 }] };
  let tree = render(WorkflowEpisodePanel, runtime, props);
  await settle();
  tree = render(WorkflowEpisodePanel, runtime, props);
  // 首屏只有内联 200 条：逐条填写结论与依据，尽量让其它前置校验都满足。
  const fnFillAll = () => {
    for (let n = 0; n < 200; n += 1) {
      const byAria = (strTag, re) => nodeByName(tree, strTag)
        .filter((el) => re.test(String(el.props["aria-label"] ?? "")));
      byAria("select", /^问题\d+处理结论$/)[n]?.props.onChange({ target: { value: "verified" } });
      tree = render(WorkflowEpisodePanel, runtime, props);
      byAria("input", /^问题\d+处理依据$/)[n]?.props.onChange({ target: { value: "已核对画面" } });
      tree = render(WorkflowEpisodePanel, runtime, props);
    }
  };
  fnFillAll();
  // 第 1 页（与内联重叠、带 next_cursor=C2）先返回；第 2 页保持挂起。
  vPending[0].fnResolve({ items: vInline.map((js) => ({ ...js })), next_cursor: "C2", total: 201 });
  await settle(200);
  tree = render(WorkflowEpisodePanel, runtime, props);
  check(vPending.length === 2, "第 2 页请求已发出且挂起");
  check(!pageText(tree).includes("IS-201"), "第 201 条尚未进入表单");
  const nBefore = nSubmits;
  nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
  await settle(200);
  tree = render(WorkflowEpisodePanel, runtime, props);
  check(nSubmits === nBefore, `第 2 页在途时不发 ACCEPT 请求（实际提交 ${nSubmits - nBefore} 次）`);
  check(fnConfirm.pending === null, "也没有打开确认框（在发请求前就拦住）");
  const strText = pageText(tree);
  check(/仍在读取中|未校验通过|未取全/.test(strText), "界面说明问题集合尚未取全");
  // 第 2 页返回后才允许。
  vPending[1].fnResolve({ items: [makeIssue("IS-201", 201)], next_cursor: null, total: 201 });
  await settle(300);
  tree = render(WorkflowEpisodePanel, runtime, props);
  check(pageText(tree).includes("IS-201"), "第 2 页返回后第 201 条进入表单");
  nodeByName(tree, "select").filter((el) => el.props["aria-label"] === "问题201处理结论")
    .forEach((el) => el.props.onChange({ target: { value: "verified" } }));
  tree = render(WorkflowEpisodePanel, runtime, props);
  nodeByName(tree, "input").filter((el) => el.props["aria-label"] === "问题201处理依据")
    .forEach((el) => el.props.onChange({ target: { value: "已核对" } }));
  tree = render(WorkflowEpisodePanel, runtime, props);
  nodeByName(tree, "select").filter((el) => el.props["aria-label"] === "E-1语义确认")
    .forEach((el) => el.props.onChange({ target: { value: "confirmed" } }));
  tree = render(WorkflowEpisodePanel, runtime, props);
  nodeByName(tree, "select").filter((el) => el.props["aria-label"] === "E-1开始确认")
    .forEach((el) => el.props.onChange({ target: { value: "confirmed" } }));
  tree = render(WorkflowEpisodePanel, runtime, props);
  nodeByName(tree, "select").filter((el) => el.props["aria-label"] === "E-1结束确认")
    .forEach((el) => el.props.onChange({ target: { value: "confirmed" } }));
  tree = render(WorkflowEpisodePanel, runtime, props);
  nodeByName(tree, "select").filter((el) => el.props["aria-label"] === "E-1手臂确认")
    .forEach((el) => el.props.onChange({ target: { value: "confirmed" } }));
  tree = render(WorkflowEpisodePanel, runtime, props);
  nodeByName(tree, "input").filter((el) => el.props["aria-label"] === "E-1确认依据")
    .forEach((el) => el.props.onChange({ target: { value: "整段已看" } }));
  tree = render(WorkflowEpisodePanel, runtime, props);
  nodeByName(tree, "select").filter((el) => el.props["aria-label"] === "规则R-TIME处置结论")
    .forEach((el) => el.props.onChange({ target: { value: "verified" } }));
  tree = render(WorkflowEpisodePanel, runtime, props);
  nodeByName(tree, "input").filter((el) => el.props["aria-label"] === "规则R-TIME处置依据")
    .forEach((el) => el.props.onChange({ target: { value: "整段复核" } }));
  tree = render(WorkflowEpisodePanel, runtime, props);
  nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
  await settle(200);
  check(fnConfirm.pending !== null, "集合齐备后才打开确认框");
  await fnConfirm.answer(true);
  await settle(300);
  check(nSubmits === nBefore + 1, `齐备后提交一次 ACCEPT（实际 ${nSubmits - nBefore}）`);
}

// issues_truncated 缺失但摘要声明 M > 内联：同样必须 fail closed。
async function testMissingTruncatedStillBlocked() {
  console.log("缺 issues_truncated：摘要声明 M 大于内联时仍 fail closed");
  const { runtime, load, fnConfirm } = makeScopePanel();
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const vInline = Array.from({ length: 200 }, (_, n) => makeIssue(`IS-${n}`, n));
  const flow = makePagedFlow(vInline, ["IS-201"]);
  // 服务端没有给 truncated 标记：不能据此认为集合已完整。
  delete flow.issues_truncated;
  const vPending = [];
  let nSubmits = 0;
  const api = { scopeId: "https://storage.test|p|reviewer", hasPermission: () => true,
                qualityHistory: async () => ({ items: [], actions: [] }),
                getAnnotationEpisode: async () => ({ events: [] }),
                readQcEntry: async () => ({ evidence_index: [] }),
                qualityIssues: (strPkg, nEpisode, jsOptions) => new Promise((fnResolve) => {
                  vPending.push({ strCursor: jsOptions.cursor, fnResolve });
                }),
                qualityAction: async () => { nSubmits += 1; return flow; } };
  const props = { api, flow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {} };
  let tree = render(WorkflowEpisodePanel, runtime, props);
  await settle();
  tree = render(WorkflowEpisodePanel, runtime, props);
  check(vPending.length === 1, "缺 truncated 仍然发起分页补齐");
  const nBefore = nSubmits;
  nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
  await settle(200);
  check(nSubmits === nBefore, `缺 truncated 且分页在途时不提交 ACCEPT（实际 ${nSubmits - nBefore}）`);
  check(fnConfirm.pending === null, "缺 truncated 时也没打开确认框");
}

// legacy（旧 schema 1）：每段标注必须经人工确认后才能 ACCEPT。
async function testLegacyAcceptRequiresPerEventReview() {
  console.log("旧质检流转：未绑定标签提示不逐条冒充审核，ACCEPT 仍逐段确认");
  const { runtime, load, fnConfirm } = makeScopePanel();
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const vEvents = Array.from({ length: 6 }, (_, n) => ({
    event_id: `E-${n + 1}`, label_id: `label-${n + 1}`,
    label_name: `事件 ${n + 1}`, kind: "interval",
    start_us: n * 100, end_us: n * 100 + 90,
  }));
  const flow = { project_id: "p", package_id: "a".repeat(32), episode_index: 0, round: 1,
    revision: 3, state: "AWAITING_REVIEW", machine_decision: "PASS",
    quality_mode: "legacy", actions: ["review"],
    submitted_episode: { events: vEvents },
    issues: [{ issue_id: "I-R14", reason: "缺失必需事件", rule_id: "R14" },
      ...vEvents.map((event, n) => ({ issue_id: `I-R20-${n}`, reason: "未绑定 label_id",
        rule_id: "R20", event_id: event.event_id }))] };
  let jsSubmitted = null;
  const api = { scopeId: "https://storage.test|p|reviewer", hasPermission: () => true,
    qualityHistory: async () => ({ items: [], actions: [] }),
    qualityIssues: async () => { throw new Error("legacy 不应请求问题分页"); },
    qualityAction: async (_pkg, _episode, _action, jsInput) => {
      jsSubmitted = jsInput;
      return flow;
    } };
  const props = { api, flow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {} };
  let tree = render(WorkflowEpisodePanel, runtime, props);
  await settle(); tree = render(WorkflowEpisodePanel, runtime, props);
  check(pageText(tree).includes("逐段标注审核"), "逐段审核区是独立的人工审核入口");
  check(pageText(tree).includes("查看自动检查提示") && pageText(tree).includes("仅提示")
    && pageText(tree).includes("需处置"), "自动 findings 明确分为提示和待处置项目");
  check(nodeByName(tree, "select").filter((el) => /^问题\d+处理结论$/.test(String(el.props["aria-label"] ?? ""))).length === 0,
    "当前 R14/R20 自动提示不要求逐条替机器 finding 下结论");
  for (const event of vEvents) {
    const strId = event.event_id;
    const setSelect = (strSuffix, value) => {
      nodeByName(tree, "select").find((el) => el.props["aria-label"] === `${strId}${strSuffix}确认`)
        .props.onChange({ target: { value } });
      tree = render(WorkflowEpisodePanel, runtime, props);
    };
    setSelect("语义", "confirmed");
    setSelect("开始", "confirmed");
    setSelect("结束", "confirmed");
    setSelect("手臂", "not_applicable");
    nodeByName(tree, "input").find((el) => el.props["aria-label"] === `${strId}确认依据`)
      .props.onChange({ target: { value: `${strId} 已逐段核对，语义与起止符合视频` } });
    tree = render(WorkflowEpisodePanel, runtime, props);
  }
  nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
  await settle(200);
  check(fnConfirm.pending !== null, "六段人工核对完成后打开质量结论确认框");
  await fnConfirm.answer(true);
  await settle(200);
  check(jsSubmitted?.decision === "ACCEPT" && jsSubmitted.event_confirmations?.length === 6,
    "legacy ACCEPT 随决定提交全部六段人工确认");
  check(jsSubmitted?.event_confirmations?.[0]?.semantic_status === "confirmed"
    && jsSubmitted?.event_confirmations?.[0]?.reason === "E-1 已逐段核对，语义与起止符合视频",
    "审核记录请求包含人工语义结论与依据");
  check(Array.isArray(jsSubmitted?.issue_resolutions) && jsSubmitted.issue_resolutions.length === 0,
    "自动 R14/R20 提示不会被提交为逐项人工结论");
}

// 新结构下源集合含缺 ID / 重复 ID：即使条数恰好等于期望数，也必须 fail closed。
async function testStrictSourceSetRejected() {
  console.log("新结构：源集合缺 ID 或重复 ID 时不能确认合格（不许被去重洗白）");
  const vCases = [
    ["缺 issue_id", [{ issue_id: "IS-0", reason: "a" }, { reason: "无编号" }]],
    ["重复 issue_id", [{ issue_id: "IS-0", reason: "a" }, { issue_id: "IS-0", reason: "b" }]],
    ["空串 issue_id", [{ issue_id: "IS-0", reason: "a" }, { issue_id: "", reason: "b" }]],
  ];
  for (const [strCase, vInline] of vCases) {
    const { runtime, load, fnConfirm } = makeScopePanel();
    const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
    // 关键：期望数与去重后的条数一致（1），旧实现会"恰好通过"。
    const flow = { project_id: "p", package_id: "a".repeat(32), episode_index: 0, round: 1,
                   revision: 3, state: "AWAITING_REVIEW", machine_decision: "PASS",
                   quality_mode: "legacy", actions: ["review"],
                   must_handle_issues: vInline, must_handle_ids: ["IS-0"],
                   issues_truncated: false,
                   issue_summary: { count: vInline.length, must_handle_count: vInline.length } };
    let nSubmits = 0;
    const api = { scopeId: "https://storage.test|p|reviewer", hasPermission: () => true,
                  qualityHistory: async () => ({ items: [], actions: [] }),
                  qualityIssues: async () => ({ items: [], next_cursor: null }),
                  qualityAction: async () => { nSubmits += 1; return flow; } };
    const props = { api, flow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {} };
    let tree = render(WorkflowEpisodePanel, runtime, props);
    await settle();
    tree = render(WorkflowEpisodePanel, runtime, props);
    // 尽量把逐项表单填满（去重后只剩 1 条）。
    nodeByName(tree, "select").filter((el) => /问题\d+处理结论/.test(String(el.props["aria-label"] ?? "")))
      .forEach((el) => el.props.onChange({ target: { value: "verified" } }));
    tree = render(WorkflowEpisodePanel, runtime, props);
    nodeByName(tree, "input").filter((el) => /问题\d+处理依据/.test(String(el.props["aria-label"] ?? "")))
      .forEach((el) => el.props.onChange({ target: { value: "已核对" } }));
    tree = render(WorkflowEpisodePanel, runtime, props);
    nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
    await settle(200);
    check(nSubmits === 0, `${strCase}：不提交 ACCEPT（实际 ${nSubmits} 次）`);
    check(fnConfirm.pending === null, `${strCase}：也不打开确认框`);
    check(/非法|重复|未校验通过/.test(pageText(tree)), `${strCase}：界面说明集合异常`);
  }
}

// 畸形声明（JSON null / 非数组 / 与摘要口径不一致）不得被当成 legacy：ACCEPT 必须 fail closed。
// ids-only（没有 issue_summary）：本轮划分必须与非 legacy 一致，上一轮问题不得混进本轮逐项表单。
async function testIdsOnlyKeepsPreviousOutOfRound() {
  console.log("ids-only：上一轮 previous_issues 不混入本轮逐项确认");
  const { runtime, load } = makeScopePanel();
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const jsPrevious = [{ issue_id: "OLD-1", reason: "上一轮边界抖动" }];
  const mkFlow = (jsDecl) => ({
    project_id: "p", package_id: "a".repeat(32), episode_index: 0, round: 2,
    revision: 5, state: "AWAITING_REVIEW", machine_decision: "PASS", quality_mode: "legacy",
    actions: ["review"], issues_truncated: false,
    must_handle_issues: [{ issue_id: "IS-0", reason: "本轮问题", must_handle: true },
                         { issue_id: "IS-batch", reason: "只做规则处置", must_handle: false }],
    previous_issues: jsPrevious,
    previous_review: { reason: "上一轮退回", round: 1 },
    submitted_rework: { summary: "已改", responses: [{ issue_id: "OLD-1", response: "改了" }] },
    ...jsDecl,
  });
  const fnCount = (jsFlow) => {
    const tree = render(WorkflowEpisodePanel, runtime, {
      api: { scopeId: "https://storage.test|p|reviewer", hasPermission: () => true,
             qualityHistory: async () => ({ items: [], actions: [] }),
             qualityIssues: async () => ({ items: [], next_cursor: null }),
             qualityAction: async () => jsFlow },
      flow: jsFlow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {} });
    return tree;
  };
  // ids-only：有 must_handle_ids 但没有 issue_summary → 新结构，本轮只确认 must_handle。
  const tree = fnCount(mkFlow({ must_handle_ids: ["IS-0"] }));
  await settle();
  const tree2 = fnCount(mkFlow({ must_handle_ids: ["IS-0"] }));
  const vDecide = (jsTree) => nodeByName(jsTree, "select")
    .filter((el) => /问题\d+处理结论/.test(String(el.props["aria-label"] ?? "")));
  check(vDecide(tree2).length === 1, `ids-only：逐项表单只有本轮 1 条（实际 ${vDecide(tree2).length}）`);
  const vPrevious = nodeByName(tree2, "div").filter((el) => pageText(el).includes("上一轮边界抖动"));
  check(vPrevious.some((el) => el.props.className === "banner") &&
        !vPrevious.some((el) => el.props.className === "quality-issue"),
        "ids-only：只在返工历史显示上一轮问题");
  check(!pageText(tree2).includes("只做规则处置"), "ids-only：批量处置项不渲染逐项表单");
  // 对照：真正 legacy（两份声明都缺）仍按旧逻辑把 issues 一起列出。
  const jsLegacy = { ...mkFlow({}), must_handle_issues: undefined,
                    issues: [{ issue_id: "IS-0", reason: "本轮问题" }] };
  const treeLegacy = fnCount(jsLegacy);
  await settle();
  const treeLegacy2 = fnCount(jsLegacy);
  check(vDecide(treeLegacy2).length === 2,
        `legacy 对照：本轮 + 上一轮共 2 条逐项表单（实际 ${vDecide(treeLegacy2).length}）`);
  void tree;
}

async function testMalformedMustHandleDeclBlocked() {
  console.log("畸形必须处理声明：null/非数组/口径不一致都不算 legacy，ACCEPT fail closed");
  const vCases = [
    ["must_handle_ids 为 null", { must_handle_ids: null }],
    ["must_handle_ids 为字符串", { must_handle_ids: "IS-0" }],
    ["must_handle_ids 含非字符串元素", { must_handle_ids: ["IS-0", 7],
      issue_summary: { count: 2, must_handle_count: 2 } }],
    ["ids 与 must_handle_count 不一致", { must_handle_ids: ["IS-0", "IS-1"],
      issue_summary: { count: 2, must_handle_count: 3 } }],
    ["只有 issue_summary 而没有数量", { must_handle_ids: ["IS-0"],
      issue_summary: { count: 1 } }],
  ];
  for (const [strCase, jsDecl] of vCases) {
    const { runtime, load, fnConfirm } = makeScopePanel();
    const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
    const flow = { project_id: "p", package_id: "a".repeat(32), episode_index: 0, round: 1,
                   revision: 3, state: "AWAITING_REVIEW", machine_decision: "PASS",
                   quality_mode: "legacy", actions: ["review"],
                   must_handle_issues: [{ issue_id: "IS-0", reason: "a" }],
                   issues_truncated: false, ...jsDecl };
    let nSubmits = 0;
    const api = { scopeId: "https://storage.test|p|reviewer", hasPermission: () => true,
                  qualityHistory: async () => ({ items: [], actions: [] }),
                  qualityIssues: async () => ({ items: [], next_cursor: null }),
                  qualityAction: async () => { nSubmits += 1; return flow; } };
    const props = { api, flow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {} };
    let tree = render(WorkflowEpisodePanel, runtime, props);
    await settle();
    tree = render(WorkflowEpisodePanel, runtime, props);
    nodeByName(tree, "select").filter((el) => /问题\d+处理结论/.test(String(el.props["aria-label"] ?? "")))
      .forEach((el) => el.props.onChange({ target: { value: "verified" } }));
    tree = render(WorkflowEpisodePanel, runtime, props);
    nodeByName(tree, "input").filter((el) => /问题\d+处理依据/.test(String(el.props["aria-label"] ?? "")))
      .forEach((el) => el.props.onChange({ target: { value: "已核对" } }));
    tree = render(WorkflowEpisodePanel, runtime, props);
    nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
    await settle(200);
    check(nSubmits === 0, `${strCase}：不提交 ACCEPT（实际 ${nSubmits} 次）`);
    check(fnConfirm.pending === null, `${strCase}：也不打开确认框`);
    check(/未校验通过|无法核对|没有声明合法的必须处理数量|不符|非数组|为 null|无法核对集合完整性/.test(pageText(tree)),
          `${strCase}：界面说明声明无法核对`);
    // 退回修改不受集合口径限制：问题集合异常的集仍必须能退出审核队列。
    nodeByName(tree, "textarea").filter((el) => el.props.maxLength === 4096)
      .forEach((el) => el.props.onChange({ target: { value: "退回" } }));
    tree = render(WorkflowEpisodePanel, runtime, props);
    const elReturn = nodeByName(tree, "button").find((el) => pageText(el) === "退回修改");
    check(elReturn !== undefined && elReturn.props.disabled === false,
          `${strCase}：退回修改仍可用（不被集合口径误拦）`);
  }
}

// JSON 数组可含 null：内联 must_handle_issues/分页 items 有 null 时不得崩，且 ACCEPT 必须拦住。
async function testNullIssueRowDoesNotCrash() {
  console.log("问题行含 null：面板不崩，ACCEPT 仍 fail closed");
  const { runtime, load, fnConfirm } = makeScopePanel();
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const flow = { project_id: "p", package_id: "a".repeat(32), episode_index: 0, round: 1,
                 revision: 3, state: "AWAITING_REVIEW", machine_decision: "PASS",
                 quality_mode: "legacy", actions: ["review"],
                 must_handle_issues: [{ issue_id: "IS-0", reason: "a", must_handle: true }, null],
                 must_handle_ids: ["IS-0", "IS-1"], issues_truncated: false,
                 issue_summary: { count: 2, must_handle_count: 2 } };
  let nSubmits = 0;
  const api = { scopeId: "https://storage.test|p|reviewer", hasPermission: () => true,
                qualityHistory: async () => ({ items: [], actions: [] }),
                // 分页页里也混入 null：collectMustHandlePage 必须判失败而不是解引用。
                qualityIssues: async () => ({ items: [null, { issue_id: "IS-1", must_handle: true }],
                                              next_cursor: null }),
                qualityAction: async () => { nSubmits += 1; return flow; } };
  const props = { api, flow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {} };
  let tree = render(WorkflowEpisodePanel, runtime, props);
  await settle();
  tree = render(WorkflowEpisodePanel, runtime, props);
  // 能渲染出问题区就说明没有在 effect 里解引用 null 抛错。
  check(pageText(tree).includes("IS-0") || pageText(tree).includes("1"), "面板完成渲染，没有因 null 条目中断");
  check(!pageText(tree).includes("Cannot read properties"), "没有因 null 解引用抛出渲染错误");
  check(/未校验通过|无法核对|分页|集合/.test(pageText(tree)), "界面说明集合未校验通过");
  nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
  await settle(200);
  check(nSubmits === 0, `null 行：不提交 ACCEPT（实际 ${nSubmits} 次）`);
  check(fnConfirm.pending === null, "null 行：也不打开确认框");
}

// 跨页重复混新增：首页与内联合法重叠照常，后续页"旧编号 + 新编号"必须判失败。
async function testMixedCrossPageRepeat() {
  console.log("跨页重复：首页合法重叠保留，后续页重复混新增 fail closed");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, null);
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const vInline = [makeIssue("IS-0", 0), makeIssue("IS-1", 1)];
  const flow = makePagedFlow(vInline, ["IS-2"]);
  const vPages = {
    // 首页与内联完全重叠（合法）。
    P1: { items: vInline.map((js) => ({ ...js })), next_cursor: "C2", total: 3 },
    // 第 2 页把已读的 IS-1 和新增 IS-2 混在一起：游标不稳定，不能静默接受。
    C2: { items: [makeIssue("IS-1", 1), makeIssue("IS-2", 2)], next_cursor: null, total: 3 },
  };
  const { api, vCalls } = makeIssuesApi(vPages);
  let nSubmits = 0;
  api.qualityAction = async () => { nSubmits += 1; return flow; };
  const props = { api, flow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {} };
  let tree = render(WorkflowEpisodePanel, runtime, props);
  await settle();
  tree = render(WorkflowEpisodePanel, runtime, props);
  check(vCalls.length === 2, `首页与内联重叠时照常翻到第 2 页（实际 ${vCalls.length} 页）`);
  const strText = pageText(tree);
  // 失败文案由 actionPayload 给出：强调"分页重复返回此前已给出的编号"。
  check(/重复返回了|游标可能不稳定/.test(strText), "界面说明后续页重复混新增");
  check(!strText.includes("IS-2"), "混排页的新编号不得注入表单（不代之以静默去重）");
  nodeByName(tree, "button").find((el) => pageText(el) === "确认合格").props.onClick();
  await settle(200);
  check(nSubmits === 0, `跨页重复混新增：不提交 ACCEPT（实际 ${nSubmits} 次）`);
  // 退回照常可用：填写处理原因后按钮不因集合口径异常而禁用。
  nodeByName(tree, "textarea").filter((el) => el.props.maxLength === 4096)
    .forEach((el) => el.props.onChange({ target: { value: "退回" } }));
  tree = render(WorkflowEpisodePanel, runtime, props);
  check(nodeByName(tree, "button").find((el) => pageText(el) === "退回修改").props.disabled === false,
        "跨页重复混新增：退回修改仍可用");
}

// 内联投影横跨多页：某编号内联已收、分页首次在第 2 页给出 → 合法补齐，不得判跨页重复。
async function testInlineIdFirstSeenOnLaterPage() {
  console.log("内联横跨多页：分页首次给出的内联编号合法并入，不判重复");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, null);
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const vInline = [makeIssue("IS-0", 0), makeIssue("IS-1", 1)];
  // 摘要 M=4：内联 2 条 + 分页补 2 条（IS-2、IS-3）。
  // 第 2 页**只**含内联首次编号 IS-1，不掺新编号——掺了会让用例因"重复混新增"规则先失败，
  // 从而测不到"整页内联首次编号被判无进展"这个缺陷。第 3 页才给全新编号。
  const flow = makePagedFlow(vInline, ["IS-2", "IS-3"]);
  flow.issue_summary = { count: 4, must_handle_count: 4, by_rule: { "R-TIME": 4 } };
  const vPages = {
    P1: { items: [makeIssue("IS-0", 0)], next_cursor: "C2", total: 4 },
    // 整页只有内联首次编号：合法进展，不能判无进展。
    C2: { items: [makeIssue("IS-1", 1)], next_cursor: "C3", total: 4 },
    // 全新编号补齐并结束分页。
    C3: { items: [makeIssue("IS-2", 2), makeIssue("IS-3", 3)], next_cursor: null, total: 4 },
  };
  const { api, vCalls } = makeIssuesApi(vPages);
  const props = { api, flow, leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {} };
  let tree = render(WorkflowEpisodePanel, runtime, props);
  await settle();
  tree = render(WorkflowEpisodePanel, runtime, props);
  check(vCalls.length === 3, `读到末页（实际 ${vCalls.length} 页）`);
  check(vCalls[1].cursor === "C2" && vCalls[2].cursor === "C3",
        "第 2 页（整页内联首次编号）通过后继续翻到第 3 页");
  const strText = pageText(tree);
  check(!/未校验通过|重复|无进展/.test(strText),
        "整页内联首次编号不被判无进展，也不判跨页重复");
  check(strText.includes("IS-2") && strText.includes("IS-3"), "分页补齐的 2 条进入表单");
  check(nodeByName(tree, "select").filter((el) => /问题\d+处理结论/.test(
    String(el.props["aria-label"] ?? ""))).length === 4, "逐条表单共 4 项（内联 2 + 补齐 2，无重复行）");
}

async function testNotRetryableHidesActions() {
  console.log("不可重试：只隐藏 retry/restore，不新增权限");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React, null);
  const { WorkflowEpisodePanel } = load("quality/WorkflowEpisodePanel.tsx");
  const jsBase = { project_id: "p", package_id: "a".repeat(32), episode_index: 0, round: 1,
                   revision: 3, state: "NEEDS_CONFIRMATION", machine_decision: "NEEDS_REVIEW",
                   quality_mode: "legacy", issues: [],
                   actions: ["review", "assign", "retry", "restore", "escalate"] };
  const mkApi = () => ({ scopeId: "https://storage.test|p|reviewer",
                         hasPermission: () => true,
                         qualityHistory: async () => ({ items: [], actions: [] }),
                         qualityIssues: async () => ({ items: [], next_cursor: null }),
                         qualityAction: async () => jsBase });
  const vLabels = (jsFlow) => {
    const tree = render(WorkflowEpisodePanel, runtime, { api: mkApi(), flow: jsFlow,
      leaseToken: "lease", onChanged() {}, onRelease() {}, onJump() {} });
    return nodeByName(tree, "button").map((el) => pageText(el));
  };
  void settle;
  const vBefore = vLabels(jsBase);
  check(vBefore.includes("重试检查"), "未标记时可见重试检查");
  check(vBefore.includes("解除隔离并重新检查"), "未标记时可见解除隔离");
  for (const jsFlag of [{ quality_issue_set_not_retryable: true },
                        { error_code: "quality_issue_set_not_retryable" }]) {
    const vAfter = vLabels({ ...jsBase, ...jsFlag });
    check(!vAfter.includes("重试检查"), `${Object.keys(jsFlag)[0]}：隐藏重试检查`);
    check(!vAfter.includes("解除隔离并重新检查"), `${Object.keys(jsFlag)[0]}：隐藏解除隔离`);
    check(vAfter.includes("转交返工") && vAfter.includes("申请进一步确认") && vAfter.includes("确认合格"),
          `${Object.keys(jsFlag)[0]}：其它动作与权限不变`);
    check(!vAfter.includes("复核") && !vAfter.includes("重新检查配置"),
          `${Object.keys(jsFlag)[0]}：不新增原本没有的复核/配置入口`);
  }
}

await testIssuePaginationEntry201();
await testIssuePaginationFailClosed();
await testIssuePaginationMissingQcRef();
await testIssuePaginationManyPages();
await testReviewConfirmScopeGuard();
await testIssuePaginationScopeReset();
await testEpisodeChangeDropsPendingIssuesAndDraft();
await testAcceptBlockedWhilePageInFlight();
await testMissingTruncatedStillBlocked();
await testLegacyAcceptRequiresPerEventReview();
await testStrictSourceSetRejected();
await testIdsOnlyKeepsPreviousOutOfRound();
await testMalformedMustHandleDeclBlocked();
await testNullIssueRowDoesNotCrash();
await testMixedCrossPageRepeat();
await testInlineIdFirstSeenOnLaterPage();
await testNotRetryableHidesActions();
await testQualityReworkAndLateResponse();
await testTrainingFreezeFailureKeepsSelection();
await testTrainingDraftSelectionIndependentFromFilters();
await testTrainingDirtySaveKeepsDraftSelection();
await testUserGrantsLoadingAndPagination();
if (nFailed > 0) {
  console.error(`\n切换会话的迟到响应隔离测试：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\n切换会话的迟到响应隔离测试全部通过");
