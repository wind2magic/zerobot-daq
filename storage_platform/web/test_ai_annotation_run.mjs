// AI 标注任务生产 hook / 结果投影的运行时契约测试（真实 React hooks 形状 + 注入 HTTP）。
//
// 覆盖：
// - capability 关闭 -> 不 ready、不创建任务；开启且字段齐全 -> ready。
// - 显式授权后 POST 真实创建体 -> GET result -> 稳定派生 event_id -> 投影为可编辑盒子。
// - 结果只作为本地 overlay 回调；无正式提交/审核调用；事件只含 AnnotationEvent 字段。
// - 现有编辑路径模拟删除/撤销：删除后 items 消失，撤销后恢复；删除记录不使重放复活。
// - stale、迟到结果（租约/本地编辑代际变化）不插入。
// 运行：node web/test_ai_annotation_run.mjs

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
  else {
    nFailed += 1;
    console.error(`FAIL ${strWhat}`);
  }
};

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
    useCallback(fn, deps) {
      return React.useMemo(() => fn, deps);
    },
    useEffect(fn, deps) {
      const f = runtime.active;
      const i = f.cursor++;
      if (!f.slots[i] || !same(f.slots[i].deps, deps)) {
        const old = f.slots[i];
        f.slots[i] = { deps, cleanup: old?.cleanup };
        runtime.effects.push(() => {
          old?.cleanup?.();
          f.slots[i].cleanup = fn();
        });
      }
    },
  };
  return { React, runtime };
}

const settle = async (n = 100) => {
  for (let i = 0; i < n; i += 1) await Promise.resolve();
};

