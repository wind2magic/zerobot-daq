// 真实页面组件的行为回归（B5-6.9-01 续租调度、02 盲审失败三态、
// 03 离开守卫释放原凭据、09 两 409 文案区分）。
//
// 设计 §12 要求复杂状态用**行为回归**，不以源码字符串断言替代。本用例用 tsc 把真实
// pages/Annotation.tsx 转成 vm 可跑的 CommonJS，配最小 React hooks + 可控定时器：
//   场景 A（01）：新服务端返回 lease_remaining_ms，续租按（剩余-RTT）的单调节奏排程，
//                而非本机墙钟；RTT 越大下一次续租越晚。
//   场景 B（01）：旧服务端无字段 → 固定 10s 续租（不按 expires_at 推 TTL）。
//   场景 C（02）：盲审报表读取失败 → QcPanel 收到 bBlindKnown=false（未确定），
//                绝不退成回退名单显示证据。
//   场景 D（03）：真实导航事务（真 navGuard）先 await 用**原凭据**释放、后 logout；
//                守卫拒绝则不释放；重复释放幂等；释放失败只提示、不阻断离开。
// 运行：node web/test_batch5_annotation_behavior.mjs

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

const jsx = {
  jsx: (type, props) => ({ type, props }),
  jsxs: (type, props) => ({ type, props }),
  Fragment: "fragment",
};

// 定时器桩：收集 setTimeout / setInterval 回调，按"计划延迟"排序，供用例精确触发
// "下一次续租"（递归 setTimeout）与"1s 展示 tick"（setInterval）。
function createTimers() {
  const q = new Map();
  const intervals = new Map();
  let n = 0;
  return {
    q,
    intervals,
    window: {
      setTimeout(fn, ms) { const id = ++n; q.set(id, { fn, ms }); return id; },
      clearTimeout(id) { q.delete(id); },
      setInterval(fn, ms) { const id = ++n; intervals.set(id, { fn, ms }); return id; },
      clearInterval(id) { intervals.delete(id); },
      addEventListener() {}, removeEventListener() {},
    },
    // 触发**最小的待续租定时器**（续租调度用递归 setTimeout，只有一个是活动的）。
    fireEarliest() {
      let bestId = null, bestMs = Infinity;
      for (const [id, e] of q) if (e.ms < bestMs) { bestMs = e.ms; bestId = id; }
      if (bestId === null) return null;
      const e = q.get(bestId); q.delete(bestId); e.fn();
      return { ms: bestMs };
    },
    // 触发指定周期的全部 setInterval 回调（每周期只跑一次）。
    fireInterval(nMs) {
      let nFired = 0;
      for (const e of intervals.values()) if (e.ms === nMs) { e.fn(); nFired += 1; }
      return nFired;
    },
  };
}

