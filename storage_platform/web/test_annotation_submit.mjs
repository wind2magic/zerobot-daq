// 标注提交锁与草稿保存收敛的行为契约。
//
// 提交开始即冻结编辑，直到明确结束。doSubmit 入口**同步**置提交锁（ref）并
// 用 state 驱动界面禁用；applyEvents/updateEpisode/undo/删除快捷键/审核修正/重领等
// 所有修改入口在锁生效期间必须被拒；提交期间在途 flush 与 submit 的迟到结果按编辑会话
// 代际校验；成功清租约进入发布态，失败保留本地内容并释放锁。
//
// navGuard 导航事务在途（以及提交在途）时，工作台必须真正冻结标注编辑。
// 修改回调用 isEditingFrozen() **同步**判断（不能只看 React state，state 更新滞后），
// 冻结置位的**同一 tick** 内直接调用 applyEvents/updateEpisode/undo/删除也必须被拦；
// 冻结只拦"新增编辑"，不拦守卫 flush 保存已有 pending。
//
// doSubmit 在途时导航守卫必须先 await 该在途提交再走 flush 判断，提交完成前
// 不得执行离开动作（由等待保证）；等待的是已在进行的那次提交，不触发新提交。
//
// reset 复位当前代际 saving（否则 beforeunload 误报、watchdog 永久跳过）；
// flush 持续保存等待期间新产生的 pending，绝不提前报告"全部保存成功"。
//
// 做法（同 test_annotation_guard.mjs / test_draft_autosave.mjs 的风格）：用 tsc 把真实
// 源码转成可在 vm 里跑的 CommonJS，配最小 React hooks 运行时 + 无浏览器桩。
//   场景 A：直接驱动真实 useDraftAutosave —— flush 收敛（保存期间的新编辑一并保存，
//           触发第二次 PUT）、reset 复位 saving、代际（reset 后在途 flush 抛错）。
//   场景 B：驱动真实 Annotation.tsx —— 同步提交锁冻结所有编辑入口、同一 tick 重复提交
//           只发一次、提交期间编辑被拒、结束后解锁进入发布态。
// 运行：node web/test_annotation_submit.mjs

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

// ---- 最小 React 运行时 ----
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

// 窗口桩：定时器可控、beforeunload/watchdog 可手动触发。
function createWindow() {
  const timers = new Map();
  const listeners = new Map();
  const intervals = new Map();
  let nNext = 0;
  return {
    timers, listeners, intervals,
    window: {
      setTimeout(fn) { const id = ++nNext; timers.set(id, fn); return id; },
      clearTimeout(id) { timers.delete(id); },
      setInterval(fn) { const id = ++nNext; intervals.set(id, fn); return id; },
      clearInterval(id) { intervals.delete(id); },
      addEventListener(k, fn) { listeners.set(k, fn); },
      removeEventListener(k) { listeners.delete(k); },
      confirm() { return true; },
    },
  };
}

function makeDeferred() {
  let resolve = null;
  let reject = null;
  const p = new Promise((res, rej) => { resolve = res; reject = rej; });
  return { p, resolve, reject };
}

const settle = async (n = 30) => {
  for (let i = 0; i < n; i += 1) await Promise.resolve();
};

const evt = (strId, strNote) => [{
  event_id: strId, kind: "interval", start_us: 0, end_us: 500,
  label_id: "0123456789abcdef0123456789abcdef", note: strNote,
}];