function makeLoader(React) {
  const cache = new Map();
  const confirmStub = {
    useConfirmAction: () => ({ elConfirm: null, request: async () => false }),
  };
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const module = { exports: {} };
    const req = (name) => {
      if (name === "react") return React;
      if (name.endsWith("components/ConfirmDialog")) return confirmStub;
      if (name.endsWith("aiRunConsent")) return load("ai/aiRunConsent.ts");
      if (name.endsWith("taskApi")) return load("ai/taskApi.ts");
      if (name.endsWith("aiOverlayHistory")) return load("ai/aiOverlayHistory.ts");
      if (name.endsWith("draftTimeline")) return load("ai/draftTimeline.ts");
      if (name.endsWith("annotation/model")) return load("annotation/model.ts");
      if (name.endsWith("api/keys")) return load("api/keys.ts");
      if (name === "hash-wasm") return require("hash-wasm");
      if (name.endsWith("api/client")) {
        return { describeApiError: (e) => String(e instanceof Error ? e.message : e) };
      }
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(compile(strFile), {
      module,
      exports: module.exports,
      require: req,
      Date,
      console,
      Math,
      TextEncoder,
      AbortController,
      URL,
      crypto: require("node:crypto").webcrypto,
      setTimeout,
      clearTimeout,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  return { load };
}

function drawHook(Hook, runtime, props) {
  runtime.active.cursor = 0;
  runtime.dirty = false;
  const result = Hook(props);
  const queue = runtime.effects;
  runtime.effects = [];
  queue.forEach((fn) => fn());
  return result;
}

const kCapability = {
  enabled: true,
  profile_enabled: true,
  annotation_enabled: true,
  qc_enabled: false,
  command_version: 27,
  protocols: ["openai_response"],
  output_modes: [],
  limits: {},
  config_revision: 4,
  base_url: "https://api.r4.codes/v1",
  model: "gpt-5",
  modalities: ["image", "state"],
  max_window_us: 60_000_000,
  max_items: 500,
};
const kTaskId = "1".repeat(32);
const kWindowId = "2".repeat(32);
const kSuggestionId = "3".repeat(32);
const kEventId = "f".repeat(32);
const kLabelId = "a".repeat(32);
const kManifestDigest = "b".repeat(64);

const baseContext = () => ({
  projectId: "proj-1",
  packageId: "c".repeat(32),
  version: 2,
  sourceVersion: 3,
  episode: 0,
  durationUs: 10_000_000,
  labels: [{ label_id: kLabelId, name: "抓取", color: "#111", active: true }],
  events: [],
  leaseToken: "lease-1",
  bHasLease: true,
  bEditable: true,
  localEditGeneration: 0,
  basePublishedVersion: 0,
});

const mkResult = (jsExtra = {}) => ({
  task_id: kTaskId,
  project_id: "proj-1",
  window_id: kWindowId,
  kind: "ANNOTATION_CANDIDATE",
  task_state: "SUCCEEDED",
  window_state: "SUCCEEDED",
  result_ref: {
    task_id: kTaskId, window_id: kWindowId,
    result_digest: "d".repeat(64), result_key: "k",
  },
  result_digest: "d".repeat(64),
  result: {
    schema_version: 1,
    task_kind: "ANNOTATION_CANDIDATE",
    episode_id: "0",
    window_id: kWindowId,
    items: [],
    limitations: [],
  },
  items: [{
    ordinal: 0,
    suggestion_id: kSuggestionId,
    status: "PROPOSED",
    kind: "interval",
    label_id: kLabelId,
    label_name: "抓取",
    source: { suggestion_id: kSuggestionId },
    start_us: 1_000_000,
    end_us: 2_000_000,
    edge_truncated: false,
    attrs: { arm: "left", object_id: null },
    rationale: "不应写进正式事件",
    confidence: 0.9,
    evidence_refs: [],
  }],
  applicable: true,
  stale: false,
  stale_reason: null,
  ...jsExtra,
});

function makeApi(jsOptions = {}) {
  const vCalls = [];
  let nResultCalls = 0;
  let fnResult = jsOptions.fnResult ?? (() => Promise.resolve(jsOptions.result ?? mkResult()));
  const api = {
    async send(strMethod, strPath, jsOpts = {}) {
      vCalls.push({ strMethod, strPath, jsOpts });
      if (strMethod === "GET" && strPath === "/v1/ai/capability") {
        if (jsOptions.capabilityPromise !== undefined) return jsOptions.capabilityPromise;
        return jsOptions.capability ?? kCapability;
      }
      if (strMethod === "POST" && strPath === "/v1/ai-tasks") {
        return {
          task_id: kTaskId, window_id: kWindowId, revision: 1,
          state: "QUEUED", replayed: false,
          execution_supported: jsOptions.executionSupported ?? true,
        };
      }
      if (strMethod === "GET" && strPath === `/v1/ai-tasks/${kTaskId}/result`) {
        nResultCalls += 1;
        return fnResult(nResultCalls);
      }
      throw new Error(`unexpected ${strMethod} ${strPath}`);
    },
    async getVersion() {
      return { package_id: "c".repeat(32), version: 3, state: "published",
               expected_parent_version: 0, latest_version: 3,
               manifest_digest: kManifestDigest };
    },
  };
  return { api, vCalls, getResultCalls: () => nResultCalls };
}

function makeProps(mut) {
  const context = mut?.context ?? baseContext();
  const vApplied = [];
  const props = {
    api: mut.api,
    context,
    fnApplyOverlay: (events) => {
      vApplied.push(...events);
      context.events = [...context.events, ...events];
      return mut.fnApplyOverlay?.(events) ?? true;
    },
    fnServerImport: mut.fnServerImport,
    fnNotify: () => {},
    pollIntervalMs: 0,
    readinessTimeoutMs: mut.readinessTimeoutMs,
    fnSleep: async () => {},
    fnDeriveEventId: async () => kEventId,
  };
  return { props, vApplied, context };
}

async function bootHook(Hook, runtime, props) {
  let hook = drawHook(Hook, runtime, props);
  await settle();
  hook = drawHook(Hook, runtime, props);
  return hook;
}

// ============================================================================
// 1. capability 关闭 / 开启 readiness
// ============================================================================
console.log("hook：capability 关闭不 ready，开启且字段齐全才 ready");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const off = makeApi({ capability: { ...kCapability, enabled: false, annotation_enabled: false } });
  const offProps = makeProps({ api: off.api });
  let hook = await bootHook(useAiAnnotationRun, runtime, offProps.props);
  check(hook.bFeatureAvailable === false, "capability 关闭时不标记 feature 可用");
  check(hook.readiness.kind === "not_ready", "capability 关闭时 readiness 不伪造 ready");
  check(off.vCalls.every((call) => !call.strPath.includes("ai-tasks")),
    "capability 关闭时不创建任务");

  const onHooks = createHooks();
  const { load: loadOn } = makeLoader(onHooks.React);
  const { useAiAnnotationRun: useOnAiAnnotationRun } = loadOn("ai/useAiAnnotationRun.ts");
  const on = makeApi();
  const onProps = makeProps({ api: on.api });
  const hookOn = await bootHook(useOnAiAnnotationRun, onHooks.runtime, onProps.props);
  check(hookOn.bFeatureAvailable === true, "capability 开启时 feature 可用");
  check(hookOn.readiness.kind === "ready", "字段齐全时 readiness=ready");
  check(hookOn.readiness.kind === "ready" && hookOn.readiness.profile.host === kCapability.base_url &&
        hookOn.readiness.profile.model === kCapability.model &&
        hookOn.readiness.profile.modalities.join(",") === "图像,状态",
    "readiness 展示服务端 endpoint/model/modalities");
}

console.log("hook：capability 有限等待超时 fail closed");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  let fnResolveCapability = null;
  const jsPending = new Promise((resolve) => { fnResolveCapability = resolve; });
  const fake = makeApi({ capabilityPromise: jsPending });
  const h = makeProps({ api: fake.api, readinessTimeoutMs: 5 });
  let hook = drawHook(useAiAnnotationRun, runtime, h.props);
  await new Promise((resolve) => setTimeout(resolve, 25));
  await settle();
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(hook.readiness.kind === "not_ready", "capability 等待超时后不 ready");
  check(fake.vCalls.every((call) => !call.strPath.includes("ai-tasks")),
    "capability 超时后不发送创建 POST");
  fnResolveCapability?.(kCapability);
}

// ============================================================================
// 1b. 整集范围：能力窗口覆盖整集时范围精确为 0..durationUs（非整秒）
// ============================================================================
console.log("hook：整集范围精确等于 0..durationUs（非整秒）");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const context = { ...baseContext(), durationUs: 15_949_000 };
  const fake = makeApi(); // max_window_us 60_000_000 覆盖整集
  const h = makeProps({ api: fake.api, context });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  check(hook.readiness.kind === "ready", "能力窗口覆盖整集时 ready");
  check(hook.readiness.kind === "ready" &&
        hook.readiness.profile.range.start_us === 0 &&
        hook.readiness.profile.range.end_us === 15_949_000,
    "范围精确为 0..durationUs，不退化为 max_window 或整秒");
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  const jsCreate = fake.vCalls.find((call) => call.strMethod === "POST")?.jsOpts.json;
  check(jsCreate !== undefined && jsCreate.start_us === 0 && jsCreate.end_us === 15_949_000,
    "创建体发送与确认 scope 一致的整集范围");
}