function load(session, api, timers, optDeps = {}) {
  const cache = new Map();
  const React = optDeps.React;
  const runtime = optDeps.runtime;
  const req = (name) => {
    if (name === "react") return React;
    if (name === "react/jsx-runtime") return jsx;
    if (name.includes("transfers/filesystem")) return { supportsDirectoryDownload: () => false, supportsFileDownload: () => false };
    if (name.includes("components/useModalA11y")) return { useModalA11y: () => {} };
    if (name.includes("auth/permissions")) return { canDo: () => true, kPermissionLabels: {} };
    if (name.includes("components/ConfirmDialog")) return { useConfirmAction: () => ({ elConfirm: null, request: async () => false }) };
    if (name.includes("components/useModalA11y")) return { useModalA11y: () => {} };
    if (name.includes("auth/permissions")) return { canDo: () => true, kPermissionLabels: {} };
    if (name.includes("components/ConfirmDialog")) return { useConfirmAction: () => ({ elConfirm: null, request: async () => false }) };
    if (name.includes("api/client")) return { SpApiError: optDeps.SpApiError };
    if (name.includes("auth/AuthProvider")) return { useAuth: () => ({ session }) };
    if (name.includes("useDraftAutosave")) {
      const m = loadMod("annotation/useDraftAutosave.ts");
      return { useDraftAutosave: (...a) => m.useDraftAutosave(...a) };
    }
    if (name.includes("navGuard")) return loadMod("annotation/navGuard.ts");
    if (name.includes("useNavGuardState")) return loadMod("annotation/useNavGuardState.ts");
    if (name.includes("annotation/model")) return loadMod("annotation/model.ts");
    // EventTimeline / QcPanel 在 annotation/ 内以相对说明符导入 model 与 client。
    if (name === "./model") return loadMod("annotation/model.ts");
    if (name === "../annotation/model") return loadMod("annotation/model.ts");
    if (name.includes("qcDiscovery")) return loadMod("annotation/qcDiscovery.ts");
    if (name.includes("CameraGrid")) return { CameraGrid: (props) => ({ type: "CameraGrid", props }) };
    if (name.includes("EventTimeline")) {
      const m = loadMod("annotation/EventTimeline.tsx");
      return { EventTimeline: m.EventTimeline, firstActiveLabelId: m.firstActiveLabelId };
    }
    if (name.includes("QcPanel")) return { QcPanel: (props) => ({ type: "QcPanel", props }) };
    if (name.includes("AnnotationForms")) return loadMod("annotation/AnnotationForms.tsx");
      if (name.includes("/playhead")) return loadMod("annotation/playhead.ts");
      if (name.includes("useInlineConfirmation")) return loadMod("annotation/useInlineConfirmation.ts");
      // usePopoverA11y 是真实模块：加载真实实现，否则兜底 Proxy 把 hook 名变成字符串。
      if (name.includes("usePopoverA11y")) return loadMod("components/usePopoverA11y.ts");
      if (name.includes("PlaybackViews")) return {
        PlaybackCameras: function CameraGrid(props) { return { type: "CameraGrid", props }; },
        PlaybackTimeline: function EventTimeline(props) { return { type: "EventTimeline", props }; },
      };
    if (name.includes("useQualityFlow")) return { useQualityFlow: () => ({ bEnabled: false, jsFlow: null, refresh: async () => {}, accept: () => {} }) };
      if (name.includes("ai/aiOverlayHistory")) return loadMod("ai/aiOverlayHistory.ts");
      if (name.includes("ai/useAiAnnotationRun")) return {
        useAiAnnotationRun: () => ({
          bFeatureAvailable: false,
          readiness: { kind: "not_ready", reason: "测试未接入 AI" },
          lifecycle: { kind: "idle" },
          authorizeRun: async () => {},
          noteOverlayRemoved: () => {},
          reset: () => {},
          hasOverlay: false,
        }),
      };
      if (name.includes("useAnnotationWorkspace")) return loadMod("pages/annotation/useAnnotationWorkspace.ts");
    if (name.includes("useLabels")) return loadMod("pages/annotation/useLabels.ts");
      if (name.includes("useAnnotationStatus")) return loadMod("pages/annotation/useAnnotationStatus.ts");
      if (name.includes("useLease")) return loadMod("pages/annotation/useLease.ts");
    if (name.includes("usePreviewIndex")) return loadMod("pages/annotation/usePreviewIndex.ts");
      if (name.includes("useReviewQueue")) return loadMod("pages/annotation/useReviewQueue.ts");
    return new Proxy({}, { get: (_, key) => String(key) });
  };
  const loadMod = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const output = compile(strFile);
    const module = { exports: {} };
    vm.runInNewContext(output, {
      module, exports: module.exports, require: req, window: timers.window, Date, console,
      TextEncoder, crypto: require("node:crypto").webcrypto,
      AbortController, performance: optDeps.performance ?? { now: () => Date.now() },
      document: { visibilityState: "visible", addEventListener() {}, removeEventListener() {} },
      setInterval: timers.window.setInterval, clearInterval: timers.window.clearInterval,
      // 释放预算（navGuard.releaseWithinBudget 的默认 optTimers）在 vm 全局上取
      // setTimeout/clearTimeout：用同一套可控定时器桩，超时不真实触发、完成后必被清除。
      setTimeout: timers.window.setTimeout, clearTimeout: timers.window.clearTimeout,
      ResizeObserver: class { observe() {} disconnect() {} },
      requestAnimationFrame: () => 1, cancelAnimationFrame() {},
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  return loadMod;
}

function makeApi(jsOverrides = {}) {
  const js = {
    getAnnotationStatus: async () => ({ enabled: true, can_edit: true,
      preparation: { state: "READY", index_blob_id: "index" } }),
    listAnnotationLabels: async () => ({ labels: [], revision: 0 }),
    getAnnotationPreviewIndex: async () => ({ episodes: [
      { episode_index: 0, frame_count: 2, duration_us: 1000, cameras: {}, frame_timestamps_us: [0, 1000] }] }),
    getAnnotationEpisode: async () => ({ events: [], episode: null, published_version: 0, lease: {} }),
    findQcPackage: async () => null,
    scopeId: "scope|p|u",
    releaseAnnotation: async () => {},
    ...jsOverrides,
  };
  return js;
}

async function renderAndSettle(Page, runtime, props, timers) {
  let page = null;
  const render = () => {
    runtime.active.cursor = 0;
    runtime.dirty = false;
    page = Page(props);
    const queue = runtime.effects;
    runtime.effects = [];
    queue.forEach((fn) => fn());
    return page;
  };
  // 冲刷在途 Promise；有新的状态更新则重渲染。返回当前渲染树。
  const update = async () => {
    for (let i = 0; i < 60; i += 1) { await Promise.resolve(); if (runtime.dirty) render(); }
    return page;
  };
  render();
  await update();
  return { render, update, get page() { return page; } };
}

// 按组件名在渲染树里找元素（React 不"调用"子组件，故只能取元素 props）。
const nodeByName = (node, strName, out = []) => {
  if (node === null || node === undefined || typeof node !== "object") return out;
  if (Array.isArray(node)) { node.forEach((x) => nodeByName(x, strName, out)); return out; }
  if (node.type === strName || (typeof node.type === "function" && node.type.name === strName)) {
    out.push(node);
  }
  nodeByName(node.props?.children, strName, out);
  return out;
};

const buttonByText = (node, strText) => {  let found = null;
  const walk = (n) => {
    if (found || n === null || n === undefined || typeof n !== "object") return;
    if (Array.isArray(n)) { n.forEach(walk); return; }
    if (n.type === "button") {
      const kids = n.props?.children;
      const str = Array.isArray(kids) ? kids.filter((x) => typeof x === "string").join("") : String(kids ?? "");
      if (str.includes(strText)) { found = n; return; }
    }
    walk(n.props?.children);
  };
  walk(node);
  return found;
};

// ===========================================================================
console.log("B5-6.9-01 行为：新服 lease_remaining_ms 决定单调续租节奏（不受墙钟影响）");
{
  const { React, runtime } = createHooks();
  const timers = createTimers();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  // performance.now 单调：初值 1000，每次调用不推进（RTT=0，便于精确断言间隔）。
  let nNow = 1_000;
  const api = makeApi({
    claimAnnotation: async () => ({ lease_token: "lease1", expires_at: "2026-01-01T00:02:00Z",
      lease_remaining_ms: 90_000, draft_revision: 0, episode_published_version: 0, draft: [], episode: null }),
    renewAnnotationLease: async () => ({ expires_at: "2026-01-01T00:03:30Z", lease_remaining_ms: 90_000 }),
  });
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError, performance: { now: () => nNow } });
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime,
    { api, packageId: "a".repeat(32), version: 1, episode: 0, onBack() {}, onEpisodeChange() {} }, timers);
  // 进入工作台自动领取编辑权，无需点击（按钮只在被他人持有时作为兜底出现）。
  for (let i = 0; i < 40; i += 1) { await Promise.resolve(); if (runtime.dirty) r.render(); }
  // 领取后应排下一次续租：间隔 = TTL/3（90s → 30s）。
  const vDueMs = [...timers.q.values()].map((e) => e.ms);
  check(vDueMs.includes(30_000), "领取后按 lease_remaining_ms 的 TTL/3 安排续租（30s）");
  check(!vDueMs.includes(10_000), "新服不使用旧服固定 10s");
  check(!vDueMs.includes(90_000), "不以整个 TTL 为续租间隔（会来不及续租）");
}

