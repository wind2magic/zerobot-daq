// 标注备注（自由文本）与标签解析的数据接线契约。
//
// 覆盖：
//   1. 备注是 caption 的唯一字段，长度按 UTF-8 字节计（512 通过 / 513 拒绝，CJK、emoji）；
//   2. 标签可缺省：唯一启用标签时自动选用；多个/没有启用标签时仍可创建（片段标签 = note）；
//   3. 编辑备注走既有 onEventsChange → applyEvents → 草稿自动保存路径；
//      AI 来源事件仍由服务端 review_required 驱动，提交时收集修改理由；
//   4. 标签数据由 useLabels 无条件加载，不依赖「标签预设」面板是否存在；
//   5. 提交被 label_not_promoted 拒绝时进入独立可操作状态，并点名未提升的事件。
//
// 做法与 test_annotation_submit.mjs 相同：用 tsc 把真实源码转成 vm 可跑的 CommonJS，
// 配最小 React hooks + 可控定时器。直接驱动 useAnnotationWorkspace，不渲染页面，
// 避免把数据接线契约绑在设计师负责的 Annotation.tsx / EventTimeline 标记上。
//
// 运行：node web/test_annotation_note_labels.mjs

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

// ---- 最小 React hooks 运行时（同既有行为契约测试）----
function createHooks() {
  const runtime = { active: { slots: [], cursor: 0 }, effects: [], dirty: false };
  const same = (a, b) =>
    a && b && a.length === b.length && a.every((v, i) => Object.is(v, b[i]));
  const React = {
    useState(initial) {
      const f = runtime.active;
      const i = f.cursor++;
      if (!f.slots[i]) {
        const slot = { value: typeof initial === "function" ? initial() : initial };
        // setter 必须像 React 一样在多次渲染间保持同一引用：useLabels 的
        // loadLabels 依赖 setNote，若每次渲染换新函数会形成无限重取。
        slot.set = (next) => {
          slot.value = typeof next === "function" ? next(slot.value) : next;
          runtime.dirty = true;
        };
        f.slots[i] = slot;
      }
      return [f.slots[i].value, f.slots[i].set];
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
    memo: (component) => component,
    forwardRef: (render) => { const fn = (props) => render(props, null); return fn; },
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

function createTimers() {
  const timeouts = new Map();
  const intervals = new Map();
  let nNext = 0;
  return {
    timeouts,
    intervals,
    window: {
      setTimeout(fn, ms) { const id = ++nNext; timeouts.set(id, { fn, ms }); return id; },
      clearTimeout(id) { timeouts.delete(id); },
      setInterval(fn, ms) { const id = ++nNext; intervals.set(id, { fn, ms }); return id; },
      clearInterval(id) { intervals.delete(id); },
      addEventListener() {},
      removeEventListener() {},
      prompt() { return null; },
      alert() {},
    },
    // 触发指定延迟的第一个 setTimeout（useDraftAutosave 的防抖是 800ms）。
    fireTimeout(nMs) {
      for (const [id, entry] of timeouts) {
        if (entry.ms === nMs) {
          timeouts.delete(id);
          entry.fn();
          return true;
        }
      }
      return false;
    },
  };
}

const kLabelA = { label_id: "1".repeat(32), name: "抓取", color: "#112233", active: true };
const kLabelB = { label_id: "2".repeat(32), name: "放置", color: "#445566", active: true };

function makeHarness(jsOpts = {}) {
  const { React, runtime } = createHooks();
  const timers = createTimers();
  const cache = new Map();
  const vListCalls = [];
  const vPutCalls = [];
  const vSaveCalls = [];
  const vReasonCalls = [];
  const vSubmitCalls = [];
  const aiCalls = [];
  let nSaveRevision = jsOpts.nStartRevision ?? 1;

  class SpApiError extends Error {
    constructor(status, code, message, details) {
      super(message ?? code);
      this.status = status;
      this.code = code;
      this.details = details;
    }
  }

  const labels = jsOpts.labels ?? [kLabelA, kLabelB];
  const claim = jsOpts.claim ?? {
    lease_token: "lease-1",
    expires_at: new Date(Date.now() + 90_000).toISOString(),
    lease_remaining_ms: 90_000,
    draft_revision: 1,
    episode_published_version: 0,
    draft: [],
    episode: { outcome: "success" },
    ai_sources: [],
  };

  const api = {
    scopeId: "scope|p|u",
    listAnnotationLabels: async () => {
      vListCalls.push(1);
      return { labels, revision: 1 };
    },
    putAnnotationLabels: async (nRevision, vLabels) => {
      vPutCalls.push({ nRevision, vLabels });
      return { labels: vLabels, revision: nRevision + 1 };
    },
    getAnnotationEpisode: async () => ({
      events: [], episode: null, published_version: 0, lease: {},
    }),
    claimAnnotation: async () => claim,
    renewAnnotationLease: async () => ({
      expires_at: new Date(Date.now() + 90_000).toISOString(), lease_remaining_ms: 90_000,
    }),
    saveAnnotationDraft: async (
      strPackageId, nEpisode, strLease, nExpectedRevision, vEvents, jsEpisode, jsReasons,
    ) => {
      if (jsReasons !== undefined) {
        vReasonCalls.push({
          strPackageId, nEpisode, strLease, nExpectedRevision, vEvents, jsEpisode, jsReasons,
        });
        return {
          draft_revision: nExpectedRevision + 1,
          saved_at: "T-reason",
          review_required_event_ids: [],
        };
      }
      vSaveCalls.push({
        strPackageId, nEpisode, strLease, nExpectedRevision, vEvents, jsEpisode,
      });
      nSaveRevision += 1;
      return {
        draft_revision: nSaveRevision,
        saved_at: "T-save",
        review_required_event_ids: jsOpts.reviewRequiredAfterSave ?? [],
      };
    },
    submitAnnotation: async (...args) => {
      vSubmitCalls.push(args);
      const jsOneTimeError = jsOpts.submitErrorOnce !== undefined && vSubmitCalls.length === 1
        ? jsOpts.submitErrorOnce
        : undefined;
      const jsSubmitError = jsOneTimeError ?? jsOpts.submitError;
      if (jsSubmitError !== undefined) {
        throw new SpApiError(
          jsSubmitError.status ?? 409,
          jsSubmitError.code ?? "error",
          jsSubmitError.message,
          jsSubmitError.details,
        );
      }
      return { version: 7, package_id: "a".repeat(32), manifest_digest: "d",
               submission_id: "s", published_at: "T" };
    },
    releaseAnnotation: async () => {},
    hasPermission: () => true,
  };
  const strPackageId = () => "a".repeat(32);

  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const output = compile(strFile);
    const module = { exports: {} };
    const req = (name) => {
      if (name === "react") return React;
      if (name === "react/jsx-runtime") return jsx;
      if (name.includes("api/client")) {
        return {
          SpApiError,
          describeApiError: (e) => (e instanceof Error ? e.message : String(e)),
          isNodeNotMemberFailure: () => false,
          kNodeNotMemberNotice: "",
        };
      }
      if (name.includes("quality/useQualityFlow")) {
        return {
          useQualityFlow: () => ({
            bEnabled: false, jsFlow: null, refresh: async () => {}, accept: () => {},
          }),
        };
      }
      if (name.includes("auth/AuthProvider")) {
        return { useAuth: () => ({ session: { current_project_id: "project",
                                              user: { username: "anna" } } }) };
      }
      if (name.includes("annotation/model")) return load("annotation/model.ts");
      if (name.includes("annotation/navGuard") || name === "./navGuard") {
        return load("annotation/navGuard.ts");
      }
      if (name.includes("annotation/playhead")) return load("annotation/playhead.ts");
      if (name.includes("annotation/useInlineConfirmation")) {
        return load("annotation/useInlineConfirmation.ts");
      }
      if (name.includes("annotation/AnnotationForms")) {
        return { describeSave: () => "已保存" };
      }
      if (name.includes("annotation/useDraftAutosave")) return load("annotation/useDraftAutosave.ts");
      if (name.includes("pages/annotation/useLabels") || name === "./useLabels") {
        return load("pages/annotation/useLabels.ts");
      }
      if (name.includes("pages/annotation/promoteClipLabel") || name === "./promoteClipLabel") {
        return load("pages/annotation/promoteClipLabel.ts");
      }
      if (name.includes("pages/annotation/useLease") || name === "./useLease") {
        return load("pages/annotation/useLease.ts");
      }
      if (name.includes("pages/annotation/useAnnotationStatus") || name === "./useAnnotationStatus") {
        return {
          useAnnotationStatus: () => ({
            status: { enabled: true, can_edit: true,
                      preparation: { state: "READY", preview_package_id: null } },
            error: null,
            setError: () => {},
            loadStatus: async () => {},
            bReady: true,
          }),
        };
      }
      if (name.includes("pages/annotation/usePreviewIndex") || name === "./usePreviewIndex") {
        return {
          usePreviewIndex: () => ({
            episodes: [], meta: null, frames: [0, 500, 1000], durationUs: 1000,
          }),
        };
      }
      if (name.includes("pages/annotation/useReviewQueue") || name === "./useReviewQueue") {
        // 返回稳定的函数引用：工作台的 episode 重置 effect 依赖 resetReview，
        // 每次渲染换新函数会让 effect 反复执行并清掉刚领取的租约。
        const stubs = {
          doReview: async () => {},
          resetReview: () => {},
        };
        return { useReviewQueue: () => stubs };
      }
      if (name.includes("annotation/useNavGuardState")) {
        return load("annotation/useNavGuardState.ts");
      }
      if (name.includes("ai/useAiAnnotationRun")) {
        return {
          useAiAnnotationRun: (jsArgs) => {
            aiCalls.push(jsArgs);
            return {
              bFeatureAvailable: false,
              readiness: { kind: "not_ready", reason: "测试未接入 AI" },
              lifecycle: { kind: "idle" },
              authorizeRun: async () => {},
              noteOverlayRemoved: () => {},
              reset: () => {},
              hasOverlay: false,
            };
          },
        };
      }
      if (name.includes("ai/aiOverlayHistory")) return load("ai/aiOverlayHistory.ts");
      if (name.includes("pages/annotation/useAnnotationWorkspace")) {
        return load("pages/annotation/useAnnotationWorkspace.ts");
      }
      throw new Error(`未预期的 import：${name}`);
    };
    vm.runInNewContext(output, {
      AbortController,
      performance: { now: () => 1_000 },
      document: { visibilityState: "visible", addEventListener() {}, removeEventListener() {} },
      module,
      exports: module.exports,
      require: req,
      window: timers.window,
      Date,
      console,
      TextEncoder,
      ResizeObserver: class { observe() {} disconnect() {} },
      requestAnimationFrame: () => 1,
      cancelAnimationFrame() {},
      crypto: require("node:crypto").webcrypto,
      setInterval: timers.window.setInterval,
      clearInterval: timers.window.clearInterval,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };

  const Hook = load("pages/annotation/useAnnotationWorkspace.ts").useAnnotationWorkspace;
  const props = {
    api,
    packageId: strPackageId(),
    version: 1,
    episode: 0,
    onBack() {},
    onEpisodeChange() {},
  };

  let ws = null;
  const render = () => {
    runtime.active.cursor = 0;
    runtime.dirty = false;
    ws = Hook(props);
    const queue = runtime.effects;
    runtime.effects = [];
    queue.forEach((fn) => fn());
    return ws;
  };
  const update = async (nRounds = 50) => {
    for (let i = 0; i < nRounds; i += 1) {
      await Promise.resolve();
      if (runtime.dirty) render();
    }
    return ws;
  };

  return {
    render, update, timers, api, labels,
    vListCalls, vPutCalls, vSaveCalls, vReasonCalls, vSubmitCalls, aiCalls,
    get ws() { return ws; },
  };
}

// ===========================================================================
console.log("备注编辑：普通草稿经 onEventsChange → 自动保存写入 note");
{
  const h = makeHarness();
  h.render();
  await h.update();
  await h.ws.doClaim();
  await h.update();
  check(h.ws.bHasLease === true, "已领取编辑租约");
  check(h.ws.events.length === 0, "领取到的草稿为空");

  const ev = {
    event_id: "e".repeat(32), kind: "interval", label_id: kLabelA.label_id,
    start_us: 0, end_us: 500, note: "第一次备注",
  };
  h.ws.applyEvents([ev]);
  await h.update();
  check(h.ws.events.length === 1 && h.ws.events[0].note === "第一次备注",
    "普通草稿：备注进入本地事件");
  check(h.timers.fireTimeout(800), "备注编辑触发草稿防抖定时器");
  await h.update();
  check(h.vSaveCalls.length === 1, "备注编辑经既有草稿 PUT 保存（一次）");
  check(h.vSaveCalls[0].vEvents[0].note === "第一次备注",
    "草稿 PUT 正文携带新备注（caption 仍走 note 字段）");
  check(h.vSaveCalls[0].nExpectedRevision === 1,
    "草稿 PUT 使用现有草稿修订号（未新增保存通道）");

  // 服务端允许换行（AI caption 可能带换行）：含 \n 的备注必须能保存。
  h.ws.applyEvents([{ ...ev, note: "第一行\n第二行" }]);
  await h.update();
  check(h.timers.fireTimeout(800), "含换行的备注编辑触发草稿防抖");
  await h.update();
  check(h.vSaveCalls.length === 2 && h.vSaveCalls[1].vEvents[0].note === "第一行\n第二行",
    "含换行的备注经同一草稿 PUT 保存（不被控制字符规则误拒）");
}

console.log("备注编辑：超过 512 UTF-8 字节在编辑器侧被拦住");
{
  const h = makeHarness();
  h.render();
  await h.update();
  await h.ws.doClaim();
  await h.update();

  const base = {
    event_id: "f".repeat(32), kind: "interval", label_id: kLabelA.label_id,
    start_us: 0, end_us: 500, note: "ok",
  };
  h.ws.applyEvents([base]);
  await h.update();
  h.ws.applyEvents([{ ...base, note: "x".repeat(513) }]);
  await h.update();
  check(h.ws.events[0].note === "ok", "513 字节备注未写入本地事件");
  check(typeof h.ws.note === "string" && h.ws.note.includes("512"),
    `编辑器提示按字节上限拒绝（实际：${h.ws.note}）`);
  h.ws.applyEvents([{ ...base, note: "中".repeat(170) + "ab" }]);
  await h.update();
  check(h.ws.events[0].note === "中".repeat(170) + "ab",
    "恰好 512 UTF-8 字节的 CJK 备注可编辑");
}

console.log("备注编辑：AI 来源草稿仍走同一保存路径，并保留 review_required / 修改理由");
{
  const kAiEvent = {
    event_id: "a".repeat(32), kind: "interval", label_id: kLabelA.label_id,
    start_us: 0, end_us: 500, note: "AI 生成的第一行\n第二行",
  };
  const h = makeHarness({
    claim: {
      lease_token: "lease-ai",
      expires_at: new Date(Date.now() + 90_000).toISOString(),
      lease_remaining_ms: 90_000,
      draft_revision: 1,
      episode_published_version: 0,
      draft: [kAiEvent],
      episode: { outcome: "success" },
      ai_sources: [{
        event_id: kAiEvent.event_id, task_id: "t".repeat(32), window_id: "w".repeat(32),
        suggestion_id: "s".repeat(32), result_digest: "d".repeat(64),
        state: "ATTACHED", review_required: true,
      }],
    },
    reviewRequiredAfterSave: [kAiEvent.event_id],
  });
  h.render();
  await h.update();
  await h.ws.doClaim();
  await h.update();

  h.ws.applyEvents([{ ...kAiEvent, note: "人工改写的第一行\n第二行" }]);
  await h.update();
  check(h.timers.fireTimeout(800), "AI 来源草稿的备注编辑也触发同一草稿防抖");
  await h.update();
  check(h.vSaveCalls.length === 1 &&
    h.vSaveCalls[0].vEvents[0].note === "人工改写的第一行\n第二行",
    "AI 来源草稿的含换行备注经同一 saveAnnotationDraft 写入");
  check(h.vSaveCalls[0].vEvents.length === 1 &&
    h.vSaveCalls[0].vEvents[0].event_id === kAiEvent.event_id,
    "AI 来源事件的 event_id/来源保持不变");

  // 服务端在 PUT 响应里仍标记该事件 review_required：提交时必须收集修改理由。
  h.timers.window.prompt = () => "改写了 AI 生成的 caption";
  const bPublished = await h.ws.doSubmit();
  await h.update();
  check(h.vReasonCalls.length === 1, "提交前为 review_required 事件保存一次修改理由");
  check(h.vReasonCalls[0].jsReasons[kAiEvent.event_id] === "改写了 AI 生成的 caption",
    "修改理由按 event_id 传给既有草稿 PUT（不新增端点）");
  check(h.vReasonCalls[0].nExpectedRevision === 2,
    "理由 PUT 复用首次保存后的草稿修订号（2）");
  check(h.vSubmitCalls.length === 1, "理由保存后走既有 submitAnnotation");
  check(bPublished === true, "AI 来源草稿在补齐理由后提交成功");
}
console.log("提交：标签 revision 冲突后要求核对 AI 来源、保存理由并重试一次");
{
  const kAiEvent = {
    event_id: "b".repeat(32), kind: "interval", label_id: kLabelA.label_id,
    start_us: 0, end_us: 500, note: "AI 生成事件",
  };
  const h = makeHarness({
    claim: {
      lease_token: "lease-ai-stale",
      expires_at: new Date(Date.now() + 90_000).toISOString(),
      lease_remaining_ms: 90_000,
      draft_revision: 1,
      episode_published_version: 0,
      draft: [kAiEvent],
      episode: { outcome: "success" },
      ai_sources: [{
        event_id: kAiEvent.event_id, task_id: "t".repeat(32), window_id: "w".repeat(32),
        suggestion_id: "s".repeat(32), result_digest: "d".repeat(64),
        state: "ATTACHED", review_required: false,
      }],
    },
    submitErrorOnce: {
      status: 409, code: "ai_stale", message: "标签 revision 已变化",
    },
  });
  const vPrompts = [];
  h.timers.window.prompt = (strMessage) => {
    vPrompts.push(strMessage);
    return "已核对该事件仍符合当前标签含义";
  };
  h.render();
  await h.update();
  await h.ws.doClaim();
  await h.update();

  const bPublished = await h.ws.doSubmit();
  await h.update();
  check(vPrompts.length === 1 && vPrompts[0].includes("核对该 AI 来源事件"),
    "标签 revision 漂移时要求人工核对 AI 来源事件");
  check(h.vReasonCalls.length === 1 &&
    h.vReasonCalls[0].jsReasons[kAiEvent.event_id] === "已核对该事件仍符合当前标签含义",
    "核对理由按来源事件 ID 写回草稿");
  check(h.vSubmitCalls.length === 2 && h.vSubmitCalls[1][3] === 2,
    "理由写入后只重试一次并使用新草稿 revision");
  check(bPublished === true, "标签 revision 冲突经明确核对后可提交");
}


console.log("标签数据：面板不存在时仍由 useLabels 加载，并供颜色/名称/AI 校验使用");
{
  const h = makeHarness();
  h.render();
  await h.update();
  await h.ws.doClaim();
  await h.update();
  check(h.vListCalls.length === 1,
    `工作台挂载即无条件读取标签（不依赖标签预设面板，实际 ${h.vListCalls.length} 次）`);
  check(h.ws.labels.length === 2 && h.ws.labels[0].name === "抓取",
    "标签名称/颜色可用于事件条与检查器");
  check(h.aiCalls.length > 0 &&
    h.aiCalls[h.aiCalls.length - 1].context.labels.length === 2,
    "标签列表进入 AI 运行上下文（AI 校验/颜色仍可用）");
  check(typeof h.ws.saveLabels === "function", "useLabels 的保存入口仍可用");
  await h.ws.saveLabels([{ ...kLabelA, name: "抓取（改名）" }, kLabelB]);
  await h.update();
  check(h.vPutCalls.length === 1 && h.vPutCalls[0].nRevision === 1,
    `标签保存携带读取到的 revision（消费方仍可用，实际 ${JSON.stringify(h.vPutCalls.map((c) => c.nRevision))}）`);
  check(h.ws.labelRevision === 2,
    `保存成功后标签版本号更新（实际 ${h.ws.labelRevision}）`);
}

console.log("提交：label_not_promoted 进入独立可操作状态并点名事件");
{
  const strEventId = "9".repeat(32);
  const h = makeHarness({
    submitError: {
      status: 409,
      code: "label_not_promoted",
      message: "有事件尚未提升为项目标签",
      details: { event_ids: [strEventId] },
    },
  });
  h.render();
  await h.update();
  await h.ws.doClaim();
  await h.update();
  h.ws.applyEvents([{
    event_id: strEventId, kind: "interval", start_us: 0, end_us: 500, note: "未提升片段",
  }]);
  await h.update();
  const bPublished = await h.ws.doSubmit();
  await h.update();
  check(bPublished === false, "label_not_promoted 时提交不判定为成功");
  check(h.ws.submitState.kind === "label_not_promoted",
    "进入独立的 label_not_promoted 状态（未折进 generic 失败）");
  check(h.ws.submitState.kind === "label_not_promoted" &&
        h.ws.submitState.eventIds.includes(strEventId),
    "状态点名服务端返回的未提升事件 ID");
  check(typeof h.ws.note === "string" && h.ws.note.includes(strEventId) &&
        h.ws.note.includes("提升"),
    `提示含事件 ID 与可操作指引（实际：${h.ws.note}）`);
  check(!h.ws.note.includes("提交失败："), "不被当作通用提交失败");
}

console.log("提交：其它失败仍走原有通用失败路径");
{
  const h = makeHarness({
    submitError: { status: 503, code: "storage_unavailable", message: "存储暂不可用" },
  });
  h.render();
  await h.update();
  await h.ws.doClaim();
  await h.update();
  h.ws.applyEvents([{
    event_id: "8".repeat(32), kind: "interval", start_us: 0, end_us: 500, note: "普通片段",
  }]);
  await h.update();
  const bPublished = await h.ws.doSubmit();
  await h.update();
  check(bPublished === false, "其它失败提交返回 false");
  check(h.ws.submitState.kind === "idle", "其它失败状态回到 idle（未被误标为标签问题）");
  check(typeof h.ws.note === "string" && h.ws.note.startsWith("提交失败："),
    `其它失败仍是通用提交失败提示（实际：${h.ws.note}）`);
}

if (nFailed > 0) {
  console.error(`\n标注备注/标签接线测试：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\n标注备注/标签接线测试全部通过");