// ============================================================================
// 1c. 能力窗口小于整集时拒绝；等于整集时允许
// ============================================================================
console.log("hook：能力窗口小于整集时拒绝，等于整集时允许");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const fake = makeApi({ capability: { ...kCapability, max_window_us: 5_000_000 } });
  const h = makeProps({ api: fake.api }); // durationUs 10s > 5s
  let nNotify = 0;
  h.props.fnNotify = () => { nNotify += 1; };
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  check(hook.readiness.kind === "not_ready", "窗口小于整集时 readiness 不 ready");
  const strReason = hook.readiness.kind === "not_ready" ? hook.readiness.reason : "";
  check(strReason.includes("超过当前授权的 AI 窗口") &&
        strReason.includes("管理员") && strReason.includes("扩大"),
    "拒绝原因说明整集超过授权窗口且需管理员扩大项目授权");
  const nCallsBefore = fake.vCalls.length;
  await hook.authorizeRun({
    consent_scope_id: "stale-scope",
    frozen_revision: "stale-rev",
    host: kCapability.base_url,
    model: kCapability.model,
    modalities: ["图像"],
    range: { start_us: 0, end_us: 10_000_000 },
  });
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(fake.vCalls.length === nCallsBefore &&
        fake.vCalls.every((call) => !call.strPath.includes("ai-tasks")),
    "窗口小于整集时不创建任务");
  check(nNotify >= 1, "窗口小于整集时授权请求被明确拒绝");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const fake = makeApi({ capability: { ...kCapability, max_window_us: 5_000_000 } });
  const context = { ...baseContext(), durationUs: 5_000_000 };
  const h = makeProps({ api: fake.api, context });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  check(hook.readiness.kind === "ready", "窗口等于整集时 ready");
  check(hook.readiness.kind === "ready" &&
        hook.readiness.profile.range.start_us === 0 &&
        hook.readiness.profile.range.end_us === 5_000_000,
    "等窗时范围仍是 0..durationUs");
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  const jsCreate = fake.vCalls.find((call) => call.strMethod === "POST")?.jsOpts.json;
  check(jsCreate !== undefined && jsCreate.end_us === 5_000_000,
    "等窗时按整集范围创建任务");
}