console.log("B5-6.9-01 行为：旧服无 lease_remaining_ms → 固定 10s 续租");
{
  const { React, runtime } = createHooks();
  const timers = createTimers();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  const api = makeApi({
    claimAnnotation: async () => ({ lease_token: "lease1",
      expires_at: new Date(Date.now() + 900_000).toISOString(), // 本机时钟不可信：若按它推 TTL 会得很大间隔
      draft_revision: 0, episode_published_version: 0, draft: [], episode: null }),
  });
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError, performance: { now: () => 1_000 } });
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime,
    { api, packageId: "a".repeat(32), version: 1, episode: 0, onBack() {}, onEpisodeChange() {} }, timers);
  // 进入工作台自动领取编辑权，无需点击（按钮只在被他人持有时作为兜底出现）。
  for (let i = 0; i < 40; i += 1) { await Promise.resolve(); if (runtime.dirty) r.render(); }
  const vDueMs = [...timers.q.values()].map((e) => e.ms);
  check(vDueMs.includes(10_000), "旧服固定 10s 续租（不从 expires_at 与本机墙钟推 TTL）");
}

console.log("B5-6.9-01 行为：remaining-RTT≤0 → 不排续租（视为到期），不每秒循环");
{
  const { React, runtime } = createHooks();
  const timers = createTimers();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  const api = makeApi({
    claimAnnotation: async () => ({ lease_token: "lease1", expires_at: "2026-01-01T00:00:01Z",
      lease_remaining_ms: 2_000, draft_revision: 0, episode_published_version: 0, draft: [], episode: null }),
  });
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError, performance: { now: () => 1_000 } });
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime,
    { api, packageId: "a".repeat(32), version: 1, episode: 0, onBack() {}, onEpisodeChange() {} }, timers);
  // 进入工作台自动领取编辑权，无需点击（按钮只在被他人持有时作为兜底出现）。
  for (let i = 0; i < 40; i += 1) { await Promise.resolve(); if (runtime.dirty) r.render(); }
  // 领取本身不检查过期；下一轮 renew 在到点时触发。这里直接触发已排的定时器：
  // remaining(2000) - RTT(0) = 2000 > 0，仍排 1000ms 下限，但绝不是"每秒永远循环"——
  // 触发一次后若 renew 返回 remaining≤RTT 会转到期。
  const vDueMs = [...timers.q.values()].map((e) => e.ms);
  check(vDueMs.length === 1 && vDueMs[0] >= 1_000,
        "极短租约只排一个续租定时器（≥1s 下限），不排多个积压周期");
}

// ===========================================================================
console.log("B5-6.9-02 行为：盲审已移除——optReview 不再携带盲审字段");
{
  const { React, runtime } = createHooks();
  const timers = createTimers();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  const api = makeApi({ findQcPackage: async () => null });
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError, performance: { now: () => 1_000 } });
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime,
    { api, packageId: "a".repeat(32), version: 1, episode: 0, onBack() {}, onEpisodeChange() {} }, timers);
  const vPanels = nodeByName(r.page, "QcPanel");
  check(vPanels.length === 1, "QcPanel 已渲染");
  check(vPanels[0].props.optReview.bBlindKnown === undefined &&
        vPanels[0].props.optReview.bBlind === undefined,
        "optReview 不再携带 bBlind/bBlindKnown（审核证据始终可见）");
}