// ============================================================================
// 场景 A：真实 useDraftAutosave —— flush 收敛 / reset 复位 saving / 代际
// ============================================================================
async function runSaverScenarios() {
  console.log("flush 收敛、reset 复位 saving、会话代际");
  const { React, runtime } = createHooks();
  const { window, listeners } = createWindow();
  const output = compile("annotation/useDraftAutosave.ts");
  const module = { exports: {} };
  class SpApiError extends Error {
    constructor(status, code) { super(code); this.status = status; this.code = code; }
  }
  const req = (name) => {
    if (name === "react") return { ...React, default: React };
    if (name.includes("api/client")) return { SpApiError };
    throw new Error(`未预期的 import：${name}`);
  };
  vm.runInNewContext(output, {
      AbortController,
      performance: { now: () => Date.now() },
      document: { visibilityState: "visible", addEventListener() {}, removeEventListener() {} },
    module, exports: module.exports, require: req, Promise, Date, window,
  }, { filename: "useDraftAutosave.ts" });
  const Hook = module.exports.useDraftAutosave;

  const render = (fnSave, optOnConflict) => {
    runtime.active.cursor = 0;
    runtime.dirty = false;
    const saver = Hook(fnSave, optOnConflict);
    const queue = runtime.effects;
    runtime.effects = [];
    queue.forEach((fn) => fn());
    return saver;
  };

  // ---- A1：flush 收敛 —— 保存期间 markDirty 新增编辑必须一并保存 ----
  {
    const d1 = makeDeferred();
    const d2 = makeDeferred();
    let nCalls = 0;
    const fnSave = () => { nCalls += 1; return nCalls === 1 ? d1.p : d2.p; };
    const saver = render(fnSave, () => {});

    saver.markDirty(evt("e1", "first"), null);
    let bFlushSettled = false;
    const pFlush = saver.flush().then((r) => { bFlushSettled = true; return r; });
    await settle();
    check(nCalls === 1, "flush 已发起第一次保存（PUT #1）");

    // 保存 #1 等待期间又编辑：pending 换成新对象。
    saver.markDirty(evt("e2", "second"), null);
    d1.resolve({ draft_revision: 1, saved_at: "T1" });
    await settle();
    check(bFlushSettled === false, "等待期间有新增编辑时 flush 不得提前报告成功");
    check(nCalls === 2, "flush 收敛：新增编辑触发第二次保存（PUT #2）");

    d2.resolve({ draft_revision: 2, saved_at: "T2" });
    const nRev = await pFlush;
    await settle();
    check(bFlushSettled === true, "pending 清空后 flush 才返回");
    check(nRev === 2, "flush 返回最后一次保存的 revision");
    check(saver.hasPending === false, "收敛后无未保存内容");

    const view = render(fnSave, () => {});
    check(view.state === "saved", "收敛后状态为 saved");
  }

  // ---- A2：reset 复位 saving（否则 beforeunload 误报未确认保存）----
  {
    const d1 = makeDeferred();
    const saver = render(() => d1.p, () => {});
    const fnUnload = listeners.get("beforeunload");

    saver.markDirty(evt("e1", "x"), null);
    // 旧 flush 绑定旧会话，reset 后必然抛错：先吞掉，避免未处理拒绝。
    void saver.flush().catch(() => {});
    await settle();
    const eSaving = { defaultPrevented: false, returnValue: "", preventDefault() { this.defaultPrevented = true; } };
    fnUnload(eSaving);
    check(eSaving.defaultPrevented === true, "保存期间 beforeunload 提示未确认保存（基线）");

    // 保存仍在途时重领：reset 必须复位 saving。
    saver.reset(5, null);
    // 让旧保存任务完成（会话已变 → 任务自身作废），释放串行队列。
    d1.resolve({ draft_revision: 1, saved_at: "OLD" });
    await settle();
    const eAfter = { defaultPrevented: false, returnValue: "", preventDefault() { this.defaultPrevented = true; } };
    fnUnload(eAfter);
    check(eAfter.defaultPrevented === false, "reset 后 saving 被复位：不再误报未确认保存");

    // reset 后续保存仍能正常工作（未被残留 saving 卡死）。
    const d2 = makeDeferred();
    let nCalls = 0;
    const fnSave2 = () => { nCalls += 1; return d2.p; };
    const saver2 = render(fnSave2, () => {});
    saver2.reset(5, null);
    saver2.markDirty(evt("e3", "y"), null);
    const p2 = saver2.flush();
    await settle();
    check(nCalls === 1, "reset 后新保存正常发起");
    d2.resolve({ draft_revision: 6, saved_at: "T6" });
    const nRev2 = await p2;
    check(nRev2 === 6, "reset 后新保存正常返回 revision");
  }

  // ---- A3：会话代际 —— reset 期间在途 flush 必须抛错 ----
  {
    const d1 = makeDeferred();
    const saver = render(() => d1.p, () => {});
    saver.markDirty(evt("e1", "old"), null);
    const pFlush = saver.flush();
    await settle();
    saver.reset(3, null);
    d1.resolve({ draft_revision: 1, saved_at: "OLD" });
    let bThrew = false;
    await pFlush.then(() => {}, () => { bThrew = true; });
    check(bThrew, "reset 使会话代际变化，在途 flush 抛错（不返回新会话 revision）");
  }
}