// ============================================================================
// 1d. 时长 / 能力窗口变化使 consent scope 失效
// ============================================================================
console.log("hook：duration/max_window 变化使 consent scope 失效");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const context = baseContext(); // durationUs 10s
  const fake = makeApi();
  const h = makeProps({ api: fake.api, context });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  const jsOldProfile = hook.readiness.profile;
  check(jsOldProfile.range.end_us === 10_000_000, "初始整集范围 0..10s");

  context.durationUs = 15_949_000;
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(hook.readiness.kind === "ready", "时长变化后仍 ready");
  if (hook.readiness.kind !== "ready") throw new Error("not ready after duration change");
  const jsNewProfile = hook.readiness.profile;
  check(jsNewProfile.range.start_us === 0 && jsNewProfile.range.end_us === 15_949_000,
    "时长变化后范围随整集更新");
  check(jsNewProfile.consent_scope_id !== jsOldProfile.consent_scope_id,
    "时长变化后 consent scope 身份变化");
  const nBefore = fake.vCalls.filter((call) => call.strMethod === "POST").length;
  await hook.authorizeRun(jsOldProfile);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(fake.vCalls.filter((call) => call.strMethod === "POST").length === nBefore,
    "确认期间时长变化后旧 scope 不再授权运行");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const jsOptions = { capability: { ...kCapability, max_window_us: 60_000_000 } };
  const fake = makeApi(jsOptions);
  const h = makeProps({ api: fake.api });
  h.props.readinessTimeoutMs = 15_000;
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  const jsOldProfile = hook.readiness.profile;
  check(jsOldProfile.range.end_us === 10_000_000, "初始范围仍为整集 0..10s");

  // readinessTimeoutMs 是 capability effect 的依赖之一；改它可触发能力重读，
  // 从而在不改变 sourceVersion 的情况下只改变 max_window_us。
  jsOptions.capability.max_window_us = 20_000_000;
  h.props.readinessTimeoutMs = 16_000;
  drawHook(useAiAnnotationRun, runtime, h.props);
  await settle(300);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  await settle(100);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(hook.readiness.kind === "ready", "窗口变化后仍覆盖整集时 ready");
  if (hook.readiness.kind !== "ready") throw new Error("not ready after window change");
  check(hook.readiness.profile.range.start_us === 0 &&
        hook.readiness.profile.range.end_us === 10_000_000,
    "窗口变大不改变整集范围");
  check(hook.readiness.profile.consent_scope_id !== jsOldProfile.consent_scope_id,
    "max_window_us 变化后 consent scope 身份变化");
  const nBefore = fake.vCalls.filter((call) => call.strMethod === "POST").length;
  await hook.authorizeRun(jsOldProfile);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(fake.vCalls.filter((call) => call.strMethod === "POST").length === nBefore,
    "确认期间能力窗口变化后旧 scope 不再授权运行");
}