// ===========================================================================
console.log("B5-6.9-09 行为：草稿保存 409 按 e.code 区分文案（draft_conflict vs lease_conflict）");
for (const [strCode, strExpect] of [["draft_conflict", "草稿修订号冲突"],
                                    ["lease_conflict", "编辑权已失效"]]) {
  const { React, runtime } = createHooks();
  const timers = createTimers();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  const api = makeApi({
    claimAnnotation: async () => ({ lease_token: "lease1", expires_at: "2026-01-01T00:02:00Z",
      lease_remaining_ms: 90_000, draft_revision: 0, episode_published_version: 0, draft: [], episode: null }),
    saveAnnotationDraft: async () => { throw new SpApiError(409, strCode); },
  });
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError, performance: { now: () => 1_000 } });
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime,
    { api, packageId: "a".repeat(32), version: 1, episode: 0, onBack() {}, onEpisodeChange() {} }, timers);
  // 进入工作台自动领取编辑权，无需点击（按钮只在被他人持有时作为兜底出现）。
  await r.update();
  // 触发一次编辑 → 防抖定时器 → 保存 409。
  const vTimelines = nodeByName(r.page, "EventTimeline");
  vTimelines[0].props.onEventsChange([
    { event_id: "e1", kind: "point", label_id: "0".repeat(32), start_us: 0, end_us: 0, note: "x" },
  ]);
  await r.update();
  timers.fireEarliest();
  await r.update();
  const strText = JSON.stringify(r.page);
  check(strText.includes(strExpect),
        `${strCode} → 文案含“${strExpect}”（两 409 不笼统报同一句）`);
}

// ===========================================================================
// B5-6.9-03（设计 §8.1）：离开守卫通过后、切换动作之前，用**原凭据**主动 await 释放；
// 同步取消/守卫拒绝则不释放；重复释放幂等；释放失败只提示、不阻断已确认的离开。
//
// 覆盖缺口：test_batch5_web.mjs 只测 releaseWithinBudget 预算函数本身，
// test_nav_guard.mjs 只用计数器替身验离开动作的执行时机。这里把**真实**
// pages/Annotation.tsx（真 navGuard 事务 + 真释放接线）接到一个记录 DELETE 的假 client，
// 钉住"原凭据 → 会话失效之前 → 确认成功"这条契约：若把释放放回卸载 cleanup，
// logout 已先让会话失效，DELETE 必然 401（本条目的原始症状）。
//
// 假 client：会话失效后任何释放请求都 401（与真实服务端一致）。
function makeReleaseRecorder() {
  let bSessionValid = true;
  const vCalls = [];
  const vOrder = [];
  return {
    vCalls,
    vOrder,
    invalidateSession() { bSessionValid = false; },
    releaseAnnotation: async (strPackageId, nEpisode, strLeaseToken) => {
      vOrder.push("release");
      vCalls.push({ strPackageId, nEpisode, strLeaseToken, bSessionValid });
      if (!bSessionValid) throw new Error("401 unauthenticated");
    },
  };
}

const kReleasePackageId = "a".repeat(32);
const kReleaseLeaseToken = "lease-orig-0001";
const claimWithLease = async () => ({
  lease_token: kReleaseLeaseToken, expires_at: "2026-01-01T00:02:00Z",
  lease_remaining_ms: 90_000, draft_revision: 0, episode_published_version: 0,
  draft: [], episode: null,
});
const jsReleaseProps = (api) => ({
  api, packageId: kReleasePackageId, version: 1, episode: 0,
  onBack() {}, onEpisodeChange() {},
});

console.log("B5-6.9-03 行为：真实导航事务用原凭据在会话失效之前完成 DELETE");
{
  const { React, runtime } = createHooks();
  const timers = createTimers();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  const rec = makeReleaseRecorder();
  const api = makeApi({ claimAnnotation: claimWithLease, releaseAnnotation: rec.releaseAnnotation });
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError, performance: { now: () => 1_000 } });
  const navGuard = loadMod("annotation/navGuard.ts");
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime, jsReleaseProps(api), timers);
  // 进入工作台自动领取编辑权，无需点击（按钮只在被他人持有时作为兜底出现）。
  await r.update();
  check(rec.vCalls.length === 0, "领取后不立即释放（只在离开时释放）");
  check(navGuard.hasNavigationGuard() === true, "工作台已注册导航守卫");

  // 真实导航事务：切换动作模拟 logout——先让会话失效，再切页。
  let bActionRan = false;
  const bRan = await navGuard.runNavigationTransaction(async () => {
    rec.vOrder.push("action");
    bActionRan = true;
    rec.invalidateSession();
  });
  check(bRan === true && bActionRan === true, "守卫通过 → 切换动作执行");
  check(rec.vCalls.length === 1, "恰好发一次 DELETE 释放");
  check(rec.vCalls[0].strLeaseToken === kReleaseLeaseToken, "DELETE 携带 claim 返回的原租约凭据");
  check(rec.vCalls[0].strPackageId === kReleasePackageId && rec.vCalls[0].nEpisode === 0,
        "DELETE 指向原包与原 episode");
  check(rec.vCalls[0].bSessionValid === true, "发出释放时会话仍有效（DELETE 不会 401）");
  check(rec.vOrder.join(",") === "release,action",
        "释放先于登出/切页，实际顺序 " + rec.vOrder.join(" > "));
  check(navGuard.getLeaveNotice() === null, "释放确认成功 → 不写“租约可能保留至到期”提示");
  check(![...timers.q.values()].some((e) => e.ms === 5_000), "释放预算定时器完成后被清除（无残留）");
}