// ============================================================================
// 场景 B：真实 Annotation.tsx —— 同步提交锁冻结编辑入口
// ============================================================================
async function runSubmitLockScenario() {
  console.log("提交锁冻结编辑入口（真实组件源码）");
  const { React, runtime } = createHooks();
  const cache = new Map();
  let saver = null;
  let nPuts = 0;
  let nSubmits = 0;
  let nClaims = 0;
  const dSave = makeDeferred();
  const dSubmit = makeDeferred();
  const timers = new Map();
  let nTimer = 0;
  const listeners = new Map();
  const win = {
    setTimeout(fn) { const id = ++nTimer; timers.set(id, fn); return id; },
    clearTimeout(id) { timers.delete(id); },
    setInterval: () => 9000, clearInterval() {},
    addEventListener(k, fn) { listeners.set(k, fn); },
    removeEventListener(k) { listeners.delete(k); },
    confirm() { return true; },
  };
  class SpApiError extends Error {
    constructor(status, code) { super(code); this.status = status; this.code = code; }
  }
  const session = { current_project_id: "project", user: { username: "anna", display_name: "Anna" } };
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const output = compile(strFile);
    const module = { exports: {} };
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
      if (name.includes("api/client")) return { SpApiError };
      if (name.includes("auth/AuthProvider")) return { useAuth: () => ({ session }) };
      if (name.includes("useDraftAutosave")) {
        const mod = load("annotation/useDraftAutosave.ts");
        return { useDraftAutosave: (...args) => (saver = mod.useDraftAutosave(...args)) };
      }
      if (name.includes("navGuard")) return load("annotation/navGuard.ts");
      if (name.includes("useNavGuardState")) return load("annotation/useNavGuardState.ts");
      if (name.includes("/model")) return load("annotation/model.ts");
      if (name.includes("CameraGrid")) {
        return { CameraGrid: (props) => ({ type: "CameraGrid", props }) };
      }
      if (name.includes("EventTimeline")) {
        const mod = load("annotation/EventTimeline.tsx");
        return { EventTimeline: mod.EventTimeline, firstActiveLabelId: mod.firstActiveLabelId };
      }
      if (name.includes("QcPanel")) return { QcPanel: (props) => ({ type: "QcPanel", props }) };
      if (name.includes("AnnotationForms")) return load("annotation/AnnotationForms.tsx");
      if (name.includes("/playhead")) return load("annotation/playhead.ts");
      if (name.includes("useInlineConfirmation")) return load("annotation/useInlineConfirmation.ts");
      // usePopoverA11y 是真实模块：加载真实实现，否则兜底 Proxy 把 hook 名变成字符串。
      if (name.includes("usePopoverA11y")) return load("components/usePopoverA11y.ts");
      if (name.includes("PlaybackViews")) return {
        PlaybackCameras: function CameraGrid(props) { return { type: "CameraGrid", props }; },
        PlaybackTimeline: function EventTimeline(props) { return { type: "EventTimeline", props }; },
      };
      if (name.includes("useQualityFlow")) return { useQualityFlow: () => ({ bEnabled: false, jsFlow: null, refresh: async () => {}, accept: () => {} }) };
      if (name.includes("ai/aiOverlayHistory")) return load("ai/aiOverlayHistory.ts");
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
      if (name.includes("useAnnotationWorkspace")) return load("pages/annotation/useAnnotationWorkspace.ts");
      if (name.includes("useLabels")) return load("pages/annotation/useLabels.ts");
      if (name.includes("useAnnotationStatus")) return load("pages/annotation/useAnnotationStatus.ts");
      if (name.includes("useLease")) return load("pages/annotation/useLease.ts");
      if (name.includes("usePreviewIndex")) return load("pages/annotation/usePreviewIndex.ts");
      if (name.includes("useReviewQueue")) return load("pages/annotation/useReviewQueue.ts");
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(output, {
      AbortController,
      performance: { now: () => Date.now() },
      document: { visibilityState: "visible", addEventListener() {}, removeEventListener() {} },
      module, exports: module.exports, require: req, window: win, Date, console,
      TextEncoder, ResizeObserver: class { observe() {} disconnect() {} },
      requestAnimationFrame: () => 1, cancelAnimationFrame() {},
      crypto: require("node:crypto").webcrypto,
      setInterval: win.setInterval, clearInterval: win.clearInterval,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };

  const api = {
    getAnnotationStatus: async () => ({ enabled: true, can_edit: true, preparation: { state: "READY", index_blob_id: "index" } }),
    listAnnotationLabels: async () => ({ labels: [], revision: 0 }),
    getAnnotationPreviewIndex: async () => ({ episodes: [{ episode_index: 0, frame_count: 2, duration_us: 1000, cameras: {}, frame_timestamps_us: [0, 1000] }] }),
    getAnnotationEpisode: async () => ({ events: [], episode: null, published_version: 0, lease: {} }),
    findQcPackage: async () => null,
    claimAnnotation: async () => {
      nClaims += 1;
      return {
        lease_token: "lease", expires_at: new Date(Date.now() + 90000).toISOString(),
        draft_revision: 0, episode_published_version: 0, draft: [],
        episode: { outcome: "success" },
      };
    },
    saveAnnotationDraft: async () => { nPuts += 1; return dSave.p; },
    submitAnnotation: async () => { nSubmits += 1; return dSubmit.p; },
    recordAnnotationReview: async () => { throw new Error("提交锁期间不得记录审核"); },
    releaseAnnotation: async () => {},
  };

  const Page = load("pages/Annotation.tsx").AnnotationPage;

  const render = () => {
    runtime.active.cursor = 0;
    runtime.dirty = false;
    const tree = Page({ api, packageId: "package", version: 1, episode: 0, onBack() {}, onEpisodeChange() {} });
    const queue = runtime.effects;
    runtime.effects = [];
    queue.forEach((fn) => fn());
    return tree;
  };
  const settleAll = async () => {
    for (let i = 0; i < 40; i += 1) { await Promise.resolve(); if (runtime.dirty) page = render(); }
    return page;
  };
  const nodes = (node, out = []) => {
    if (!node) return out;
    if (Array.isArray(node)) { node.forEach((x) => nodes(x, out)); return out; }
    if (typeof node === "object") { out.push(node); nodes(node.props?.children, out); }
    return out;
  };
  const buttonByText = (tree, strText) => {
    const found = nodes(tree).find((x) => x.type === "button" && x.props.children === strText);
    assert.ok(found, `未找到按钮「${strText}」`);
    return found;
  };
  const findByName = (tree, strName) =>
    nodes(tree).find((x) => typeof x.type === "function" && x.type.name === strName) ??
    nodes(tree).find((x) => x.type === strName) ?? null;

  let page = render();
  await settleAll();
  // 进入工作台即自动领取编辑权（无需手动点击）。
  await settleAll();
  page = render();
  check(nClaims === 1, "已自动领取编辑权");

  // 基线：未提交时可编辑。
  let timeline = findByName(page, "EventTimeline");
  assert.ok(timeline, "应渲染 EventTimeline");
  timeline.props.onEventsChange(evt("e1", "first"));
  await settleAll();
  page = render();
  timeline = findByName(page, "EventTimeline");
  check(timeline.props.events.length === 1, "基线：普通编辑生效（事件数 1）");

  // 提交：先打开发布审核单，再在同一 tick 连点两次确认，锁必须只放行一次。
  buttonByText(page, "提交质检").props.onClick();
  await settleAll();
  const submitBtn = buttonByText(page, "确认提交质检");
  submitBtn.props.onClick();
  submitBtn.props.onClick(); // 同一事件循环内的第二次提交，必须被同步锁拒绝
  // 同一 tick 内的编辑请求也必须被同步锁拒绝（此前 state 更新尚未生效）。
  timeline.props.onEventsChange(evt("e2", "same-tick"));
  await settleAll();
  check(nSubmits === 0, "提交仍停在 flush，尚未调用 submit（等待草稿确认）");

  // flush 在途（PUT #1 未返回）：编辑入口全部被拒。
  const form = findByName(page, "EpisodeResultForm");
  assert.ok(form, "应渲染 EpisodeResultForm");
  form.props.onChange({ outcome: "failure", failures: [{ reason: "slip" }] });
  const undoBtn = buttonByText(page, "撤销");
  undoBtn.props.onClick();
  const delBtn = buttonByText(page, "删除");
  delBtn.props.onClick();
  // 删除快捷键同样经 keydown effect（applyEvents 复检锁）。
  const fnKey = listeners.get("keydown");
  fnKey({ key: "Delete", target: null, preventDefault() {} });
  await settleAll();
  page = render();

  timeline = findByName(page, "EventTimeline");
  check(timeline.props.events.length === 1, "提交锁生效：applyEvents/删除/快捷键均被拒（事件数仍 1）");
  check(timeline.props.events[0].note === "first", "提交锁生效：同 tick 新编辑被拒（仍是首条）");
  const form2 = findByName(page, "EpisodeResultForm");
  check(form2.props.record.outcome === "success", "提交锁生效：updateEpisode 被拒（结果仍为 success）");
  check(nPuts === 1, "flush 期间只发起一次 PUT（重复提交未产生并发保存）");

  // 放行草稿保存 → flush 收敛并调用 submit（在途）。
  dSave.resolve({ draft_revision: 1, saved_at: "T1" });
  await settleAll();
  check(nSubmits === 1, "草稿确认后调用一次 submit");
  page = render();
  timeline = findByName(page, "EventTimeline");
  timeline.props.onEventsChange(evt("e3", "during-submit"));
  await settleAll();
  page = render();
  timeline = findByName(page, "EventTimeline");
  check(timeline.props.events.length === 1, "submit 在途时编辑仍被拒（事件数仍 1）");
  check(nSubmits === 1, "submit 在途时重复提交被拒");

  // 发布成功：清租约、进入发布态、锁释放。
  dSubmit.resolve({ version: 2 });
  await settleAll();
  page = render();
  const strTree = JSON.stringify(nodes(page).filter((x) => x.type === "p").map((x) => x.props.children));
  check(strTree.includes("已发布"), "发布成功后进入已发布态并提示版本");
  check(saver.hasPending === false, "发布后无未保存草稿");
}

// ============================================================================
// 场景 C：导航冻结真正拦住编辑；提交在途时守卫先等提交
// ============================================================================
async function runFreezeAndLeaveScenario() {
  console.log("导航冻结拦截编辑、冻结不拦保存、提交在途守卫先等提交");
  const { React, runtime } = createHooks();
  const cache = new Map();
  let saver = null;
  let nPuts = 0;
  let nSubmits = 0;
  let nReleases = 0;
  let nSaveRev = 0;
  // 可选：把草稿保存挂起，用于制造"导航事务等待保存"的窗口。
  let optHoldSave = null;
  const dSubmit = makeDeferred();
  const timers = new Map();
  let nTimer = 0;
  const listeners = new Map();
  const win = {
    setTimeout(fn) { const id = ++nTimer; timers.set(id, fn); return id; },
    clearTimeout(id) { timers.delete(id); },
    setInterval: () => 9000, clearInterval() {},
    addEventListener(k, fn) { listeners.set(k, fn); },
    removeEventListener(k) { listeners.delete(k); },
    confirm() { return true; },
  };
  class SpApiError extends Error {
    constructor(status, code) { super(code); this.status = status; this.code = code; }
  }
  const session = { current_project_id: "project", user: { username: "anna", display_name: "Anna" } };
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const output = compile(strFile);
    const module = { exports: {} };
    const req = (name) => {
      if (name === "react") return React;
      if (name === "react/jsx-runtime") return jsx;
      if (name.includes("transfers/filesystem")) return { supportsDirectoryDownload: () => false, supportsFileDownload: () => false };
      if (name.includes("components/useModalA11y")) return { useModalA11y: () => {} };
      if (name.includes("auth/permissions")) return { canDo: () => true, kPermissionLabels: {} };
      if (name.includes("components/ConfirmDialog")) return { useConfirmAction: () => ({ elConfirm: null, request: async () => false }) };
      if (name.includes("api/client")) return { SpApiError };
      if (name.includes("auth/AuthProvider")) return { useAuth: () => ({ session }) };
      if (name.includes("useDraftAutosave")) {
        const mod = load("annotation/useDraftAutosave.ts");
        return { useDraftAutosave: (...args) => (saver = mod.useDraftAutosave(...args)) };
      }
      if (name.includes("navGuard")) return load("annotation/navGuard.ts");
      if (name.includes("useNavGuardState")) return load("annotation/useNavGuardState.ts");
      if (name.includes("/model")) return load("annotation/model.ts");
      if (name.includes("CameraGrid")) {
        return { CameraGrid: (props) => ({ type: "CameraGrid", props }) };
      }
      if (name.includes("EventTimeline")) {
        const mod = load("annotation/EventTimeline.tsx");
        return { EventTimeline: mod.EventTimeline, firstActiveLabelId: mod.firstActiveLabelId };
      }
      if (name.includes("QcPanel")) return { QcPanel: (props) => ({ type: "QcPanel", props }) };
      if (name.includes("AnnotationForms")) return load("annotation/AnnotationForms.tsx");
      if (name.includes("/playhead")) return load("annotation/playhead.ts");
      if (name.includes("useInlineConfirmation")) return load("annotation/useInlineConfirmation.ts");
      // usePopoverA11y 是真实模块：加载真实实现，否则兜底 Proxy 把 hook 名变成字符串。
      if (name.includes("usePopoverA11y")) return load("components/usePopoverA11y.ts");
      if (name.includes("PlaybackViews")) return {
        PlaybackCameras: function CameraGrid(props) { return { type: "CameraGrid", props }; },
        PlaybackTimeline: function EventTimeline(props) { return { type: "EventTimeline", props }; },
      };
      if (name.includes("useQualityFlow")) return { useQualityFlow: () => ({ bEnabled: false, jsFlow: null, refresh: async () => {}, accept: () => {} }) };
      if (name.includes("ai/aiOverlayHistory")) return load("ai/aiOverlayHistory.ts");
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
      if (name.includes("useAnnotationWorkspace")) return load("pages/annotation/useAnnotationWorkspace.ts");
      if (name.includes("useLabels")) return load("pages/annotation/useLabels.ts");
      if (name.includes("useAnnotationStatus")) return load("pages/annotation/useAnnotationStatus.ts");
      if (name.includes("useLease")) return load("pages/annotation/useLease.ts");
      if (name.includes("usePreviewIndex")) return load("pages/annotation/usePreviewIndex.ts");
      if (name.includes("useReviewQueue")) return load("pages/annotation/useReviewQueue.ts");
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(output, {
      AbortController,
      performance: { now: () => Date.now() },
      document: { visibilityState: "visible", addEventListener() {}, removeEventListener() {} },
      module, exports: module.exports, require: req, window: win, Date, console,
      TextEncoder, ResizeObserver: class { observe() {} disconnect() {} },
      requestAnimationFrame: () => 1, cancelAnimationFrame() {},
      crypto: require("node:crypto").webcrypto,
      setInterval: win.setInterval, clearInterval: win.clearInterval,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };

  const api = {
    getAnnotationStatus: async () => ({ enabled: true, can_edit: true, preparation: { state: "READY", index_blob_id: "index" } }),
    listAnnotationLabels: async () => ({ labels: [], revision: 0 }),
    getAnnotationPreviewIndex: async () => ({ episodes: [{ episode_index: 0, frame_count: 2, duration_us: 1000, cameras: {}, frame_timestamps_us: [0, 1000] }] }),
    getAnnotationEpisode: async () => ({ events: [], episode: null, published_version: 0, lease: {} }),
    findQcPackage: async () => null,
    claimAnnotation: async () => {
      return {
        lease_token: "lease", expires_at: new Date(Date.now() + 90000).toISOString(),
        draft_revision: 0, episode_published_version: 0, draft: [],
        episode: { outcome: "success" },
      };
    },
    saveAnnotationDraft: async () => {
      nPuts += 1;
      if (optHoldSave !== null) return optHoldSave.p;
      nSaveRev += 1;
      return { draft_revision: nSaveRev, saved_at: "T" };
    },
    submitAnnotation: async () => { nSubmits += 1; return dSubmit.p; },
    recordAnnotationReview: async () => { throw new Error("冻结期间不得记录审核"); },
    releaseAnnotation: async () => { nReleases += 1; },
  };

  const Page = load("pages/Annotation.tsx").AnnotationPage;
  const nav = load("annotation/navGuard.ts");

  const render = () => {
    runtime.active.cursor = 0;
    runtime.dirty = false;
    const tree = Page({ api, packageId: "package", version: 1, episode: 0, onBack() {}, onEpisodeChange() {} });
    const queue = runtime.effects;
    runtime.effects = [];
    queue.forEach((fn) => fn());
    return tree;
  };
  const settleAll = async () => {
    for (let i = 0; i < 40; i += 1) { await Promise.resolve(); if (runtime.dirty) page = render(); }
    return page;
  };
  const nodes = (node, out = []) => {
    if (!node) return out;
    if (Array.isArray(node)) { node.forEach((x) => nodes(x, out)); return out; }
    if (typeof node === "object") { out.push(node); nodes(node.props?.children, out); }
    return out;
  };
  const buttonByText = (tree, strText) => {
    const found = nodes(tree).find((x) => x.type === "button" && x.props.children === strText);
    assert.ok(found, `未找到按钮「${strText}」`);
    return found;
  };
  const findByName = (tree, strName) =>
    nodes(tree).find((x) => typeof x.type === "function" && x.type.name === strName) ??
    nodes(tree).find((x) => x.type === strName) ?? null;
  const timelineOf = (tree) => findByName(tree, "EventTimeline");

  let page = render();
  await settleAll();
  // 自动领取编辑权（无需点击按钮）。
  await settleAll();
  page = render();
  check(nav.hasNavigationGuard() === true, "工作台已注册导航守卫");

  // 基线编辑（pending 留在内存，防抖计时器被桩吞掉，未触发 PUT）。
  timelineOf(page).props.onEventsChange(evt("e1", "first"));
  await settleAll();
  page = render();
  check(timelineOf(page).props.events.length === 1, "基线编辑生效");
  check(nPuts === 0, "基线仅置脏，未触发保存");

  // ---- 显式冻结（提交在途等价来源）在**同一 tick** 拦下所有修改入口 ----
  const releaseFreeze = nav.lockEditingFrozen();
  check(nav.isEditingFrozen() === true, "lockEditingFrozen 后 isEditingFrozen 为真");
  // 注意：以下调用不 await，处于同一 tick，此时 React state 尚未反映冻结。
  timelineOf(page).props.onEventsChange(evt("e2", "frozen-same-tick"));
  buttonByText(page, "撤销").props.onClick();
  buttonByText(page, "删除").props.onClick();
  findByName(page, "EpisodeResultForm").props.onChange({ outcome: "failure", failures: [{ reason: "slip" }] });
  listeners.get("keydown")({ key: "Delete", target: null, preventDefault() {} });
  listeners.get("keydown")({ key: "z", metaKey: true, target: null, preventDefault() {} });
  await settleAll();
  page = render();
  check(timelineOf(page).props.events.length === 1 &&
        timelineOf(page).props.events[0].note === "first",
        "冻结同一 tick 内 applyEvents/删除/快捷键撤销删除均被拦（事件仍 1 条）");
  check(findByName(page, "EpisodeResultForm").props.record.outcome === "success",
        "冻结同一 tick 内 updateEpisode 被拦（结果仍 success）");
  check(nPuts === 0, "冻结期间未产生任何新保存（pending 未被改动）");

  // ---- 冻结只拦"新增编辑"，不拦守卫 flush 保存已有 pending ----
  const nRev = await saver.flush();
  await settleAll();
  check(nPuts >= 1, "冻结期间 flush 仍能把已有 pending 保存（冻结不拦保存）");
  check(saver.hasPending === false, "flush 后 pending 清空");
  check(nRev >= 1, "flush 返回修订号");
  check(nav.isEditingFrozen() === true, "flush 不改变冻结状态（由事务/锁控制）");

  // ---- 解冻后编辑恢复 ----
  releaseFreeze();
  check(nav.isEditingFrozen() === false, "解冻后 isEditingFrozen 为假");
  await settleAll();
  page = render();
  timelineOf(page).props.onEventsChange(evt("e3", "after-unfreeze"));
  await settleAll();
  page = render();
  check(timelineOf(page).props.events.length === 1 &&
        timelineOf(page).props.events[0].note === "after-unfreeze",
        "解冻后编辑恢复（新事件写入）");

  // ---- 真实导航事务在途 → 冻结，且不拦守卫自身的 flush ----
  optHoldSave = makeDeferred();
  const pTx = nav.runNavigationTransaction(() => {});
  check(nav.isNavigationTransition() === true, "导航事务在途 → isNavigationTransition 为真");
  await Promise.resolve();
  await Promise.resolve();
  page = render();
  timelineOf(page).props.onEventsChange(evt("e4", "during-nav"));
  await settleAll();
  page = render();
  check(timelineOf(page).props.events.length === 1 &&
        timelineOf(page).props.events[0].note === "after-unfreeze",
        "导航事务在途编辑被拦（事件未被改动）");
  check(nPuts >= 2, "导航事务已通过守卫发起保存（等待保存窗口内冻结编辑）");
  optHoldSave.resolve({ draft_revision: 77, saved_at: "T" });
  await settleAll();
  const bTx = await pTx;
  check(bTx === true, "保存完成后导航事务放行");
  check(nav.isNavigationTransition() === false, "事务结束后解冻");
  optHoldSave = null;

  // ---- 提交在途时导航守卫先等提交结束，不提前离开/释放租约 ----
  page = render();
  buttonByText(page, "提交质检").props.onClick();
  await settleAll();
  buttonByText(page, "确认提交质检").props.onClick();
  await settleAll();
  check(nSubmits === 1, "提交已发起并停在服务端响应（dSubmit 未决）");

  let bLeaveAction = false;
  const pNav = nav.runNavigationTransaction(() => { bLeaveAction = true; });
  await settleAll();
  check(bLeaveAction === false, "提交在途时导航动作未执行（守卫先等提交结束）");
  const nReleasesBefore = nReleases;
  await settleAll();
  check(nReleases === nReleasesBefore, "提交完成前不得释放租约");

  dSubmit.resolve({ version: 5 });
  await settleAll();
  const bNavAllowed = await pNav;
  check(bNavAllowed === true && bLeaveAction === true, "提交完成后守卫放行动作执行");
  check(nSubmits === 1, "等待的是已在进行的那次提交，未触发新提交");
  check(nReleases >= 1, "放行离开后租约释放");
}

await runSaverScenarios();
await runSubmitLockScenario();
await runFreezeAndLeaveScenario();

if (nFailed > 0) {
  console.error(`\n标注提交锁与草稿收敛测试：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\n标注提交锁与草稿收敛测试全部通过");