// ============================================================================
// 2. 授权 -> 创建 -> 结果 -> 可编辑 overlay
// ============================================================================
console.log("hook：授权创建/读取结果/投影 overlay");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const fake = makeApi();
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  check(hook.readiness.kind === "ready", "初始 ready");
  if (hook.readiness.kind !== "ready") throw new Error("not ready");

  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  const jsCreate = fake.vCalls.find((call) => call.strMethod === "POST");
  check(jsCreate !== undefined && jsCreate.jsOpts.json.outbound_consent === true &&
        jsCreate.jsOpts.json.task_kind === "ANNOTATION_CANDIDATE" &&
        jsCreate.jsOpts.json.package_id === h.context.packageId &&
        jsCreate.jsOpts.json.source_manifest_digest === kManifestDigest &&
        jsCreate.jsOpts.json.config_revision === 4 &&
        jsCreate.jsOpts.json.start_us === 0 && jsCreate.jsOpts.json.end_us === 10_000_000,
    "创建体使用服务端 capability 的配置/源摘要/范围与显式 consent");
  check(hook.lifecycle.kind === "result", "结果到达后进入 result");
  check(hook.lifecycle.kind === "result" && hook.lifecycle.items.length === 1,
    "投影出 1 个可编辑 AI 盒子");
  check(h.vApplied.length === 1 && h.vApplied[0].event_id === kEventId,
    "稳定派生 event_id 的盒子交给 overlay 回调");
  const vKeys = Object.keys(h.vApplied[0]);
  check(!vKeys.includes("rationale") && !vKeys.includes("confidence") &&
        !vKeys.includes("evidence_refs") && !vKeys.includes("status"),
    "投影不把 rationale/confidence/evidence 等写入正式事件");
  check(hook.hasOverlay === true, "overlay 存在");
  check(fake.getResultCalls() === 1, "结果只读取一次，不重复轮询");
}

{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const fake = makeApi({ executionSupported: false });
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(hook.lifecycle.kind === "failed" && fake.getResultCalls() === 0 && h.vApplied.length === 0,
    "任务已登记但明确不支持执行时停止，不轮询或插入草稿");
}

// ============================================================================
// 2b. draft_import_enabled：只把稳定 suggestion_id 交给服务端权威导入
// ============================================================================
console.log("hook：draft_import_enabled 走服务端导入，不发浏览器事件/来源");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const fake = makeApi({ capability: { ...kCapability, draft_import_enabled: true,
    activation_policy_digest: "e".repeat(64), activation_generation: "1", camera_key: "head" } });
  const vImports = [];
  const h = makeProps({
    api: fake.api,
    fnServerImport: async (jsRequest) => {
      vImports.push(jsRequest);
      return {
        ok: true,
        draftRevision: 9,
        importedIds: [kSuggestionId],
        events: [{
          event_id: kEventId, kind: "interval", label_id: kLabelId,
          start_us: 1_000_000, end_us: 2_000_000,
        }],
        sources: [{
          event_id: kEventId, task_id: kTaskId, window_id: kWindowId,
          suggestion_id: kSuggestionId, result_digest: "d".repeat(64),
        }],
      };
    },
  });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  const jsCreate = fake.vCalls.find((call) => call.strMethod === "POST")?.jsOpts.json;
  check(jsCreate?.activation_policy_digest === "e".repeat(64) && jsCreate.activation_generation === "1",
    "生产外发确认绑定服务端策略和授权代际");
  check(vImports.length === 1 && vImports[0].suggestionIds.join(",") === kSuggestionId,
    "只把可导入的稳定 suggestion_id 交给服务端");
  check(Object.keys(vImports[0]).sort().join(",") === "suggestionIds,taskId,windowId",
    "服务端导入请求不包含浏览器拼出的事件/来源");
  check(h.vApplied.length === 0, "生产导入不再调用本地 overlay");
  check(hook.lifecycle.kind === "result" && hook.lifecycle.items.length === 1,
    "服务端返回的完整草稿展示为已加入草稿");
  check(hook.hasOverlay === false, "服务端已持久化来源时不标记为本地 overlay，不阻止提交");
}