console.log("B5-6.9-03 行为：守卫拒绝（草稿保存失败 + 用户取消离开）→ 不发 DELETE、不切页");
{
  const { React, runtime } = createHooks();
  const timers = createTimers();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  const rec = makeReleaseRecorder();
  let nConfirm = 0;
  timers.window.confirm = () => { nConfirm += 1; return false; };  // 用户拒绝放弃未保存的修改
  const api = makeApi({
    claimAnnotation: claimWithLease,
    releaseAnnotation: rec.releaseAnnotation,
    saveAnnotationDraft: async () => { throw new Error("network down"); },
  });
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError, performance: { now: () => 1_000 } });
  const navGuard = loadMod("annotation/navGuard.ts");
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime, jsReleaseProps(api), timers);
  // 进入工作台自动领取编辑权，无需点击（按钮只在被他人持有时作为兜底出现）。
  await r.update();
  // 一次真实编辑 → 有未保存草稿；守卫的 flush 会失败并要求用户确认放弃。
  nodeByName(r.page, "EventTimeline")[0].props.onEventsChange([
    { event_id: "e1", kind: "point", label_id: "L1", start_us: 0, end_us: 0 },
  ]);
  await r.update();
  let bActionRan = false;
  const pendingNavigation = navGuard.runNavigationTransaction(async () => { bActionRan = true; });
  await r.update();
  check(nodeByName(r.page, "div").some((x) => x.props?.role === "alertdialog"), "保存失败 → 显示内联确认");
  buttonByText(r.page, "保留草稿").props.onClick();
  const bRan = await pendingNavigation;
  check(bRan === false, "用户取消 → 导航事务被拒绝");
  check(bActionRan === false, "被留下 → 切换动作不执行");
  check(rec.vCalls.length === 0, "被留下 → 不发 DELETE（同步取消不释放租约）");
  check(navGuard.getLeaveNotice() === null, "未发释放 → 不写释放失败提示");
}

console.log("B5-6.9-03 行为：重复执行离开动作幂等（同一租约只 DELETE 一次）");
{
  const { React, runtime } = createHooks();
  const timers = createTimers();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  const rec = makeReleaseRecorder();
  const api = makeApi({ claimAnnotation: claimWithLease, releaseAnnotation: rec.releaseAnnotation });
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError, performance: { now: () => 1_000 } });
  const navGuard = loadMod("annotation/navGuard.ts");
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime, jsReleaseProps(api), timers);
  // 进入工作台自动领取编辑权，无需点击（按钮只在被他人持有时作为兜底出现）。
  await r.update();
  await navGuard.runLeaveAction();
  check(rec.vCalls.length === 1, "第一次执行离开动作 → 发一次 DELETE");
  await navGuard.runLeaveAction();
  check(rec.vCalls.length === 1, "第二次执行 → 同一租约不重复 DELETE（卸载兜底与离开动作不叠发）");
}

console.log("B5-6.9-03 行为：释放抛错（401）只提示、不阻断已确认的离开");
{
  const { React, runtime } = createHooks();
  const timers = createTimers();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  const api = makeApi({
    claimAnnotation: claimWithLease,
    // 与真实 401 响应同形：错误文本本身已带 Error 对象字符串化的前缀。
    releaseAnnotation: async () => { throw new Error("Error: 401 unauthenticated"); },
  });
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError, performance: { now: () => 1_000 } });
  const navGuard = loadMod("annotation/navGuard.ts");
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime, jsReleaseProps(api), timers);
  // 进入工作台自动领取编辑权，无需点击（按钮只在被他人持有时作为兜底出现）。
  await r.update();
  let bActionRan = false;
  const bRan = await navGuard.runNavigationTransaction(async () => { bActionRan = true; });
  const strNotice = navGuard.getLeaveNotice();
  check(bRan === true && bActionRan === true, "释放失败不改写结果：已确认的离开仍然完成");
  check(typeof strNotice === "string" && strNotice.includes("租约可能保留至到期"),
        "抛错路径的提示传达“租约可能保留至到期”，实际：" + String(strNotice));
  check(typeof strNotice === "string" && !strNotice.includes("Error: "),
        "提示不带重复的 Error 前缀，实际：" + String(strNotice));
}

console.log("B5-6.9-03 行为：释放超预算（5s，请求永不返回）只提示、不阻断已确认的离开");
{
  const { React, runtime } = createHooks();
  const timers = createTimers();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  const api = makeApi({
    claimAnnotation: claimWithLease,
    // 释放请求永不返回：不设预算就会永远卡住已确认的离开。
    releaseAnnotation: () => new Promise(() => {}),
  });
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError, performance: { now: () => 1_000 } });
  const navGuard = loadMod("annotation/navGuard.ts");
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime, jsReleaseProps(api), timers);
  // 进入工作台自动领取编辑权，无需点击（按钮只在被他人持有时作为兜底出现）。
  await r.update();
  let bActionRan = false;
  const pRun = navGuard.runNavigationTransaction(async () => { bActionRan = true; });
  for (let i = 0; i < 8; i += 1) await Promise.resolve();
  const entryBudget = [...timers.q.entries()].find(([, e]) => e.ms === 5_000);
  check(entryBudget !== undefined, "释放请求在途时挂了 5s 预算定时器（不会无限等待）");
  if (entryBudget !== undefined) { timers.q.delete(entryBudget[0]); entryBudget[1].fn(); }
  const bRan = await pRun;
  const strNotice = navGuard.getLeaveNotice();
  check(bRan === true && bActionRan === true, "超时不改写结果：已确认的离开仍然完成");
  check(typeof strNotice === "string" && strNotice.includes("租约可能保留至到期"),
        "超时路径的提示传达“租约可能保留至到期”，实际：" + String(strNotice));
  check(![...timers.q.values()].some((e) => e.ms === 5_000), "预算定时器完成后被清除（无残留）");
}

