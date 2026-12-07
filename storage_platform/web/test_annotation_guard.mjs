// 标注工作台两处前端修复的行为契约（真实组件源码 + 无浏览器生命周期桩）。
//
// 草稿冲突（409 draft_conflict）后仍保留着本地未保存编辑（pending）。用户
// 按提示重新领取时，旧实现直接 saver.reset() 清掉 pending 并用服务端旧草稿覆盖页面——
// 既不保存也不确认，静默丢弃。修复要求在 doClaim 里对 pending 先做 内联确认条：
// 取消则保留编辑与失败标记，确认才丢弃。
//
// 连接设置保存按钮直接切换 API 端点，端点变化触发会话恢复并卸载工作台，自动保存
// 计时器随之取消，未保存草稿既不保存也不提示就被丢弃。修复要求切换端点前先过
// requestNavigation()（与"退出登录"同类出口）。
//
// 做法（与 smoke_annotation_guard.mjs 的桩不同，这里不启浏览器）：用 tsc 把真实
// .tsx 源码转成 CommonJS，配一套最小 React hooks 运行时 + 契约桩，驱动真实组件的
// 生命周期与事件回调，只断言对外可观察行为（pending 是否保留、可见 episode、PUT 次数、
// confirm 次数、端点是否变化、工作台是否卸载）。运行：node web/test_annotation_guard.mjs

import { strict as assert } from "node:assert";
import { createRequire } from "node:module";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readFileSync, readdirSync, statSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import vm from "node:vm";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const require = createRequire(import.meta.url);
const ts = require("typescript");

// 把真实 .ts/.tsx 源码转成可在 vm 里跑的 CommonJS（jsx: react-jsx）。
const compile = (strFile, strExtra = "") => {
  const strSource = readFileSync(join(kRoot, "src", strFile), "utf8") + strExtra;
  return ts.transpileModule(strSource, {
    compilerOptions: {
      module: ts.ModuleKind.CommonJS,
      target: ts.ScriptTarget.ES2022,
      jsx: ts.JsxEmit.ReactJSX,
    },
  }).outputText;
};

// 递归定位 tsc 只编译单个文件时的产物（组合测试里平铺，但保留层级时也能找到）。
const findModule = (strDir, strName) => {
  for (const strEntry of readdirSync(strDir)) {
    const strPath = join(strDir, strEntry);
    if (statSync(strPath).isDirectory()) {
      const strFound = findModule(strPath, strName);
      if (strFound !== null) return strFound;
    } else if (strEntry === strName) {
      return strPath;
    }
  }
  return null;
};

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`FAIL ${strWhat}`); }
};