// ============================================================================
// 3. 删除/撤销模拟（现有 events 路径）
// ============================================================================
console.log("hook：删除后 items 消失，撤销后恢复");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const fake = makeApi();
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  const jsBox = h.vApplied[0];

  h.context.events = [];
  hook.noteOverlayRemoved(jsBox.event_id);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(hook.lifecycle.kind === "result" && hook.lifecycle.items.length === 0,
    "删除 AI 事件后 items 消失");
  check(hook.hasOverlay === false, "删除后 overlay 不再阻止提交");

  h.context.events = [jsBox];
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(hook.lifecycle.kind === "result" && hook.lifecycle.items.length === 1,
    "撤销恢复同一盒子后 items 回来");
  check(hook.hasOverlay === true, "撤销后 overlay 重新存在");
}

// ============================================================================
// 4. stale 结果不插入
// ============================================================================
console.log("hook：stale 结果不插入");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const fake = makeApi({ result: mkResult({ applicable: false, stale: true, stale_reason: "源版本已变" }) });
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(hook.lifecycle.kind === "stale", "stale 结果进入 stale");
  check(h.vApplied.length === 0, "stale 结果不调用 overlay");
}

// ============================================================================
// 5. 迟到结果：租约/本地编辑代际变化后忽略
// ============================================================================
console.log("hook：迟到结果在租约/本地编辑代际变化后忽略");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  let fnResolveResult = null;
  const fake = makeApi({
    fnResult: () => new Promise((resolve) => { fnResolveResult = resolve; }),
  });
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  const pRun = hook.authorizeRun(hook.readiness.profile);
  await settle();
  // 租约变化：identity effect 应作废旧轮询。
  h.context.leaseToken = "lease-2";
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  fnResolveResult?.(mkResult());
  await pRun;
  await settle();
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(h.vApplied.length === 0, "租约变化后的迟到结果不插入");
}

{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  let fnResolveResult = null;
  const fake = makeApi({
    fnResult: () => new Promise((resolve) => { fnResolveResult = resolve; }),
  });
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  const pRun = hook.authorizeRun(hook.readiness.profile);
  await settle();
  // 本地编辑代际变化：ready scope 已不同，迟到结果必须被丢弃。
  h.context.localEditGeneration = 1;
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  fnResolveResult?.(mkResult());
  await pRun;
  await settle();
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(h.vApplied.length === 0, "本地草稿代际变化后的迟到结果不插入");
  check(hook.lifecycle.kind === "stale", "代际变化后结果标记 stale（不插入）");
}

console.log("hook：结果 window/task 不匹配不插入");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  const fake = makeApi({ result: mkResult({ window_id: "9".repeat(32) }) });
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(hook.lifecycle.kind === "stale", "window identity 不一致时 stale");
  check(h.vApplied.length === 0, "window identity 不一致时不插入");
}

{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiAnnotationRun } = load("ai/useAiAnnotationRun.ts");
  let fnResolveResult = null;
  const fake = makeApi({
    fnResult: () => new Promise((resolve) => { fnResolveResult = resolve; }),
  });
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiAnnotationRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  const pRun = hook.authorizeRun(hook.readiness.profile);
  await settle();
  h.context.basePublishedVersion = 1;
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  fnResolveResult?.(mkResult());
  await pRun;
  await settle();
  hook = drawHook(useAiAnnotationRun, runtime, h.props);
  check(h.vApplied.length === 0, "提交基准变化后的迟到结果不插入");
  check(hook.lifecycle.kind === "stale", "提交基准变化后结果标记 stale");
}