// 渲染树取文本（跨层拼接）。
const nodeText = (node, out = []) => {
  if (node === null || node === undefined || typeof node === "boolean") return out;
  if (typeof node === "string" || typeof node === "number") { out.push(String(node)); return out; }
  if (Array.isArray(node)) { node.forEach((x) => nodeText(x, out)); return out; }
  if (typeof node === "object") nodeText(node.props?.children, out);
  return out;
};

// ===========================================================================
console.log("B5-6.9-01 行为：剩余租约秒数按 1s tick 刷新（不冻结在旧渲染值）");
{
  // 渲染期直接读 renewDeadlinesRef + performance.now() 只在恰好重渲染时更新：续租成功后
  // 界面会一直显示旧秒数。这里推进单调时钟并触发 1s tick，秒数必须跟着变。
  const { React, runtime } = createHooks();
  const timers = createTimers();
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  let nNow = 1_000;
  const jsLease = (nRemaining) => ({ expires_at: "2026-01-01T00:02:00Z",
    lease_remaining_ms: nRemaining });
  const api = makeApi({
    claimAnnotation: async () => ({ ...jsLease(90_000), lease_token: "lease1",
      draft_revision: 0, episode_published_version: 0, draft: [], episode: null }),
    renewAnnotationLease: async () => jsLease(90_000),
  });
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError, performance: { now: () => nNow } });
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime,
    { api, packageId: "a".repeat(32), version: 1, episode: 0, onBack() {}, onEpisodeChange() {} }, timers);
  // 进入工作台自动领取编辑权，无需点击（按钮只在被他人持有时作为兜底出现）。
  await r.update();
  const strShown = () => nodeText(r.page).join("");
  check(strShown().includes("约剩 90s"), `领取后显示剩余 90s（实际含「${strShown().includes("约剩") ? "约剩" : "无"}」）`);
  check(timers.intervals.size > 0, "剩余秒数挂了 1s 展示定时器（不是渲染期读 ref）");
  // 推进单调时钟 5s 并触发一次 1s tick：显示的秒数必须更新。
  nNow += 5_000;
  const nFired = timers.fireInterval(1_000);
  check(nFired >= 1, `触发 1s tick（实际 ${nFired} 个）`);
  r.render();
  check(strShown().includes("约剩 85s"),
        `推进 5s 后显示 85s（实际：${strShown().match(/约剩 \d+s/)?.[0] ?? "未更新"}）`);
  check(!strShown().includes("约剩 90s"), "不再显示冻结的旧秒数");
}

// ===========================================================================
console.log("B5-6.9-05 行为：事件项空格只选中，不冒泡成全局播放/暂停");
{
  const { React, runtime } = createHooks();
  const timers = createTimers();
  const loadMod = load({}, makeApi(), timers,
    { React, runtime, SpApiError: class extends Error {}, performance: { now: () => 0 } });
  const { EventTimeline } = loadMod("annotation/EventTimeline.tsx");
  let nSelected = 0;
  const r = await renderAndSettle(EventTimeline, runtime, {
    events: [{ event_id: "e1", kind: "interval", label_id: "l1", start_us: 0, end_us: 1_000 }],
    labels: [{ label_id: "l1", name: "抓取", color: "#ff3b30" }],
    durationUs: 2_000, frames: [0, 1_000], currentUs: 0, editable: true, selectedId: null,
    draftKind: "interval", onEventsChange() {}, onSelect() { nSelected += 1; },
    onSeek() {}, onGestureStart() {},
  }, timers);
  const vItems = nodeByName(r.page, "div").filter((n) => n.props?.role === "option");
  check(vItems.length === 1, `渲染出 1 个事件项（实际 ${vItems.length}）`);
  let nPrevented = 0;
  let nStopped = 0;
  vItems[0].props.onKeyDown({
    key: " ",
    preventDefault() { nPrevented += 1; },
    stopPropagation() { nStopped += 1; },
  });
  check(nPrevented === 1, "空格先 preventDefault（不滚动页面）");
  check(nStopped === 1,
        "选择分支必须 stopPropagation（否则 window 的 keydown 再当成播放/暂停）");
  check(nSelected === 1, "仍然选中了该事件（一次按键只做一件事）");
  // 非导航键不得被截获，也不得误加 preventDefault/stopPropagation。
  nPrevented = 0; nStopped = 0;
  vItems[0].props.onKeyDown({
    key: "a",
    preventDefault() { nPrevented += 1; },
    stopPropagation() { nStopped += 1; },
  });
  check(nPrevented === 0 && nStopped === 0, "非导航键不拦（不干扰文字输入等）");
}