// ---- 最小 React 运行时（useState/useRef/useMemo/useCallback/useEffect）----
// hooks 绑定到"当前帧"（一个 { slots, cursor } 对象），使同一套运行时既能驱动单个
// 组件（render 时换新帧），也能驱动 App/AuthProvider/Shell/Page 多组件树（每个组件
// 名一个持久帧）。effect 回调统一推入共享队列，由调用方在 render 后冲刷。
function createHooks() {
  const runtime = { active: { slots: [], cursor: 0 }, effects: [], dirty: false };
  const same = (a, b) =>
    a && b && a.length === b.length && a.every((v, i) => Object.is(v, b[i]));
  const React = {
    createContext(initial) {
      const ctx = { value: initial };
      ctx.Provider = (props) => { ctx.value = props.value; return props.children; };
      return ctx;
    },
    useContext(ctx) { return ctx.value; },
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
    // 懒加载路由（P1-10）的桩：真实 React 里 lazy 返回"渲染时才会拉模块"的组件对象；
    // 本桩在求值期同步解析，默认永不渲染。需要断言真实页面的场景（场景 B）会在加载
    // App.tsx 之前把 React.lazy 覆写成"直接返回已加载的页面组件"。
    lazy: () => () => null,
    Suspense: (props) => props.children,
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

const jsx = { jsx: (type, props) => ({ type, props }), jsxs: (type, props) => ({ type, props }), Fragment: "fragment" };

const nodes = (node, out = []) => {
  if (!node) return out;
  if (Array.isArray(node)) { node.forEach((x) => nodes(x, out)); return out; }
  if (typeof node === "object") { out.push(node); nodes(node.props?.children, out); }
  return out;
};
// 元素的可访问名称：递归收集字符串 children，跳过 .visually-hidden 之类的视觉隐藏片段
// 不影响 accname 的计算——这里只做"按钮叫这个名字"的匹配，不需要按 CSS 判断可见性。
const accessibleText = (node) => {
  if (node === null || node === undefined || node === false) return "";
  if (typeof node === "string" || typeof node === "number") return String(node);
  if (Array.isArray(node)) return node.map(accessibleText).join("");
  if (typeof node === "object") return accessibleText(node.props?.children);
  return "";
};
const buttonByText = (tree, strText) => {
  const found = nodes(tree).find(
    (x) => x.type === "button" && accessibleText(x.props.children) === strText,
  );
  assert.ok(found, `未找到按钮「${strText}」`);
  return found;
};
const findByName = (tree, strName) =>
  nodes(tree).find((x) => typeof x.type === "function" && x.type.name === strName) ?? null;

// ============================================================================
// 场景 A：409 冲突后重新领取必须确认；取消则保留未保存编辑
// ============================================================================
async function runReclaimScenario(strReadRace = null) {
  console.log("409 冲突后重新领取前必须确认，取消则保留未保存编辑");
  const { React, runtime } = createHooks();
  const cache = new Map();
  let saver = null;
  let nPuts = 0;
  let nClaims = 0;
  let nConfirms = 0;
  let bConfirmResult = false; // 默认取消
  let resolveRead = null;
  let resolveClaim = null;
  const listeners = new Map();
  const win = {
    setTimeout: () => 1, clearTimeout() {}, setInterval: () => 2, clearInterval() {},
    addEventListener(k, fn) { listeners.set(k, fn); }, removeEventListener(k) { listeners.delete(k); },
    confirm() { nConfirms += 1; return bConfirmResult; },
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
      // createPortal 在这个无 DOM 的测试里退化为直接渲染子树。
      if (name === "react-dom") return { createPortal: (el) => el };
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
      if (name.includes("CameraGrid")) return { CameraGrid: (props) => ({ type: "CameraGrid", props }) };
      if (name.includes("EventTimeline")) {
        const mod = load("annotation/EventTimeline.tsx");
        return { EventTimeline: mod.EventTimeline, firstActiveLabelId: mod.firstActiveLabelId };
      }
      if (name.includes("QcPanel")) return { QcPanel: (props) => ({ type: "QcPanel", props }) };
      if (name.includes("AnnotationForms")) return load("annotation/AnnotationForms.tsx");
      if (name.includes("/playhead")) return load("annotation/playhead.ts");
      if (name.includes("useInlineConfirmation")) return load("annotation/useInlineConfirmation.ts");
      // usePopoverA11y 是真实模块：加载真实实现，否则兜底 Proxy 会把 hook 名变成字符串，
      // 组件调用时得到 "usePopoverA11y is not a function"。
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
      TextEncoder, crypto: require("node:crypto").webcrypto,
      setInterval: win.setInterval, clearInterval: win.clearInterval,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  const api = {
    getAnnotationStatus: async () => ({ enabled: true, can_edit: true, preparation: { state: "READY", index_blob_id: "index" } }),
    listAnnotationLabels: async () => ({ labels: [], revision: 0 }),
    getAnnotationPreviewIndex: async () => ({ episodes: [{ episode_index: 0, frame_count: 2, duration_us: 1000, cameras: {}, frame_timestamps_us: [0, 1000] }] }),
    getAnnotationEpisode: async () => strReadRace
      ? new Promise((resolve) => { resolveRead = resolve; })
      : ({ events: [], episode: null, published_version: 0, lease: {} }),
    findQcPackage: async () => null,
    claimAnnotation: async () => {
      nClaims += 1;
      if (strReadRace) return new Promise((resolve) => { resolveClaim = resolve; });
      return { lease_token: "lease" + nClaims, expires_at: new Date(Date.now() + 90000).toISOString(), draft_revision: nClaims - 1, episode_published_version: 0, draft: [], episode: null };
    },
    // 草稿保存恒 409：制造冲突路径。
    saveAnnotationDraft: async () => { nPuts += 1; throw new SpApiError(409, "draft_conflict"); },
    releaseAnnotation: async () => {},
  };
  const Page = load("pages/Annotation.tsx").AnnotationPage;
  const nav = load("annotation/navGuard.ts");

  const render = () => {
    runtime.active = { slots: runtime.active.slots, cursor: 0 };
    runtime.dirty = false;
    const tree = Page({ api, packageId: "package", version: 1, episode: 0, onBack() {}, onEpisodeChange() {} });
    const queue = runtime.effects;
    runtime.effects = [];
    queue.forEach((fn) => fn());
    return tree;
  };
  const settle = async () => {
    for (let i = 0; i < 25; i += 1) { await Promise.resolve(); if (runtime.dirty) page = render(); }
    return page;
  };

  let page = render();
  await settle();
  // 进入工作台即自动领取编辑权（不再要求先点“领取编辑权”）。
  check(nClaims === 1, "进入工作台自动领取编辑权");
  if (strReadRace) {
    assert.ok(resolveRead && resolveClaim, "只读读取与自动领取同时在途");
    const published = { events: [], episode: null, published_version: 0, lease: {} };
    const draft = [{ event_id: "claimed-event", kind: "interval", label_id: "L1", start_us: 0, end_us: 1000 }];
    const claim = { lease_token: "race-lease", expires_at: new Date(Date.now() + 90000).toISOString(),
      draft_revision: 2, episode_published_version: 0, draft,
      episode: { outcome: "success", instruction: { text: "CLAIMED DRAFT", lang: "zh", source: "annotator" } } };
    // 暂不重渲染：复现 claim 已回写、React 尚未执行只读 effect 清理的窗口。
    const first = strReadRace === "claim-first" ? () => resolveClaim(claim) : () => resolveRead(published);
    const last = strReadRace === "claim-first" ? () => resolveRead(published) : () => resolveClaim(claim);
    first();
    for (let i = 0; i < 8; i += 1) await Promise.resolve();
    last();
    for (let i = 0; i < 8; i += 1) await Promise.resolve();
    page = render();
    await settle();
    const timeline = findByName(page, "EventTimeline");
    check(timeline?.props.events?.[0]?.event_id === "claimed-event",
      `${strReadRace}：旧只读响应不得覆盖领取后的草稿事件`);
    check(findByName(page, "EpisodeResultForm")?.props.record?.instruction?.text === "CLAIMED DRAFT",
      `${strReadRace}：旧只读响应不得覆盖领取后的 episode 草稿`);
    return;
  }
  await settle();
  page = render();
  const form = findByName(page, "EpisodeResultForm");
  assert.ok(form, "领取后应渲染 EpisodeResultForm");
  form.props.onChange({ outcome: "success", instruction: { text: "UNSAVED LOCAL", lang: "zh", source: "annotator" } });
  await settle();
  page = render();

  // 触发一次保存（防抖 800ms 被桩 setTimeout 吞掉，改为直接 flush 触发 409）。
  let bFlushThrew = false;
  await nav.decideLeave(() => saver.flush(), () => false).then(() => {}, () => { bFlushThrew = true; });
  await settle();
  page = render();
  check(nPuts >= 1, "冲突路径确实发起过草稿 PUT");
  check(saver.hasPending === true, "409 后 pending 仍为真（未保存编辑被保留）");

  // 取消离开：留在原地，pending 不变。
  const pendingLeave = nav.requestNavigation();
  await settle();
  page = render();
  buttonByText(page, "保留草稿").props.onClick();
  const bLeave = await pendingLeave;
  page = render();
  check(bLeave === false, "冲突未确认时离开守卫必须拒绝（不静默丢弃）");
  check(saver.hasPending === true, "取消离开后 pending 仍为真");

  // 重新领取（confirm 返回 false = 取消）：必须保留编辑、不得清空 pending、不得覆盖页面。
  bConfirmResult = false;
  const before = { pending: saver.hasPending, puts: nPuts, claims: nClaims };
  buttonByText(page, "领取编辑权").props.onClick();
  await settle();
  page = render();
  check(nodes(page).some((x) => x.props?.role === "alertdialog"), "重新领取前必须显示内联确认");
  buttonByText(page, "保留草稿").props.onClick();
  await settle();
  page = render();
  check(saver.hasPending === before.pending && saver.hasPending === true,
        "取消重新领取后 pending 仍为真（未保存编辑保留）");
  check(nClaims === before.claims, "取消重新领取不得调用 claim 接口（未轮换令牌）");
  // 页面可见的本地编辑必须仍在（不得被服务端旧草稿覆盖）。
  const formAfterCancel = findByName(page, "EpisodeResultForm");
  const visibleRecord = formAfterCancel?.props?.record ?? null;
  check(visibleRecord?.instruction?.text === "UNSAVED LOCAL",
        "取消重新领取后页面仍显示本地未保存编辑（未被服务端旧草稿覆盖）");

  // 再次重新领取（confirm 返回 true = 放弃）：允许清空。
  bConfirmResult = true;
  buttonByText(page, "领取编辑权").props.onClick();
  await settle();
  page = render();
  buttonByText(page, "放弃修改并继续").props.onClick();
  await settle();
  page = render();
  check(nClaims === before.claims + 1, "确认放弃后重新领取才真正调用 claim");
  check(saver.hasPending === false, "确认放弃后 pending 被清空（重新领取完成）");
}

// 在渲染树里递归查找含指定文本的节点（EpisodeResultForm 记录字段）。
function findByText(node, strText, out = []) {
  if (!node) return null;
  if (typeof node === "string") return node.includes(strText) ? {} : null;
  if (Array.isArray(node)) {
    for (const child of node) { const hit = findByText(child, strText); if (hit) return hit; }
    return null;
  }
  if (typeof node === "object") return findByText(node.props?.children, strText);
  return null;
}

// ============================================================================
// 场景 B：连接设置保存端点必须过导航守卫
// ============================================================================
async function runEndpointScenario() {
  console.log("P2：连接设置切换端点前必须过导航守卫（有未保存草稿时拒绝切换）");
  const { React, runtime } = createHooks();
  const crypto = require("node:crypto").webcrypto;
  const cache = new Map();
  let saver = null;
  let nPuts = 0;
  let nConfirms = 0;
  let bConfirmResult = true;
  let nSessionRestores = 0;
  let nEndpointChanges = 0;
  const timers = new Map();
  let nTimer = 0;
  const win = {
    location: { hash: `#/annotation/${"a".repeat(32)}/1/0`, pathname: "/", search: "" },
    history: { replaceState() {} },
    setTimeout(fn) { const id = ++nTimer; timers.set(id, fn); return id; },
    clearTimeout(id) { timers.delete(id); },
    setInterval: () => 1000, clearInterval() {},
    addEventListener() {}, removeEventListener() {},
    confirm() { nConfirms += 1; return bConfirmResult; },
  };
  class SpApiError extends Error { constructor(status, code) { super(code); this.status = status; this.code = code; } }
  const session = { current_project_id: "project", csrf_token: "csrf", projects: [{ project_id: "project", name: "P", can_write: true }], user: { id: "anna", username: "anna", display_name: "Anna" } };
  const api = {
    getAnnotationStatus: async () => ({ enabled: true, can_edit: true, preparation: { state: "READY", index_blob_id: "index" } }),
    listAnnotationLabels: async () => ({ labels: [], revision: 0 }),
    getAnnotationPreviewIndex: async () => ({ episodes: [{ episode_index: 0, frame_count: 2, duration_us: 1000, cameras: {}, frame_timestamps_us: [0, 1000] }] }),
    getAnnotationEpisode: async () => ({ events: [], episode: null, published_version: 0, lease: {} }),
    findQcPackage: async () => null,
    claimAnnotation: async () => ({ lease_token: "lease", expires_at: new Date(Date.now() + 90000).toISOString(), draft_revision: 0, episode_published_version: 0, draft: [], episode: null }),
    saveAnnotationDraft: async () => { nPuts += 1; throw new SpApiError(409, "draft_conflict"); },
    releaseAnnotation: async () => {},
  };
  class AuthClient {
    constructor(endpoint) { this.endpoint = endpoint; }
    loadSession() { nSessionRestores += 1; return Promise.resolve(session); }
  }
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const output = compile(strFile, strFile === "App.tsx" ? "\nexport { Shell };\n" : "");
    const module = { exports: {} };
    const req = (name) => {
      if (name === "react") return React;
      if (name === "react/jsx-runtime") return jsx;
      // createPortal 在这个无 DOM 的测试里退化为直接渲染子树。
      if (name === "react-dom") return { createPortal: (el) => el };
      if (name.includes("transfers/filesystem")) return { supportsDirectoryDownload: () => false, supportsFileDownload: () => false };
      if (name.includes("components/useModalA11y")) return { useModalA11y: () => {} };
      if (name.includes("auth/permissions")) return { canDo: () => true, kPermissionLabels: {} };
      if (name.includes("components/ConfirmDialog")) return { useConfirmAction: () => ({ elConfirm: null, request: async () => false }) };
      if (name.includes("api/client")) return { SpApiError, ApiClient: class { constructor() { return api; } } };
      if (name === "./client" && strFile === "auth/AuthProvider.tsx") return { AuthClient };
      if (name.includes("auth/AuthProvider")) return load("auth/AuthProvider.tsx");
      if (name.includes("state/settings")) return { loadEndpoint: () => "", saveEndpoint() {} };
      // P2-10：Shell 用纯函数判断"切换端点是否有在途传输"，桩里加载真实实现，
      // 否则未知模块的 Proxy 会把函数调用变成字符串调用。
      if (name.includes("transfers/switchGuard")) return load("transfers/switchGuard.ts");
      if (name.includes("useDraftAutosave")) {
        const mod = load("annotation/useDraftAutosave.ts");
        return { useDraftAutosave: (...a) => (saver = mod.useDraftAutosave(...a)) };
      }
      if (name.includes("navGuard")) return load("annotation/navGuard.ts");
      if (name.includes("useNavGuardState")) return load("annotation/useNavGuardState.ts");
      if (name.includes("annotation/model")) return load("annotation/model.ts");
      if (name.includes("AnnotationForms")) return load("annotation/AnnotationForms.tsx");
      if (name.includes("/playhead")) return load("annotation/playhead.ts");
      if (name.includes("useInlineConfirmation")) return load("annotation/useInlineConfirmation.ts");
      // usePopoverA11y 是真实模块：加载真实实现，否则兜底 Proxy 会把 hook 名变成字符串，
      // 组件调用时得到 "usePopoverA11y is not a function"。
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
      if (name.includes("pages/Annotation")) return load("pages/Annotation.tsx");
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(output, {
      AbortController,
      performance: { now: () => Date.now() },
      document: { visibilityState: "visible", addEventListener() {}, removeEventListener() {} },
      module, exports: module.exports, require: req, window: win,
      localStorage: { getItem: () => null, setItem() {} }, Date, console, TextEncoder, crypto,
      setInterval: win.setInterval, clearInterval: win.clearInterval,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  // P1-10：App.tsx 里标注页改为 React.lazy 按需加载。桩没有渲染器去执行 import()，
  // 唯一的懒加载路由就是标注页，直接解析成真实组件，后续断言仍能按组件同一性找到它。
  React.lazy = () => load("pages/Annotation.tsx").AnnotationPage;
  const { App, Shell } = load("App.tsx");
  const { AuthProvider } = load("auth/AuthProvider.tsx");
  const { AnnotationPage } = load("pages/Annotation.tsx");
  const nav = load("annotation/navGuard.ts");

  const fibers = new Map();
  let effectQueue = [];
  const renderFiber = (name, component, props) => {
    let f = fibers.get(name);
    if (!f) { f = { slots: [], cursor: 0 }; fibers.set(name, f); }
    runtime.active = f;
    f.cursor = 0;
    return component(props);
  };
  const unmount = (name) => {
    const f = fibers.get(name);
    if (f) { for (const slot of f.slots) slot?.cleanup?.(); fibers.delete(name); }
  };
  let shellTree = null;
  let pageTree = null;
  const renderApp = () => {
    effectQueue = [];
    // 单次运行时里 effects 队列由 useDraftAutosave 等共享；这里在每轮 render 前清空，
    // 由 render 完成后统一冲刷（与 React 提交 effect 的时机一致）。
    runtime.effects = effectQueue;
    const appTree = renderFiber("app", App, {});
    assert.equal(appTree.type, AuthProvider, "App 外层应是 AuthProvider");
    const providerTree = renderFiber("auth", AuthProvider, appTree.props);
    const shellElement = providerTree.type(providerTree.props);
    assert.equal(shellElement.type, Shell, "AuthProvider 内容应是 Shell");
    // onEndpointChange 追踪：Shell 的 props 由 App 注入。
    shellTree = renderFiber("shell", Shell, { ...shellElement.props, onEndpointChange: () => { nEndpointChanges += 1; } });
    const pageElement = nodes(shellTree).find((x) => x.type === AnnotationPage);
    if (pageElement) pageTree = renderFiber("page", AnnotationPage, pageElement.props);
    else { unmount("page"); pageTree = null; }
    const queue = effectQueue;
    runtime.effects = [];
    queue.forEach((fn) => fn());
  };
  const settle = async () => {
    for (let i = 0; i < 35; i += 1) {
      await Promise.resolve();
      if (runtime.dirty) { runtime.dirty = false; renderApp(); }
    }
  };

  renderApp();
  await settle();
  assert.ok(pageTree, "应渲染标注工作台");
  // 自动领取编辑权（无需点击），再进入后续断言。
  await settle();

  // 先准备连接设置面板，再制造未保存编辑。
  // 顶栏"连接…"按钮在 ≤640px 图标化后，children 变成 [<svg/>, <span>连接…</span>]；
  // 这里按可访问名称定位，而不是要求 children 恰好是字符串。
  const settingsBtn = nodes(shellTree).find(
    (x) => x.type === "button" && accessibleText(x) === "连接…",
  );
  assert.ok(settingsBtn, "未找到按钮「连接…」");
  settingsBtn.props.onClick();
  await settle();
  const settings = nodes(shellTree).find((x) => x.type === "section" && x.props["aria-label"] === "连接配置");
  assert.ok(settings, "应显示连接配置");
  const input = nodes(settings).find((x) => x.type === "input");
  input.props.onChange({ target: { value: "https://other.example" } });
  await settle();

  const form = findByName(pageTree, "EpisodeResultForm");
  assert.ok(form, "应渲染 EpisodeResultForm");
  form.props.onChange({ outcome: "success", instruction: { text: "UNSAVED CONNECTION EDIT", lang: "zh", source: "annotator" } });
  await settle();
  check(saver.hasPending === true, "切换端点前存在未保存编辑（pending）");
  check(nav.hasNavigationGuard() === true, "工作台已注册导航守卫");

  // 守卫拒绝（confirm=false）→ 不得切换端点、不得卸载工作台。
  // 草稿保存恒 409：flush 抛错，守卫转确认；取消则留在原地、端点不变。
  bConfirmResult = false;
  const endpointChangesBefore = nEndpointChanges;
  const freshSettings = nodes(shellTree).find((x) => x.type === "section" && x.props["aria-label"] === "连接配置");
  buttonByText(freshSettings, "保存").props.onClick();
  await settle();
  check(nodes(pageTree).some((x) => x.props?.role === "alertdialog"), "切换端点前必须显示内联确认");
  buttonByText(pageTree, "保留草稿").props.onClick();
  await settle();
  check(nEndpointChanges === endpointChangesBefore, "取消后不得切换端点");
  check(fibers.has("page"), "取消后工作台仍挂载（草稿未丢）");
  check(nPuts >= 1, "切换前应先尝试保存草稿（PUT …/draft，失败才确认）");

  // 确认放弃 → 端点切换、工作台卸载（出口真正放行）。
  bConfirmResult = true;
  const afterConfirmSettings = nodes(shellTree).find((x) => x.type === "section" && x.props["aria-label"] === "连接配置");
  buttonByText(afterConfirmSettings, "保存").props.onClick();
  await settle();
  buttonByText(pageTree, "放弃修改并继续").props.onClick();
  await settle();
  check(nEndpointChanges === endpointChangesBefore + 1, "确认放弃后端点才真正切换");
}

await runReclaimScenario();
await runReclaimScenario("claim-first");
await runReclaimScenario("read-first");
await runEndpointScenario();

console.log("失权与保存时钟：状态层不得谎报");
{
  const strForms = readFileSync(join(kRoot, "src/annotation/AnnotationForms.tsx"), "utf8");
  const strWorkspace = readFileSync(
    join(kRoot, "src/pages/annotation/useAnnotationWorkspace.ts"), "utf8");
  const strLease = readFileSync(join(kRoot, "src/pages/annotation/useLease.ts"), "utf8");
  check(strForms.includes('toLocaleTimeString("zh-CN"'),
        "保存时间按本地时区格式化，不再 slice UTC 串");
  check(strWorkspace.includes("bHadLeaseRef") && strWorkspace.includes("bKeepLocalEdits"),
        "失权时保留持有过租约期间的本地草稿（不渲染 0/500 假空）");
  check(!strLease.includes("长时间在后台"),
        "租约到期文案不再编造原因");
  const strCamera = readFileSync(join(kRoot, "src/annotation/CameraGrid.tsx"), "utf8");
  const strPage = readFileSync(join(kRoot, "src/pages/Annotation.tsx"), "utf8");
  check(strCamera.includes("showPaused") && strPage.includes("onRevealEvent"),
        "选中事件时先暂停再定位到事件起点");
  check(strCamera.includes("nLastClockUsRef.current = null") &&
        /showPaused[\s\S]{0,400}nLastClockUsRef\.current = null/.test(strCamera),
        "暂停定位会丢弃待补报的播放时钟，避免写回暂停位置");
}

if (nFailed > 0) {
  console.error(`\n标注工作台守卫测试：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\n标注工作台守卫测试全部通过");