// ============================================================================
// 6. 结果投影：null 时间/edge_truncated 不自动插入
// ============================================================================
console.log("投影：无时间/窗口边缘候选计为 ignored");
{
  const { React } = createHooks();
  const { load } = makeLoader(React);
  const taskApi = load("ai/taskApi.ts");
  const jsResponse = mkResult({
    items: [
      mkResult().items[0],
      { ...mkResult().items[0], ordinal: 1, suggestion_id: "4".repeat(32),
        source: { suggestion_id: "4".repeat(32) }, start_us: null, end_us: null },
      { ...mkResult().items[0], ordinal: 2, suggestion_id: "5".repeat(32),
        source: { suggestion_id: "5".repeat(32) }, edge_truncated: true },
    ],
  });
  const ctx = {
    projectId: "proj-1", packageId: "c".repeat(32), episode: 0, durationUs: 10_000_000,
    labels: baseContext().labels, existingEvents: [], dismissed: [],
  };
  const jsProjected = await taskApi.projectAnnotationResult(jsResponse, ctx,
    async () => kEventId);
  check(jsProjected.addedEvents.length === 1, "只有合法时间的候选进入盒子");
  check(jsProjected.ignoredCount === 2, "null 时间/edge_truncated 计入 ignored");
}

// ============================================================================
// 6b. 结果投影：无 label_id 的候选靠 note 渲染；非 active 标签仍拒绝
// ============================================================================
console.log("投影：无 label_id 候选可渲染，非 active 标签仍被拒");
{
  const { React } = createHooks();
  const { load } = makeLoader(React);
  const taskApi = load("ai/taskApi.ts");
  const baseItem = mkResult().items[0];
  const ctx = {
    projectId: "proj-1", packageId: "c".repeat(32), episode: 0, durationUs: 10_000_000,
    labels: baseContext().labels, existingEvents: [], dismissed: [],
  };
  const jsNoLabel = mkResult({
    items: [{ ...baseItem, label_id: undefined, label_name: undefined,
              note: "把杯子放到盒子里" }],
  });
  const jsProjected = await taskApi.projectAnnotationResult(jsNoLabel, ctx,
    async () => kEventId);
  const jsEvent = jsProjected.addedEvents[0];
  check(jsProjected.addedEvents.length === 1 && jsEvent.label_id === undefined &&
        jsEvent.note === "把杯子放到盒子里",
    "无 label_id 的候选渲染为事件，片段标签保留在 note");
  check(!Object.prototype.hasOwnProperty.call(jsEvent, "label_id"),
    "无标签候选的事件对象不带 label_id 字段");

  const jsInactive = mkResult({
    items: [{ ...baseItem, label_id: "e".repeat(32), note: "停用标签候选" }],
  });
  let jsErr = null;
  try {
    await taskApi.projectAnnotationResult(jsInactive, ctx, async () => kEventId);
  } catch (err) {
    jsErr = err;
  }
  check(jsErr !== null && jsErr.code === "malformed_event",
    "候选引用非 active 标签仍被拒绝");
}

// ============================================================================
// 7. 真实 event_id 派生与同任务 dismissed 重放
// ============================================================================
console.log("投影：真实 JCS event_id 派生与 dismissed 重放");
{
  const { React } = createHooks();
  const { load } = makeLoader(React);
  const taskApi = load("ai/taskApi.ts");
  const crypto = require("node:crypto");
  const strCanonical = `{"episode_id":"0","package_id":"${"c".repeat(32)}",` +
    `"project_id":"proj-1","suggestion_id":"${kSuggestionId}"}`;
  const strExpected = crypto.createHash("sha256").update(strCanonical, "utf8")
    .digest("hex").slice(0, 32);
  const strDerived = await taskApi.deriveAiEventId(
    "proj-1", "c".repeat(32), "0", kSuggestionId);
  check(strDerived === strExpected, "event_id 派生与 JCS/SHA-256 公式一致");

  const ctx = {
    projectId: "proj-1", packageId: "c".repeat(32), episode: 0, durationUs: 10_000_000,
    labels: baseContext().labels, existingEvents: [],
    dismissed: [{ event_id: strDerived, task_id: kTaskId }],
  };
  const jsReplay = await taskApi.projectAnnotationResult(mkResult(), ctx,
    async () => strDerived);
  check(jsReplay.addedEvents.length === 0 && jsReplay.ignoredCount >= 1,
    "同任务 dismissed 的重复结果不复活盒子");
}