// ===========================================================================
console.log("B5-6.9-04 行为：QcPanel 报告就绪即显示判定/优先级 chip（盲审已移除）");
{
  const jsReport = { decision: "REVIEW", priority: "P1", issues: [], rule_version: "R-1" };
  const renderPanel = async () => {
    const { React, runtime } = createHooks();
    const timers = createTimers();
    const jsApi = makeApi({
      findQcPackage: async () => ({ qcPackageId: "b".repeat(32), qcVersion: 1 }),
      readQcEntry: async () => jsReport,
    });
    const loadMod = load({}, jsApi, timers, { React, runtime, SpApiError: class extends Error {},
                                              performance: { now: () => 0 } });
    const { QcPanel } = loadMod("annotation/QcPanel.tsx");
    return renderAndSettle(QcPanel, runtime, {
      api: jsApi,
      sourcePackageId: "a".repeat(32), sourceVersion: 1, episode: 0, onJump() {},
      optReview: { bHasLease: false, onReview: async () => {}, onSubmitReview: async () => true },
    }, timers);
  };
  const chipsOf = (page) => nodeByName(page, "span")
    .filter((n) => String(n.props?.className ?? "").includes("qc-decision"));
  const r = await renderPanel();
  check(chipsOf(r.page).length === 1,
        `报告就绪 → 显示判定/优先级 chip（实际 ${chipsOf(r.page).length} 个）`);
  check(!nodeText(r.page).join("").includes("本任务为盲审"), "不再出现盲审隐藏提示");
  check(!nodeText(r.page).join("").includes("正在确认审核方式"), "不再出现盲审确认提示");
}

// ===========================================================================
console.log("QC-03 行为：REJECT 不显示“无 QC 问题”，历史 _reasons 可见且不能批准");
{
  // schema=1 历史报告：REJECT 的完整性原因只有 `_reasons`，正式 issues 为空。
  const jsReport = {
    schema_version: 1, episode_index: 0, annotation_digest: "a".repeat(64),
    decision: "REJECT", priority: "P2", scores: {}, events: [], issues: [],
    _reasons: ["帧时间戳倒退：第 12 帧 3000µs < 上一帧 4000µs"],
    _hints: [],
  };
  const { React, runtime } = createHooks();
  const timers = createTimers();
  const jsApi = makeApi({
    findQcPackage: async () => ({ qcPackageId: "b".repeat(32), qcVersion: 1 }),
    readQcEntry: async (_id, _ver, strPath) =>
      (strPath === "qc/index.json" ? { qc_rule_version: "R-1" } : jsReport),
    listAnnotationReviews: async () => ({ items: [] }),
  });
  const loadMod = load({}, jsApi, timers, { React, runtime, SpApiError: class extends Error {},
                                            performance: { now: () => 0 } });
  const { QcPanel } = loadMod("annotation/QcPanel.tsx");
  const r = await renderAndSettle(QcPanel, runtime, {
    api: jsApi,
    sourcePackageId: "a".repeat(32), sourceVersion: 1, episode: 0, onJump() {}, layout: "page",
    optReview: { bHasLease: true, onReview: async () => {}, onSubmitReview: async () => true },
  }, timers);
  const strText = nodeText(r.page).join("");
  check(!strText.includes("无 QC 问题"), "REJECT 不再显示“无 QC 问题。”");
  check(!strText.includes("无质检问题 → 可直接通过"), "REJECT 不再显示“可直接通过”提示");
  check(strText.includes("机器拒绝依据（历史报告原始字段）"), "历史 `_reasons` 有固定标题");
  check(strText.includes("该报告未带正式问题条目"), "说明历史报告没有正式问题条目");
  check(strText.includes(jsReport._reasons[0]), "原始拒绝原因逐条可见");
  check(strText.includes("原始数据被机器拒绝，不能批准；请退回修改或上报复核"),
        "审核提示改为“拒绝不能批准”");
  const elPass = buttonByText(r.page, "提交质检结论（通过）");
  check(elPass !== null && elPass.props.disabled === true,
        "REJECT 下“提交质检结论（通过）”禁用");
  const elEscalate = buttonByText(r.page, "上报复核…");
  check(elEscalate !== null && elEscalate.props.disabled !== true, "上报复核仍可用");
}

// ===========================================================================
// P0-5 判据 1：标注工作台的 h1 与 aria-live 必须真的出现在渲染输出里。
// 这些属性不是样式，CSS 静态扫描覆盖不到；断言直接查真实页面的渲染树，
// 撤销 <h1> 或 aria-live 属性后本用例失败（与上面各场景同一渲染路径）。
console.log("P0-5 判据 1：标注工作台渲染出 h1 与 aria-live 活区");
{
  const { React, runtime } = createHooks();
  const timers = createTimers();
  const api = makeApi();
  const loadMod = load({ current_project_id: "project", user: { username: "a" } }, api, timers,
    { React, runtime, SpApiError: class extends Error {}, performance: { now: () => 0 } });
  const Page = loadMod("pages/Annotation.tsx").AnnotationPage;
  const r = await renderAndSettle(Page, runtime,
    { api, packageId: "a".repeat(32), version: 1, episode: 0, onBack() {}, onEpisodeChange() {} },
    timers);
  const vH1 = nodeByName(r.page, "h1");
  check(vH1.length === 1, `标注工作台恰有 1 个 h1（实际 ${vH1.length}）`);
  check(nodeText(vH1[0]).join("").includes("事件标注工作台"),
        `h1 文本点明页面（实际 "${nodeText(vH1[0]).join("")}"）`);
  // 活区：保存态胶囊等状态必须能被读屏播报（颜色/图标变化对读屏不可感知）。
  const vLive = nodeByName(r.page, "span").filter((n) => n.props?.["aria-live"] !== undefined);
  check(vLive.length >= 1, `标注工作台至少有 1 个 aria-live 活区（实际 ${vLive.length}）`);
  check(vLive.some((n) => n.props.role === "status" && n.props["aria-live"] === "polite"),
        "保存态活区带 role=status + aria-live=polite（状态变化用 polite，错误才用 alert）");
}