// ============================================================================
// 8. 生产接线静态契约
// ============================================================================
console.log("接线：workspace/page 使用 AI hook 且 overlay 不持久化/不提交");
{
  const strWorkspace = readFileSync(
    join(kRoot, "src", "pages", "annotation", "useAnnotationWorkspace.ts"), "utf8");
  check(/useAiAnnotationRun/.test(strWorkspace) && /applyAiOverlay/.test(strWorkspace),
    "workspace 接入 AI 运行 hook 与 overlay 合入");
  check(/aiHistoryRef\.current\.current\.has\(event\.event_id\)/.test(strWorkspace),
    "草稿自动保存过滤 AI overlay 事件");
  check(/AI 草稿尚未持久化来源/.test(strWorkspace),
    "正式提交在 AI overlay 存在时被阻止");
  const strPage = readFileSync(join(kRoot, "src", "pages", "Annotation.tsx"), "utf8");
  check(/AiAnnotationPanel/.test(strPage) && /ai\.authorizeRun/.test(strPage) &&
        /ai\.hasOverlay/.test(strPage),
    "Annotation 页面渲染 AI 控制/授权入口并提示 overlay 限制");
  const nTools = strPage.indexOf('className="wb-tools"');
  const nPanel = strPage.indexOf("{elAiPanel}");
  check(nTools >= 0 && nPanel > nTools,
    "AI 控制位于底部工具栏 wb-tools 内，不再占用时间轴上方整块面板");
}

// ============================================================================
// 9. overlay tombstone 状态机与 workspace 历史栈清理
// ============================================================================
console.log("overlay：租约丢失保留 tombstone，历史栈清理后才 reset");
{
  const { React } = createHooks();
  const { load } = makeLoader(React);
  const history = load("ai/aiOverlayHistory.ts");
  const jsEvent = { event_id: kEventId };
  let h = history.emptyAiOverlayHistory();
  h = history.addAiOverlayIds(h, [kEventId]);
  check(h.known.has(kEventId) && h.current.has(kEventId), "add AI 后 known/current 均登记");
  let sync = history.syncAiOverlayIds(h, [jsEvent]);
  check(sync.history.current.has(kEventId), "编辑后仍识别为 AI overlay");
  sync = history.syncAiOverlayIds(sync.history, []);
  check(sync.removed.includes(kEventId) && sync.history.known.has(kEventId) &&
        !sync.history.current.has(kEventId), "删除后 current 清空，known tombstone 保留");
  h = history.clearCurrentAiOverlay(sync.history);
  check(h.known.has(kEventId) && !h.current.has(kEventId),
    "租约丢失只清 current，保留 known tombstone");
  sync = history.syncAiOverlayIds(h, [jsEvent]);
  check(sync.history.current.has(kEventId),
    "撤销恢复的事件仍被 tombstone 识别，不会变成普通人工事件");
  h = history.resetAiOverlayHistory();
  check(h.known.size === 0 && h.current.size === 0,
    "claim/切集等历史栈清空后才丢弃 tombstone");
}

console.log("workspace：历史栈清理与 tombstone 保留的静态接线");
{
  const strWorkspace = readFileSync(
    join(kRoot, "src", "pages", "annotation", "useAnnotationWorkspace.ts"), "utf8");
  const nReset = strWorkspace.indexOf("const fnResetAiOverlayState");
  const nClear = strWorkspace.indexOf("const fnClearAiOverlay");
  const strReset = strWorkspace.slice(nReset, nClear);
  const strClear = strWorkspace.slice(nClear, strWorkspace.indexOf("const { episodes"));
  check(/resetAiOverlayHistory/.test(strReset) && /undoRef\.current = \[\]/.test(strReset) &&
        /redoRef\.current = \[\]/.test(strReset),
    "lease/route reset 清空 undo/redo 历史并丢弃 tombstone");
  check(/clearCurrentAiOverlay/.test(strClear) && !/resetAiOverlayHistory/.test(strClear),
    "lease lost 只清 current，保留 known tombstone");
}

if (nFailed > 0) {
  console.error(`\nAI 标注运行契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\nAI 标注运行契约全部通过");