// ===========================================================================
console.log("B3 行为：schema=2 覆盖/训练阻断可见，未执行不等于通过，schema=1 不显示新块");
{
  const jsReport2 = {
    schema_version: 2, mode: "annotated_multimodal_v1", episode_index: 0,
    annotation_digest: "a".repeat(64),
    identity: { generation: 3, attempt: 1, submission_id: "s".repeat(32), task_id: "t".repeat(32) },
    configuration: { config_id: "c".repeat(32), config_digest: "d".repeat(64),
                     qc_rule_version: "qc_v2.0", extractor_version: "fx_v1.3" },
    execution: { status: "completed", worker_version: "1.0.0", converter_version: "1.0.0" },
    decision: "REVIEW", priority: "P2", scores: {}, events: [],
    issues: [{ rule: "MM-T02", severity: "P2", reason: "帧间隔 300ms 超过阈值 150ms" }],
    coverage: [
      { stream: "cameras/head", rule: "MM-I02", execution: "completed", result: "clear",
        sample_count: 120, reason: "" },
      { stream: "cameras/right_wrist", rule: "MM-I02", execution: "insufficient",
        result: "unknown", sample_count: null, reason: "清单确认缺少该路相机" },
      { stream: "time_axis", rule: "MM-T01", execution: "completed", result: "clear",
        sample_count: 120 },
      { stream: "time_axis", rule: "MM-T02", execution: "completed", result: "finding",
        sample_count: 119, reason: "帧间隔 300ms 超过阈值 150ms" },
      { stream: "gripper/right", rule: "MM-I02", execution: "not_run", result: "unknown",
        reason: "该侧未执行" },
    ],
    evidence_index: [],
    limitations: [{ code: "MM-C03", detail: "未做暗场标定" }],
    training_blockers: ["camera_missing:right_wrist", "stream_insufficient:time_axis"],
  };
  const { React, runtime } = createHooks();
  const timers = createTimers();
  const jsApi = makeApi({
    findQcPackage: async () => ({ qcPackageId: "b".repeat(32), qcVersion: 1 }),
    readQcEntry: async (_id, _ver, strPath) =>
      (strPath === "qc/index.json" ? { qc_rule_version: "qc_v2.0" } : jsReport2),
    listAnnotationReviews: async () => ({ items: [] }),
  });
  const loadMod = load({}, jsApi, timers, { React, runtime, SpApiError: class extends Error {},
                                            performance: { now: () => 0 } });
  const { QcPanel } = loadMod("annotation/QcPanel.tsx");
  const r2 = await renderAndSettle(QcPanel, runtime, {
    api: jsApi,
    sourcePackageId: "a".repeat(32), sourceVersion: 1, episode: 0, onJump() {}, layout: "page",
    optReview: { bHasLease: true, onReview: async () => {}, onSubmitReview: async () => true },
  }, timers);
  const strText2 = nodeText(r2.page).join("");
  check(strText2.includes("检查覆盖"), "schema=2 报告显示检查覆盖块");
  check(strText2.includes("cameras/right_wrist") && strText2.includes("证据不足"),
        "缺流覆盖项显示为证据不足");
  check(strText2.includes("未执行"), "not_run 覆盖项显示为未执行，不渲染成通过");
  check(strText2.includes("有发现"), "finding 覆盖项显示为有发现");
  check(strText2.includes("训练阻断") && strText2.includes("camera_missing:right_wrist")
        && strText2.includes("缺少相机 right_wrist"),
        "训练阻断代码与说明可见");
  check(strText2.includes("已知限制") && strText2.includes("未做暗场标定"),
        "已知限制折叠区可见");
  check(strText2.includes("运行 #3") && strText2.includes("尝试 1"),
        "显示运行代次与尝试次数");
  check(!strText2.includes("无质检问题 → 可直接通过"), "带阻塞问题时不给“可直接通过”");

  const jsReport1 = { ...jsReport2, schema_version: 1 };
  delete jsReport1.coverage;
  delete jsReport1.training_blockers;
  delete jsReport1.limitations;
  delete jsReport1.identity;
  delete jsReport1.configuration;
  delete jsReport1.execution;
  const jsApi1 = makeApi({
    findQcPackage: async () => ({ qcPackageId: "b".repeat(32), qcVersion: 1 }),
    readQcEntry: async (_id, _ver, strPath) =>
      (strPath === "qc/index.json" ? { qc_rule_version: "R-1" } : jsReport1),
    listAnnotationReviews: async () => ({ items: [] }),
  });
  const loadMod1 = load({}, jsApi1, timers, { React, runtime, SpApiError: class extends Error {},
                                              performance: { now: () => 0 } });
  const { QcPanel: QcPanel1 } = loadMod1("annotation/QcPanel.tsx");
  const r1 = await renderAndSettle(QcPanel1, runtime, {
    api: jsApi1,
    sourcePackageId: "a".repeat(32), sourceVersion: 1, episode: 0, onJump() {}, layout: "page",
    optReview: { bHasLease: true, onReview: async () => {}, onSubmitReview: async () => true },
  }, timers);
  const strText1 = nodeText(r1.page).join("");
  check(!strText1.includes("检查覆盖"), "schema=1 报告不显示检查覆盖块");
  check(!strText1.includes("训练阻断"), "schema=1 报告不显示训练阻断块");
}

if (nFailed > 0) {
  console.error(`\n批次 5 标注行为回归：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\n批次 5 标注行为回归全部通过");
