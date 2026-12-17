// AI QC 分段检查生产 hook / 投影 / 面板的运行时契约测试。
//
// 覆盖：
// - planQcWindow 只生成不裁剪事件的窗口，并明确 not_checked；
// - capability 关闭不 ready/不创建；开启且固定 flow baseline 才 ready；
// - 一次授权后 POST task_kind=QC_ADVISORY，GET 结果按 event_id 投影；
// - 缺失段落 -> NOT_CHECKED，stale -> 全行 STALE，不当作通过；
// - 证据显示与暂停/seek 回调；无批准动作；
// - qc_ref/route 变化后迟到结果丢弃；
// - ReviewWorkbench 仍保留规则 QC/人工审核入口。
// 运行：node web/test_ai_qc_run.mjs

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
    useId() {
      const f = runtime.active;
      const i = f.cursor++;
      if (!f.slots[i]) f.slots[i] = { value: `test-id-${i}` };
      return f.slots[i].value;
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

const jsx = {
  jsx: (type, props) => ({ type, props }),
  jsxs: (type, props) => ({ type, props }),
  Fragment: "fragment",
};
const settle = async (n = 100) => {
  for (let i = 0; i < n; i += 1) await Promise.resolve();
};

function makeLoader(React, vOverrides = []) {
  const cache = new Map();
  const confirmStub = {
    useConfirmAction: () => ({ elConfirm: null, request: async () => false }),
  };
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const module = { exports: {} };
    const req = (name) => {
      // 页面级重依赖（工作台/画面/曲线）按名字替换成可观测替身；AI lane 用真实模块。
      for (const [fnMatch, fnValue] of vOverrides) {
        if (fnMatch(name)) return fnValue(name);
      }
      if (name === "react") return React;
      if (name === "react/jsx-runtime") return jsx;
      if (name.endsWith("components/ConfirmDialog")) return confirmStub;
      if (name.endsWith("aiRunConsent")) return load("ai/aiRunConsent.ts");
      if (name.endsWith("taskApi")) return load("ai/taskApi.ts");
      if (name.endsWith("segmentQc")) return load("ai/segmentQc.ts");
      if (name.endsWith("draftTimeline")) return load("ai/draftTimeline.ts");
      if (name.endsWith("annotation/model")) return load("annotation/model.ts");
      if (name.endsWith("api/keys")) return load("api/keys.ts");
      if (name.endsWith("quality/actionPayload")) return load("quality/actionPayload.ts");
      if (name.endsWith("AiSegmentQcPanel")) return load("ai/AiSegmentQcPanel.tsx");
      if (name.endsWith("useAiQcRun")) return load("ai/useAiQcRun.ts");
      if (name.endsWith("api/client")) {
        return { describeApiError: (e) => String(e instanceof Error ? e.message : e) };
      }
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(compile(strFile), {
      module, exports: module.exports, require: req,
      Date, console, Math, TextEncoder, AbortController, URL,
      crypto: require("node:crypto").webcrypto,
      setTimeout, clearTimeout,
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

const kWindowId = "9".repeat(32);
const kTaskId = "8".repeat(32);
const kLabelId = "e".repeat(32);
const kManifest = "b".repeat(64);
const kCapability = {
  enabled: true, profile_enabled: true, annotation_enabled: false, qc_enabled: true,
  command_version: 27, protocols: ["openai_response"], output_modes: [], limits: {},
  config_revision: 4, base_url: "https://api.r4.codes/v1", model: "gpt-5",
  modalities: ["image", "state"], max_window_us: 60_000_000, max_items: 200,
};
const mkFlow = (jsExtra = {}) => ({
  package_id: "c".repeat(32),
  episode_index: 0,
  round: 2,
  state: "AWAITING_REVIEW",
  submission_id: "sub-1",
  annotation_version: 3,
  annotation_digest: "a".repeat(64),
  generation: 5,
  qc_ref: {
    package_id: "d".repeat(32), version: 2, annotation_digest: "a".repeat(64),
    qc_rule_version: "1", report_sha256: "f".repeat(64),
  },
  ...jsExtra,
});
const mkSeg = (strId, nStart, nEnd, strLabel = "抓取") => ({
  event_id: strId, kind: "interval", label_id: kLabelId, label_name: strLabel,
  start_us: nStart, end_us: nEnd,
});
const kSegments = [
  mkSeg("1".repeat(32), 0, 1_000_000),
  mkSeg("2".repeat(32), 1_000_000, 2_000_000),
  mkSeg("3".repeat(32), 2_000_000, 3_000_000),
];

function makeApi(jsOptions = {}) {
  const vCalls = [];
  let nResult = 0;
  let fnResult = jsOptions.fnResult ?? (() => Promise.resolve(jsOptions.result ?? mkResult()));
  const api = {
    async send(strMethod, strPath, jsOpts = {}) {
      vCalls.push({ strMethod, strPath, jsOpts });
      if (strMethod === "GET" && strPath === "/v1/ai/capability") {
        return jsOptions.capability ?? kCapability;
      }
      if (strMethod === "POST" && strPath === "/v1/ai-tasks") {
        return { task_id: kTaskId, window_id: kWindowId, revision: 1,
                 state: "QUEUED", replayed: false, execution_supported: true };
      }
      if (strMethod === "GET" && strPath === `/v1/ai-tasks/${kTaskId}/result`) {
        nResult += 1;
        return fnResult(nResult);
      }
      throw new Error(`unexpected ${strMethod} ${strPath}`);
    },
    async getVersion() {
      return { package_id: "c".repeat(32), version: 3, state: "published",
               expected_parent_version: 0, latest_version: 3, manifest_digest: kManifest };
    },
  };
  return { api, vCalls, getResultCalls: () => nResult };
}

function mkResult(jsExtra = {}) {
  return {
    task_id: kTaskId, project_id: "proj-1", window_id: kWindowId,
    kind: "QC_ADVISORY", task_state: "SUCCEEDED", window_state: "SUCCEEDED",
    result_ref: { task_id: kTaskId, window_id: kWindowId,
                  result_digest: "d".repeat(64), result_key: "k" },
    result_digest: "d".repeat(64),
    result: {
      schema_version: 2, task_kind: "QC_SEGMENT_REVIEW", episode_id: "0",
      window_id: kWindowId, items: [], limitations: [],
    },
    items: [
      { ordinal: 0, finding_id: "4".repeat(32), event_id: kSegments[0].event_id,
        status: "SUPPORTED", conclusion: "边界与标签一致", recommendation: null,
        confidence: 0.7, start_us: 0, end_us: 1_000_000,
        evidence_refs: [{ evidence_id: "ev-1", sha256: "c".repeat(64), time_us: 1200,
                          locator: { camera_key: "head" } }] },
      { ordinal: 1, finding_id: "5".repeat(32), event_id: kSegments[1].event_id,
        status: "PROBLEM", conclusion: "起点偏晚", recommendation: "复核起点边界",
        confidence: 0.8, start_us: 1_000_000, end_us: 2_000_000,
        evidence_refs: [{ evidence_id: "ev-2", sha256: "c".repeat(64), time_us: 2200 }] },
      { ordinal: 2, finding_id: "6".repeat(32), event_id: kSegments[2].event_id,
        status: "INSUFFICIENT_EVIDENCE", conclusion: "遮挡导致证据不足",
        recommendation: null, confidence: null, start_us: 2_000_000, end_us: 3_000_000,
        evidence_refs: [] },
    ],
    applicable: true, stale: false, stale_reason: null,
    ...jsExtra,
  };
}

function makeProps(mut) {
  const props = {
    api: mut.api,
    packageId: "c".repeat(32),
    version: 2,
    episode: 0,
    durationUs: 10_000_000,
    flow: mut.flow ?? mkFlow(),
    segments: mut.segments ?? kSegments,
    leaseToken: "lease-review",
    bHasLease: true,
    bCanRun: true,
    pollIntervalMs: 0,
    fnSleep: async () => {},
    readinessTimeoutMs: mut.readinessTimeoutMs,
  };
  return { props };
}

async function bootHook(Hook, runtime, props) {
  let hook = drawHook(Hook, runtime, props);
  await settle();
  hook = drawHook(Hook, runtime, props);
  return hook;
}

// ============================================================================
// 1. 窗口只完整包含段落，不裁剪
// ============================================================================
console.log("窗口：不裁剪事件并显示 not checked");
{
  const { React } = createHooks();
  const { load } = makeLoader(React);
  const taskApi = load("ai/taskApi.ts");
  const vSegments = [
    mkSeg("1".repeat(32), 0, 1_000_000),
    mkSeg("2".repeat(32), 1_000_000, 2_000_000),
    mkSeg("3".repeat(32), 59_000_000, 61_000_000),
    mkSeg("4".repeat(32), 61_000_000, 62_000_000),
  ];
  const plan = taskApi.planQcWindow(vSegments, 120_000_000, 60_000_000);
  check(plan.bSafe === true && plan.end_us === 59_000_000,
    "跨 60s 边界的事件不被截断，窗口止于安全边界");
  check(plan.included.length === 2 && plan.not_checked_count === 2,
    "只完整包含安全边界内的段落，未检查数明确");
  const noSafe = taskApi.planQcWindow([mkSeg("5".repeat(32), 5_000_000, 70_000_000)],
    120_000_000, 60_000_000);
  check(noSafe.bSafe === false, "无法无裁剪覆盖时不允许创建窗口");
}

// ============================================================================
// 2. capability 关闭 / ready
// ============================================================================
console.log("hook：QC capability 关闭不 ready");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fake = makeApi({ capability: { ...kCapability, enabled: false, qc_enabled: false } });
  const h = makeProps({ api: fake.api });
  const hook = await bootHook(useAiQcRun, runtime, h.props);
  check(hook.bFeatureAvailable === false, "QC capability 关闭不标记可用");
  check(hook.readiness.kind === "not_ready", "关闭时不伪造 ready");
  check(fake.vCalls.every((call) => !call.strPath.includes("ai-tasks")),
    "关闭时不创建 QC 任务");
}

console.log("hook：固定 baseline 后 ready");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fake = makeApi();
  const h = makeProps({ api: fake.api });
  const hook = await bootHook(useAiQcRun, runtime, h.props);
  check(hook.bFeatureAvailable === true, "QC capability 开启且字段齐全");
  check(hook.readiness.kind === "ready", "submission/round/qc_ref 基线齐全时 ready");
  check(hook.scopeNote !== null && hook.scopeNote.includes("未检查 0 段"),
    "ready 显示精确窗口与未检查数");
}

// ============================================================================
// 3. 授权 -> 创建 QC -> 结果投影/中文状态/证据
// ============================================================================
console.log("hook：授权创建 QC、缺失段落与证据");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const { AiSegmentQcPanel } = load("ai/AiSegmentQcPanel.tsx");
  const fake = makeApi();
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiQcRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiQcRun, runtime, h.props);
  const jsCreate = fake.vCalls.find((call) => call.strMethod === "POST");
  check(jsCreate !== undefined && jsCreate.jsOpts.json.task_kind === "QC_ADVISORY" &&
        jsCreate.jsOpts.json.outbound_consent === true &&
        jsCreate.jsOpts.json.start_us === 0 && jsCreate.jsOpts.json.end_us === 10_000_000,
    "创建体为 QC_ADVISORY + 显式 consent + 精确窗口");
  check(hook.rows.length === 3, "结果覆盖三个固定段落");
  check(hook.rows[0].conclusion === "SUPPORTED" &&
        hook.rows[1].conclusion === "PROBLEM" &&
        hook.rows[2].conclusion === "INSUFFICIENT_EVIDENCE",
    "三条状态按 event_id 精确投影");
  check(hook.rows.every((row) => row.state === "CURRENT"), "当前结果不是 stale");
  check(hook.rows[0].seek_us === 1200 && hook.rows[0].evidence.length === 1,
    "证据 locator 保留 time_us");

  // 缺一段：结果只有前两条时应显示 NOT_CHECKED。
  const jsMissing = mkResult({ items: mkResult().items.slice(0, 2) });
  const vMissingRows = load("ai/taskApi.ts").projectQcResult(jsMissing, kSegments);
  check(vMissingRows[2].conclusion === "NOT_CHECKED" &&
        vMissingRows[2].message.includes("不能视为通过"),
    "缺失段落显示未检查，不当作通过");

  let nSeek = -1;
  const tree = drawHook(AiSegmentQcPanel, runtime, {
    rows: hook.rows,
    onSeekEvidence: (nTime) => { nSeek = nTime; },
    runReadiness: hook.readiness,
  });
  const vText = [];
  const walk = (node) => {
    if (node === null || node === undefined || typeof node === "boolean") return;
    if (typeof node === "string" || typeof node === "number") { vText.push(String(node)); return; }
    if (Array.isArray(node)) { node.forEach(walk); return; }
    if (typeof node === "object") walk(node.props?.children);
  };
  walk(tree);
  const strText = vText.join("");
  check(strText.includes("支持") && strText.includes("发现问题") &&
        strText.includes("证据不足"), "面板显示中文状态");
  const vButtons = [];
  const collectButtons = (node) => {
    if (node === null || node === undefined || typeof node !== "object") return;
    if (Array.isArray(node)) { node.forEach(collectButtons); return; }
    if (node.type === "button") vButtons.push(node);
    collectButtons(node.props?.children);
  };
  collectButtons(tree);
  const jsSeek = vButtons.find((node) => {
    const out = []; const walkBtn = (n) => {
      if (n === null || n === undefined || typeof n === "boolean") return;
      if (typeof n === "string" || typeof n === "number") { out.push(String(n)); return; }
      if (Array.isArray(n)) { n.forEach(walkBtn); return; }
      walkBtn(n.props?.children);
    };
    walkBtn(node); return out.join("").trim() === "定位";
  });
  check(jsSeek !== undefined, "证据有定位按钮");
  jsSeek.props.onClick();
  check(nSeek === 1200, "定位走注入 pause/seek 回调");
  check(!vButtons.some((node) => {
    const out = []; const walkBtn = (n) => {
      if (n === null || n === undefined || typeof n === "boolean") return;
      if (typeof n === "string" || typeof n === "number") { out.push(String(n)); return; }
      if (Array.isArray(n)) { n.forEach(walkBtn); return; }
      walkBtn(n.props?.children);
    };
    walkBtn(node); return /通过|批准|APPROVED|PASS/.test(out.join(""));
  }), "AI QC 结果没有批准动作");
}

// ============================================================================
// 4. stale 结果与迟到结果
// ============================================================================
console.log("hook：stale 不显示为当前通过");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fake = makeApi({ result: mkResult({ applicable: false, stale: true,
    stale_reason: "当前 submission/round/qc_ref 已变化" }) });
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiQcRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiQcRun, runtime, h.props);
  check(hook.rows.length === 3 && hook.rows.every((row) => row.state === "STALE"),
    "stale 行全部标记已过期");
  check(hook.staleNotice !== null, "stale 有明确提示");
}

console.log("hook：qc_ref 变化后的迟到结果丢弃");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  let fnResolve = null;
  const fake = makeApi({ fnResult: () => new Promise((resolve) => { fnResolve = resolve; }) });
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiQcRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  const pRun = hook.authorizeRun(hook.readiness.profile);
  await settle();
  // 固定 baseline 的 qc_ref 摘要变化：异步作废旧轮询。
  h.props.flow = mkFlow({
    qc_ref: { ...mkFlow().qc_ref, report_sha256: "e".repeat(64) },
  });
  hook = drawHook(useAiQcRun, runtime, h.props);
  fnResolve?.(mkResult());
  await pRun;
  await settle();
  hook = drawHook(useAiQcRun, runtime, h.props);
  check(hook.rows.length === 0, "qc_ref 变化后的迟到结果不展示");
}

console.log("hook：路由/版本变化后旧 QC 结果失效");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fake = makeApi();
  const h = makeProps({ api: fake.api });
  let hook = await bootHook(useAiQcRun, runtime, h.props);
  if (hook.readiness.kind !== "ready") throw new Error("not ready");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiQcRun, runtime, h.props);
  check(hook.rows.length === 3, "切换前有结果");
  h.props.version = 5;
  hook = drawHook(useAiQcRun, runtime, h.props);
  await settle();
  hook = drawHook(useAiQcRun, runtime, h.props);
  check(hook.rows.length === 0, "路由/版本变化后旧结果立即失效");
}

// ============================================================================
// 6. 阻塞原因：capability 既有字段 → 原因码 + 可执行下一步（不创建任务）
// ============================================================================
const collectText = (node, out = []) => {
  if (node === null || node === undefined || typeof node === "boolean") return out;
  if (typeof node === "string" || typeof node === "number") { out.push(String(node)); return out; }
  if (Array.isArray(node)) { node.forEach((item) => collectText(item, out)); return out; }
  if (typeof node === "object") collectText(node.props?.children, out);
  return out;
};
const collectButtons = (node, out = []) => {
  if (node === null || node === undefined || typeof node !== "object") return out;
  if (Array.isArray(node)) { node.forEach((item) => collectButtons(item, out)); return out; }
  if (node.type === "button") out.push(node);
  collectButtons(node.props?.children, out);
  return out;
};
const buttonLabel = (node) => {
  const out = [];
  collectText(node, out);
  return out.join("").trim();
};
const findElements = (node, fnPred, out = []) => {
  if (node === null || node === undefined || typeof node !== "object") return out;
  if (Array.isArray(node)) { node.forEach((item) => findElements(item, fnPred, out)); return out; }
  if (fnPred(node)) out.push(node);
  findElements(node.props?.children, fnPred, out);
  return out;
};

console.log("hook：服务端阻塞原因码映射成可执行下一步，且不创建任务");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const { AiSegmentQcPanel } = load("ai/AiSegmentQcPanel.tsx");

  const fake = makeApi({ capability: {
    ...kCapability, enabled: false, qc_enabled: false,
    execution_blocker: "ai_endpoint_profile_not_configured",
  } });
  const h = makeProps({ api: fake.api });
  const hook = await bootHook(useAiQcRun, runtime, h.props);
  check(hook.readiness.kind === "not_ready", "能力关闭时保持 not_ready");
  check(hook.readiness.code === "ai_endpoint_profile_not_configured",
    "not_ready 带服务端稳定原因码");
  check(typeof hook.readiness.hint === "string" &&
        hook.readiness.hint.includes("保存 AI 端点/模型配置"),
    "原因码映射成可执行的下一步");
  check(fake.vCalls.every((call) => !call.strPath.includes("ai-tasks")),
    "阻塞时不创建 QC 任务");

  const tree = drawHook(AiSegmentQcPanel, runtime, {
    rows: [], runReadiness: hook.readiness, onAuthorizeRun: hook.authorizeRun,
  });
  const strText = collectText(tree).join("");
  check(strText.includes("AI 分段质检"), "能力关闭时面板仍渲染");
  check(strText.includes("AI 能力未对当前项目启用") &&
        hook.readiness.code === "ai_endpoint_profile_not_configured",
    "面板展示不可用说明并保留稳定原因码");
  check(strText.includes("保存 AI 端点/模型配置"),
    "面板展示可执行下一步");
  check(!collectButtons(tree).some((node) => buttonLabel(node).includes("启动")),
    "未就绪时不出现启动入口");
  check(!collectText(tree).some(() => false) &&
        !JSON.stringify(collectButtons(tree)).includes("href"),
    "不拼任何管理入口链接");
}
{
  // execution_blocker 也可能是 {code, message}；每个场景用独立 hook 运行时。
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fakeObject = makeApi({ capability: {
    ...kCapability, enabled: false, qc_enabled: false,
    execution_blocker: { code: "ai_worker_not_registered", message: "没有可用 Worker" },
  } });
  const hObject = makeProps({ api: fakeObject.api });
  const hookObject = await bootHook(useAiQcRun, runtime, hObject.props);
  check(hookObject.readiness.code === "ai_worker_not_registered" &&
        hookObject.readiness.hint.includes("登记可用的推理 Worker"),
    "对象形状的阻塞原因同样映射下一步");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fakeUnknown = makeApi({ capability: {
    ...kCapability, enabled: false, qc_enabled: false,
    execution_blocker: "ai_brand_new_blocker",
  } });
  const hUnknown = makeProps({ api: fakeUnknown.api });
  const hookUnknown = await bootHook(useAiQcRun, runtime, hUnknown.props);
  check(hookUnknown.readiness.code === "ai_brand_new_blocker" &&
        hookUnknown.readiness.hint.includes("需由平台管理员处理"),
    "未知原因码不臆造入口，只说明需要平台管理员处理");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  // execution_supported=false：即使 enabled/qc_enabled 为真也不 ready、不创建。
  const fakeUnsupported = makeApi({ capability: {
    ...kCapability, execution_supported: false,
  } });
  const hUnsupported = makeProps({ api: fakeUnsupported.api });
  const hookUnsupported = await bootHook(useAiQcRun, runtime, hUnsupported.props);
  check(hookUnsupported.readiness.kind === "not_ready",
    "服务端未开放执行时不 ready");
  check(hookUnsupported.readiness.hint !== null &&
        hookUnsupported.readiness.hint.includes("AI 标注可用并不代表分段质检可用"),
    "未开放执行时说明 AI 标注可用不等于分段质检可用");
  await hookUnsupported.authorizeRun({});
  await settle();
  check(fakeUnsupported.vCalls.every((call) => !call.strPath.includes("ai-tasks")),
    "未开放执行时 authorizeRun 也不创建任务");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  // enabled=true + qc_enabled=false：必须明说 AI 标注可用 ≠ 分段质检可用。
  const fakeAnnotationOnly = makeApi({ capability: {
    ...kCapability, qc_enabled: false,
  } });
  const hAnnotationOnly = makeProps({ api: fakeAnnotationOnly.api });
  const hookAnnotationOnly = await bootHook(useAiQcRun, runtime, hAnnotationOnly.props);
  check(hookAnnotationOnly.readiness.kind === "not_ready" &&
        hookAnnotationOnly.readiness.reason.includes("AI 标注可用并不代表 AI 分段质检可用"),
    "只开标注时明确说明标注可用不代表质检可用");
  check(hookAnnotationOnly.bFeatureAvailable === false,
    "只开标注时不标记 QC 可用");
  await hookAnnotationOnly.authorizeRun({});
  await settle();
  check(fakeAnnotationOnly.vCalls.every((call) => !call.strPath.includes("ai-tasks")),
    "只开标注时不创建 QC 任务");
}
{
  console.log("hook：标志位全为真但服务端给出阻塞原因时仍 not_ready");
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const { AiSegmentQcPanel } = load("ai/AiSegmentQcPanel.tsx");
  // enabled/qc_enabled 都为真，但 capability 仍带 execution_blocker：
  // readiness 必须与 authorizeRun 的拒绝保持一致（不出现可点的启动入口）。
  const fake = makeApi({ capability: {
    ...kCapability, execution_blocker: "ai_worker_not_registered",
  } });
  const h = makeProps({ api: fake.api });
  const hook = await bootHook(useAiQcRun, runtime, h.props);
  check(hook.readiness.kind === "not_ready",
    "标志位为真但有阻塞原因时 readiness 为 not_ready");
  check(hook.readiness.code === "ai_worker_not_registered" &&
        typeof hook.readiness.hint === "string",
    "not_ready 带服务端原因码与下一步");
  const tree = drawHook(AiSegmentQcPanel, runtime, {
    rows: [], runReadiness: hook.readiness, onAuthorizeRun: hook.authorizeRun,
  });
  check(!collectButtons(tree).some((node) => buttonLabel(node).includes("启动")),
    "有阻塞原因时不出现启动入口（与 authorizeRun 拒绝一致）");
  await hook.authorizeRun({});
  await settle();
  check(fake.vCalls.every((call) => !call.strPath.includes("ai-tasks")),
    "有阻塞原因时 authorizeRun 不创建任务");
}

// ============================================================================
// 7. 真实页面回归：ReviewWorkbench 能力关闭/无结果行仍渲染面板且不创建任务
// ============================================================================
function makeWorkspaceStub(jsFlow) {
  return {
    quality: { bEnabled: true, jsFlow, strError: null, accept: () => {}, refresh: async () => {} },
    leaseToken: "lease-review", clearLease: () => {},
    status: { enabled: true },
    error: null, note: null, setNote: () => {},
    busy: false,
    episodes: [{ episode_index: 0, frame_count: 100, duration_us: 10_000_000 }],
    labels: [],
    playhead: 0, setCurrentUs: () => {},
    confirmation: { message: null, resolve: () => {} },
    playing: false, setPlaying: () => {},
    focusedKey: null, setFocusedKey: () => {},
    readOnlyReason: null, leaseWarning: null,
    submitState: { kind: "idle" },
    bNavFrozen: false, canEdit: true, bHasLease: true, bReady: true,
    durationUs: 10_000_000,
    saver: { state: "idle", error: null },
    updateEpisode: () => {},
    cameraRef: { current: null },
    seekTo: () => {},
    doClaim: async () => {},
    doReview: () => {}, doSubmit: () => {},
    feeds: [], strSaveLabel: "已保存",
    episodeRecord: { outcome: "pass" },
    events: kSegments, frames: null,
    setAuxDirty: () => {},
    readError: null,
  };
}

async function renderRealWorkbench(jsWorkspace, fake) {
  const { React, runtime } = createHooks();
  const vOverrides = [
    [(name) => name.includes("useAnnotationWorkspace"),
      () => ({ useAnnotationWorkspace: () => jsWorkspace })],
    [(name) => name.includes("useReviewCurves"),
      () => ({ useReviewCurves: () => ({ kind: "hidden" }) })],
    [(name) => name.includes("WorkflowEpisodePanel"),
      () => ({ WorkflowEpisodePanel: (props) => ({ type: "WorkflowEpisodePanel", props }) })],
    [(name) => name.includes("PlaybackViews"),
      () => ({
        PlaybackCameras: (props) => ({ type: "PlaybackCameras", props }),
        PlaybackTimeline: (props) => ({ type: "PlaybackTimeline", props }),
      })],
    [(name) => name.includes("annotation/QcPanel"),
      () => ({ QcPanel: (props) => ({ type: "QcPanel", props }) })],
    [(name) => name.includes("ReviewCurvesPanel"),
      () => ({ ReviewCurvesPanel: (props) => ({ type: "ReviewCurvesPanel", props }) })],
  ];
  const { load } = makeLoader(React, vOverrides);
  const { ReviewWorkbenchPage } = load("pages/ReviewWorkbench.tsx");
  const { AiSegmentQcPanel } = load("ai/AiSegmentQcPanel.tsx");
  const props = {
    api: fake.api, packageId: "c".repeat(32), version: 2, episode: 0,
    onBack: () => {}, onEpisodeChange: () => {},
  };
  let page = drawHook(ReviewWorkbenchPage, runtime, props);
  await settle();
  page = drawHook(ReviewWorkbenchPage, runtime, props);
  // 页面只产出面板元素；再把真实面板按它收到的 props 渲染出来断言文案/按钮。
  const vPanels = findElements(page, (node) => node.type === AiSegmentQcPanel);
  const panelTree = vPanels.length > 0 ? drawHook(AiSegmentQcPanel, runtime, vPanels[0].props) : null;
  return { page, panelTree, nPanels: vPanels.length, panelProps: vPanels[0]?.props };
}

console.log("接线：真实 ReviewWorkbench 在能力关闭/无结果行时仍显示 AI 质检且不创建任务");
{
  const fake = makeApi({ capability: {
    ...kCapability, enabled: false, qc_enabled: false,
    execution_blocker: "ai_feature_disabled",
  } });
  const { nPanels, panelProps, panelTree } =
    await renderRealWorkbench(makeWorkspaceStub(mkFlow()), fake);
  check(nPanels === 1,
    "能力关闭且没有结果行时审核工作台仍渲染 AI 质检面板");
  check(panelProps?.rows?.length === 0 && panelProps?.runReadiness?.kind === "not_ready",
    "面板收到空结果行与 not_ready 就绪状态");
  const strText = collectText(panelTree).join("");
  check(strText.includes("AI 分段质检"), "真实面板渲染出标题与说明");
  check(panelProps?.runReadiness?.code === "ai_feature_disabled" &&
        strText.includes("AI 能力未对当前项目启用"),
    "面板如实给出不可用原因与说明");
  check(strText.includes("本项目当前没有获得 AI 能力授权"),
    "关闭文案按本项目授权说明，不声称生产路径不存在");
  check(!strText.includes("没有 AI 分段质检的激活路径"),
    "不声称生产 QC 路径不存在（CV35 已真实存在）");
  check(!strText.includes("开启它") || !strText.includes("可运行"),
    "不暗示打开旧隔离开关即可让分段质检可运行");
  check(!collectButtons(panelTree).some((node) => buttonLabel(node).includes("启动")),
    "能力关闭时不出现启动入口");
  check(fake.vCalls.every((call) => !call.strPath.includes("ai-tasks")),
    "能力关闭时不创建 QC 任务");
}
{
  console.log("接线：真实 ReviewWorkbench 能力开启时出现启动入口，确认前不创建任务");
  const fake = makeApi();
  const { nPanels, panelProps, panelTree, page } = await renderRealWorkbench(makeWorkspaceStub(mkFlow()), fake);
  check(nPanels === 1, "能力开启时同样挂载同一个面板");
  const strText = collectText(panelTree).join("");
  const elCameras = findElements(page, (node) =>
    typeof node.type === "function" && node.type.name === "PlaybackCameras")[0];
  const vStartButtons = collectButtons(panelTree).filter((node) =>
    buttonLabel(node) === "启动 AI 质检");
  check(strText.includes("AI 分段质检") && vStartButtons.length === 1 &&
        elCameras?.props?.extraControls === undefined &&
        Array.isArray(panelProps?.runWindows),
    "能力开启且基线固定时面板展示启动 AI 质检入口并传递 runWindows（结果行仍为空）");
  check(fake.vCalls.every((call) => !call.strPath.includes("ai-tasks")),
    "未完成外发确认前不创建 QC 任务");
}


/** 生产 QC 需要两段异步（capability → 固定版本事件）：多画几轮让两者都落地。 */
async function bootProductionHook(Hook, runtime, props) {
  let hook = drawHook(Hook, runtime, props);
  for (let i = 0; i < 4; i += 1) {
    await settle();
    hook = drawHook(Hook, runtime, props);
  }
  return hook;
}

// ============================================================================
// 9. 生产 QC（CV35）：确定性多窗、逐窗授权、非零起点、精确基线/租约
// ============================================================================
const kEpisodeSegments = [
  mkSeg("1".repeat(32), 2_512_000, 5_011_000),
  mkSeg("2".repeat(32), 6_807_000, 9_507_000),
  mkSeg("3".repeat(32), 9_507_000, 11_510_000),
  mkSeg("4".repeat(32), 11_510_000, 13_488_000),
];
// 生产 capability：只给 qc_* 权威上限与激活元数据（不带 common max_window_us/max_items）。
const kProductionCapability = {
  enabled: true, profile_enabled: true, annotation_enabled: true, qc_enabled: true,
  command_version: 27, protocols: ["openai_chat_completions"], output_modes: [], limits: {},
  config_revision: 4, base_url: "https://api.r4.codes/v1", model: "deepseek-v4.1-flash",
  modalities: ["image"],
  qc_activation_policy_digest: "p".repeat(64),
  qc_activation_generation: "3",
  qc_camera_key: "head",
  qc_max_window_us: 5_000_000,
  qc_max_items: 3,
};

function mkWindowResult(strTaskId, strWindowId, vSegs, jsExtra = {}) {
  return {
    task_id: strTaskId, project_id: "proj-1", window_id: strWindowId,
    kind: "QC_ADVISORY", task_state: "SUCCEEDED", window_state: "SUCCEEDED",
    result_ref: { task_id: strTaskId, window_id: strWindowId,
                  result_digest: "d".repeat(64), result_key: "k" },
    result_digest: "d".repeat(64),
    result: {
      schema_version: 2, task_kind: "QC_SEGMENT_REVIEW", episode_id: "0",
      window_id: strWindowId, items: [], limitations: [],
    },
    items: vSegs.map((ev, nIndex) => ({
      ordinal: nIndex, finding_id: (nIndex + 1).toString(16).padStart(32, "0"),
      event_id: ev.event_id, status: "SUPPORTED", conclusion: "边界与标签一致",
      recommendation: null, confidence: 0.7, start_us: ev.start_us, end_us: ev.end_us,
      evidence_refs: [{ evidence_id: `ev-${nIndex}`, sha256: "c".repeat(64),
                        time_us: ev.start_us + 1000 }],
    })),
    applicable: true, stale: false, stale_reason: null,
    ...jsExtra,
  };
}

/** 生产 API 替身：按后端严格交集规则决定任务实际收到哪些段落。 */
function makeProductionApi(jsOptions = {}) {
  const vCalls = [];
  const mapTasks = new Map();
  let nCreate = 0;
  const vPinned = jsOptions.pinnedEvents ?? kEpisodeSegments;
  const api = {
    scopeId: "scope-prod",
    async send(strMethod, strPath, jsOpts = {}) {
      vCalls.push({ strMethod, strPath, jsOpts });
      if (strMethod === "GET" && strPath === "/v1/ai/capability") {
        return jsOptions.capability ?? kProductionCapability;
      }
      if (strMethod === "POST" && strPath === "/v1/ai-tasks") {
        nCreate += 1;
        const strTaskId = String(nCreate).repeat(32);
        const strWindowId = String(nCreate + 4).repeat(32);
        const jsBody = jsOpts.json;
        const vSegs = vPinned.filter((ev) =>
          jsOptions.capability?.qc_scope === "episode_sync" && ev.kind === "point"
            ? ev.start_us >= jsBody.start_us && ev.start_us < jsBody.end_us
            : ev.end_us > jsBody.start_us && ev.start_us < jsBody.end_us);
        mapTasks.set(strTaskId, { strWindowId, vSegs });
        return { task_id: strTaskId, window_id: strWindowId, revision: 1,
                 state: "QUEUED", replayed: false, execution_supported: true };
      }
      const jsMatch = /^\/v1\/ai-tasks\/(.+)\/result$/.exec(strPath);
      if (strMethod === "GET" && jsMatch !== null) {
        const jsTask = mapTasks.get(jsMatch[1]);
        if (jsTask === undefined) throw new Error(`unknown task ${jsMatch[1]}`);
        if (jsOptions.fnResult !== undefined) {
          return jsOptions.fnResult(jsMatch[1], jsTask);
        }
        return mkWindowResult(jsMatch[1], jsTask.strWindowId, jsTask.vSegs);
      }
      throw new Error(`unexpected ${strMethod} ${strPath}`);
    },
    async getVersion() {
      return { package_id: "c".repeat(32), version: 3, state: "published",
               expected_parent_version: 0, latest_version: 3, manifest_digest: kManifest };
    },
    // 固定已发布版本的单集视图（生产 QC 唯一段落来源）。
    async getAnnotationEpisode(strPackageId, nVersion, nEpisodeIndex) {
      vCalls.push({ strMethod: "GET-EPISODE", strPath: "annotation-episode",
                    jsOpts: { strPackageId, nVersion, nEpisodeIndex } });
      if (jsOptions.fnEpisode !== undefined) {
        return jsOptions.fnEpisode(strPackageId, nVersion, nEpisodeIndex);
      }
      return { package_id: strPackageId, version: nVersion, episode_index: nEpisodeIndex,
               published_version: nVersion, events: vPinned };
    },
  };
  return { api, vCalls, getCreateCount: () => nCreate };
}

function makeProductionProps(mut) {
  return {
    api: mut.api,
    packageId: "c".repeat(32),
    version: 2,
    episode: 0,
    durationUs: mut.durationUs ?? 20_000_000,
    flow: mut.flow ?? mkFlow(),
    segments: mut.segments ?? kEpisodeSegments,
    leaseToken: "lease-review",
    bHasLease: true,
    bCanRun: true,
    pollIntervalMs: 0,
    fnSleep: async () => {},
  };
}

console.log("窗口规划：真实 episode 区间在 5s/3 条上限下全部可选且不裁剪");
{
  const { React } = createHooks();
  const { load } = makeLoader(React);
  const taskApi = load("ai/taskApi.ts");
  const plan = taskApi.planQcWindows(kEpisodeSegments, 20_000_000, 5_000_000, 3);
  const vCovered = plan.windows.flatMap((w) => w.included.map((ev) => ev.event_id));
  check(plan.windows.length >= 2, "超过单窗上限时划分为多个窗口");
  check(vCovered.length === 4 && new Set(vCovered).size === 4,
    "四个真实段落全部可选，且各属一个窗口（分区，不重复）");
  check(plan.uncheckable.length === 0, "本集没有无法覆盖的段落");
  check(plan.windows.every((w) => w.end_us - w.start_us <= 5_000_000 && w.included.length <= 3),
    "每个窗口满足权威 qc_max_window_us 与 qc_max_items");
  check(plan.windows.every((w) => w.start_us > 0), "生产窗口起点不为 0");
  const bExact = plan.windows.every((w) => {
    const vBackend = kEpisodeSegments.filter((ev) =>
      taskApi.qcWindowContains(ev, w.start_us, w.end_us));
    return vBackend.length === w.included.length &&
      vBackend.every((ev) => w.included.some((m) => m.event_id === ev.event_id));
  });
  check(bExact, "后端严格交集收到的段落恰好等于窗口完整包含的段落（不裁剪、不多收）");
  // 点事件压在边界上会被后端排除：能垫进窗口就垫，垫不进去就不声称覆盖。
  const vPoint = [mkSeg("7".repeat(32), 5_000_000, 5_000_000)];
  const planPoint = taskApi.planQcWindows(vPoint, 20_000_000, 5_000_000, 3);
  check(planPoint.windows.length === 1 && planPoint.uncheckable.length === 0,
    "窗口内部的点事件用 ±1µs 安全边界垫进窗口");
  check(planPoint.windows.length === 1 &&
        planPoint.windows[0].start_us < 5_000_000 &&
        planPoint.windows[0].end_us > 5_000_000 &&
        taskApi.qcWindowContains(vPoint[0], planPoint.windows[0].start_us,
          planPoint.windows[0].end_us),
    "垫后的点严格落在窗口内部（后端起点/终点都排除点）");
  const vPointAtZero = [mkSeg("8".repeat(32), 0, 0)];
  const planZero = taskApi.planQcWindows(vPointAtZero, 20_000_000, 5_000_000, 3);
  check(planZero.windows.length === 0 && planZero.uncheckable.length === 1,
    "无法垫进窗口的点（起点 0）不声称覆盖");
  // 点正好压在某个区间端点上：垫进相邻窗口，且不裁剪该区间。
  const vMixed = [
    mkSeg("9".repeat(32), 2_000_000, 4_000_000),
    mkSeg("a".repeat(32), 4_000_000, 4_000_000),
  ];
  const planMixed = taskApi.planQcWindows(vMixed, 20_000_000, 5_000_000, 3);
  check(planMixed.uncheckable.length === 0 &&
        planMixed.windows.every((w) => {
          const vBackend = vMixed.filter((ev) =>
            taskApi.qcWindowContains(ev, w.start_us, w.end_us));
          return vBackend.length === w.included.length &&
            vBackend.every((ev) => w.included.some((m) => m.event_id === ev.event_id));
        }),
    "点压在区间端点上时仍不裁剪、后端收到的与窗口声明一致");
}

console.log("生产 QC：逐窗授权、非零起点、精确基线/租约与跨窗保留");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fake = makeProductionApi();
  const props = makeProductionProps({ api: fake.api });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.windows.length === 3, "提供三个可选择窗口");
  const jsFirst = hook.windows[0];
  check(jsFirst.start_us > 0 && hook.selectedWindowId === jsFirst.window_id,
    "默认选中第一个窗口且起点非零");
  check(hook.readiness.kind === "ready", "生产基线齐全时 ready（不要求 common max_window_us）");
  const jsProfile = hook.readiness.profile;
  check(jsProfile.window_id === jsFirst.window_id &&
        jsProfile.activation_generation === "3" &&
        jsProfile.activation_policy_digest === "p".repeat(64) &&
        jsProfile.camera_key === "head",
    "pin/consent scope 带所选窗口与激活元数据");

  await hook.authorizeRun(jsProfile);
  hook = drawHook(useAiQcRun, runtime, props);
  const jsCreate = fake.vCalls.find((call) => call.strMethod === "POST");
  const jsBody = jsCreate.jsOpts.json;
  check(jsBody.task_kind === "QC_ADVISORY" && jsBody.outbound_consent === true,
    "创建体为 QC_ADVISORY + 显式 consent");
  check(jsBody.start_us === jsFirst.start_us && jsBody.end_us === jsFirst.end_us &&
        jsBody.start_us > 0,
    "创建体使用所选窗口（非零起点）");
  check(jsBody.activation_policy_digest === "p".repeat(64) &&
        jsBody.activation_generation === "3",
    "创建体原样带激活元数据");
  check(JSON.stringify(jsBody.qc_target) === JSON.stringify({
    submission_id: "sub-1", round: 2, annotation_digest: "a".repeat(64),
    qc_ref_sha256: "f".repeat(64),
  }), "qc_target 为精确 submission/round/digest/qc_ref 基线");
  check(jsBody.lease_token === "lease-review", "创建体带当前审核租约");
  check(hook.rows.length === 4, "运行后每个已提交段落都有一行");
  const jsRowOf = (strId) => hook.rows.find((row) => row.event_id === strId);
  check(jsRowOf(kEpisodeSegments[0].event_id).conclusion === "SUPPORTED",
    "窗口内段落按 event_id 精确投影");
  check(hook.rows.filter((row) => row.conclusion === "NOT_CHECKED").length === 3,
    "未运行窗口的段落显示未检查，不当作通过");
  check(hook.coverageNote !== null && hook.coverageNote.includes("不代表整集已全部检查"),
    "覆盖说明不暗示未达成的覆盖");

  // 换窗：新的 consent scope；已校验的当前行跨窗保留。
  hook.selectWindow(hook.windows[1].window_id);
  hook = drawHook(useAiQcRun, runtime, props);
  check(hook.readiness.kind === "ready" &&
        hook.readiness.profile.window_id === hook.windows[1].window_id,
    "换窗后按新窗口重新就绪");
  check(hook.readiness.profile.consent_scope_id !== jsProfile.consent_scope_id,
    "换窗即新的 consent scope（需重新确认）");
  check(jsRowOf(kEpisodeSegments[0].event_id).conclusion === "SUPPORTED",
    "换窗不丢失已校验的当前行");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiQcRun, runtime, props);
  const vSecond = fake.vCalls.filter((call) => call.strMethod === "POST");
  check(vSecond.length === 2 && vSecond[1].jsOpts.json.start_us === hook.windows[1].start_us,
    "第二个窗口单独创建任务");
  check(jsRowOf(kEpisodeSegments[0].event_id).conclusion === "SUPPORTED" &&
        jsRowOf(kEpisodeSegments[1].event_id).conclusion === "SUPPORTED" &&
        jsRowOf(kEpisodeSegments[2].event_id).conclusion === "SUPPORTED",
    "跨窗累积：前两个窗口的结论都在");
  check(jsRowOf(kEpisodeSegments[3].event_id).conclusion === "NOT_CHECKED",
    "仍未运行的段落保持未检查");
}

console.log("生产 QC：换窗即终止轮询，迟到结果丢弃且不重复创建");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  let fnResolve = null;
  const fake = makeProductionApi({
    fnResult: (strTaskId, jsTask) => new Promise((resolve) => {
      fnResolve = () => resolve(mkWindowResult(strTaskId, jsTask.strWindowId, jsTask.vSegs));
    }),
  });
  const props = makeProductionProps({ api: fake.api });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  const pRun = hook.authorizeRun(hook.readiness.profile);
  await settle();
  hook.selectWindow(hook.windows[1].window_id);
  hook = drawHook(useAiQcRun, runtime, props);
  fnResolve?.();
  await pRun;
  await settle();
  hook = drawHook(useAiQcRun, runtime, props);
  check(fake.getCreateCount() === 1, "换窗后不重复创建任务");
  check(hook.rows.length === 0, "换窗后的迟到结果不展示为当前结论");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fake = makeProductionApi({ fnResult: () => new Promise(() => {}) });
  const props = makeProductionProps({ api: fake.api });
  const hook = await bootProductionHook(useAiQcRun, runtime, props);
  void hook.authorizeRun(hook.readiness.profile);
  void hook.authorizeRun(hook.readiness.profile);
  await settle();
  check(fake.getCreateCount() === 1, "同一窗口并发授权只创建一次（不重试 create）");
}

console.log("生产 QC：无法无裁剪覆盖的段落按未检查展示");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const strTooLong = "5".repeat(32);
  const vSegs = [...kEpisodeSegments, mkSeg(strTooLong, 14_000_000, 25_000_000)];
  const fake = makeProductionApi({ segments: vSegs, pinnedEvents: vSegs });
  const props = makeProductionProps({ api: fake.api, segments: vSegs, durationUs: 30_000_000 });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.readiness.kind === "ready", "仍有可运行窗口时 ready");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiQcRun, runtime, props);
  const jsRow = hook.rows.find((row) => row.event_id === strTooLong);
  check(jsRow !== undefined && jsRow.conclusion === "NOT_CHECKED" &&
        jsRow.message.includes("无法在受支持窗口内无裁剪覆盖"),
    "超窗段落显示未检查并说明原因，不当作通过");
  check(hook.rows.every((row) => row.event_id !== strTooLong ||
        row.evidence.length === 0), "未运行段落不展示任何证据");
}

console.log("生产 QC：段落只取固定已发布版本，不回退到工作台草稿");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  // 传入的 segments 是被领取草稿覆盖过的形状，与固定版本端点不一致。
  const vDraft = [
    mkSeg("d".repeat(32), 100_000, 200_000),
    mkSeg("e".repeat(32), 300_000, 400_000),
  ];
  const fake = makeProductionApi();
  const props = makeProductionProps({ api: fake.api, segments: vDraft });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  const jsEpisodeCall = fake.vCalls.find((call) => call.strMethod === "GET-EPISODE");
  check(jsEpisodeCall !== undefined &&
        jsEpisodeCall.jsOpts.nVersion === 3 &&
        jsEpisodeCall.jsOpts.strPackageId === "c".repeat(32) &&
        jsEpisodeCall.jsOpts.nEpisodeIndex === 0,
    "按固定已发布版本读取单集事件");
  check(hook.windows.length === 3 &&
        hook.windows.every((w) => w.event_ids.every((strId) => !strId.startsWith("d") &&
          !strId.startsWith("e"))),
    "窗口只来自固定版本，不含草稿段落");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiQcRun, runtime, props);
  check(hook.rows.length === 4 && hook.rows.every((row) =>
        !row.event_id.startsWith("d") && !row.event_id.startsWith("e")),
    "活动行只包含固定版本的段落");
  check(fake.vCalls.filter((call) => call.strMethod === "POST").length === 1,
    "只创建一次任务");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  // 固定版本读取失败：fail readiness，不回退到草稿、不创建任务。
  const fake = makeProductionApi({
    fnEpisode: () => Promise.reject(new Error("annotation episode 500")),
  });
  const props = makeProductionProps({ api: fake.api });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.readiness.kind === "not_ready" &&
        hook.readiness.reason.includes("读取固定标注版本失败"),
    "固定版本读取失败时 not_ready");
  check(hook.readiness.hint !== null &&
        hook.readiness.hint.includes("不会回退到工作台草稿"),
    "明确不回退到草稿");
  check(hook.windows.length === 0, "读取失败时不提供任何窗口");
  await hook.authorizeRun({});
  await settle();
  check(fake.getCreateCount() === 0, "读取失败时不创建任务");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  // 固定版本里缺稳定 event_id：无法对齐 → 不 ready，不静默丢弃。
  const fake = makeProductionApi({
    pinnedEvents: [{ kind: "interval", start_us: 1_000, end_us: 2_000 }],
  });
  const props = makeProductionProps({ api: fake.api });
  const hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.readiness.kind === "not_ready" &&
        hook.readiness.reason.includes("缺少稳定 event_id"),
    "缺稳定 event_id 的固定版本不 ready");
}

console.log("生产 QC：流转状态变化即作废保留的结论");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fake = makeProductionApi();
  const props = makeProductionProps({ api: fake.api });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiQcRun, runtime, props);
  check(hook.rows.some((row) => row.conclusion === "SUPPORTED") &&
        hook.coverageNote !== null,
    "状态变化前有已校验的当前结论");
  // submission/round/digest/generation 全都不变，只有流转状态变成已批准。
  props.flow = mkFlow({ state: "APPROVED" });
  hook = drawHook(useAiQcRun, runtime, props);
  await settle();
  hook = drawHook(useAiQcRun, runtime, props);
  check(hook.rows.length === 0, "流转状态变化后保留的结论不再显示");
  check(hook.coverageNote === null, "覆盖说明一并作废（不暗示仍有结论）");
  check(hook.readiness.kind === "not_ready", "已批准状态下不 ready");
  check(fake.getCreateCount() === 1, "状态变化不触发新的创建");
}

console.log("生产 QC：EXPIRED 视为终态；失败时旧结论标为上一轮");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  let nPoll = 0;
  const fake = makeProductionApi({
    fnResult: (strTaskId, jsTask) => {
      nPoll += 1;
      if (nPoll === 1) return Promise.resolve(mkWindowResult(strTaskId, jsTask.strWindowId, jsTask.vSegs));
      // 第二次尝试：任务过期 → 必须立刻停止轮询。
      return Promise.resolve(mkWindowResult(strTaskId, jsTask.strWindowId, jsTask.vSegs, {
        task_state: "EXPIRED", applicable: false, result: null, items: [],
      }));
    },
  });
  const props = makeProductionProps({ api: fake.api });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiQcRun, runtime, props);
  check(hook.rows.some((row) => row.conclusion === "SUPPORTED"), "第一次运行有结论");
  // 换窗再跑一次并失败。
  hook.selectWindow(hook.windows[1].window_id);
  hook = drawHook(useAiQcRun, runtime, props);
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiQcRun, runtime, props);
  check(hook.error !== null && hook.error.includes("EXPIRED"),
    "EXPIRED 作为终态立即停止轮询并说明");
  check(nPoll === 2, "EXPIRED 后不再继续轮询");
  check(hook.previousNotice !== null &&
        hook.previousNotice.includes("上一轮") &&
        hook.previousNotice.includes("不是本次新产生的结论"),
    "新尝试失败时保留的旧结论标为上一轮，不当作新结论");
  check(hook.rows.some((row) => row.conclusion === "SUPPORTED"),
    "同基线的旧结论仍保留（已标注为上一轮）");
}

console.log("生产 QC：有界轮询与运行状态");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  // 队列未完成（RUNNING）且超过总时限：停止轮询、如实说明，不重试创建。
  let nPoll = 0;
  const fake = makeProductionApi({
    fnResult: (strTaskId, jsTask) => {
      nPoll += 1;
      return Promise.resolve(mkWindowResult(strTaskId, jsTask.strWindowId, jsTask.vSegs, {
        task_state: "RUNNING", applicable: false, result: null, items: [],
      }));
    },
  });
  // 注入真实定时器推进时间：既有测试都注入 sleep，这里同样不依赖真实长等待。
  const props = {
    ...makeProductionProps({ api: fake.api }),
    pollTimeoutMs: 1,
    fnSleep: () => new Promise((resolve) => setTimeout(resolve, 2)),
  };
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiQcRun, runtime, props);
  check(nPoll >= 1, "确实轮询过结果");
  check(hook.error !== null && hook.error.includes("已停止轮询") &&
        hook.error.includes("不会自动重新创建任务"),
    "超时后停止轮询并如实说明未产生结论");
  check(fake.getCreateCount() === 1, "超时不重试创建任务");
  check(hook.rows.length === 0, "超时未产生任何结论行");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  // 运行中必须有可见状态（不是静默等待）：首次轮询 RUNNING，之后阻塞在途。
  let nPoll = 0;
  const fake = makeProductionApi({
    fnResult: (strTaskId, jsTask) => {
      nPoll += 1;
      if (nPoll === 1) {
        return Promise.resolve(mkWindowResult(strTaskId, jsTask.strWindowId, jsTask.vSegs, {
          task_state: "RUNNING", applicable: false, result: null, items: [],
        }));
      }
      return new Promise(() => {});
    },
  });
  const props = makeProductionProps({ api: fake.api });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  void hook.authorizeRun(hook.readiness.profile);
  await settle();
  hook = drawHook(useAiQcRun, runtime, props);
  check(hook.statusNote !== null && hook.statusNote.includes("等待结果"),
    "等待结果期间有可见状态文案");
  check(fake.getCreateCount() === 1, "等待期间不重复创建任务");
}

console.log("面板：窗口选择器与逐窗授权（授权摘要显式带相机/窗口/激活）");
{
  // hook 与面板各用独立运行时：桩 hook 的 state 槽不能跨组件复用。
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fake = makeProductionApi();
  const props = makeProductionProps({ api: fake.api });
  const hook = await bootProductionHook(useAiQcRun, runtime, props);

  const vConfirmed = [];
  const confirmOverride = {
    useConfirmAction: () => ({
      elConfirm: null,
      request: async (jsOptions) => { vConfirmed.push(jsOptions); return false; },
    }),
  };
  const panelHooks = createHooks();
  const { load: loadPanel } = makeLoader(panelHooks.React, [
    [(name) => name.endsWith("components/ConfirmDialog"), () => confirmOverride],
  ]);
  const { AiSegmentQcPanel } = loadPanel("ai/AiSegmentQcPanel.tsx");
  const vSelected = [];
  const tree = drawHook(AiSegmentQcPanel, panelHooks.runtime, {
    rows: hook.rows,
    runReadiness: hook.readiness,
    onAuthorizeRun: hook.authorizeRun,
    runWindows: hook.windows,
    selectedWindowId: hook.selectedWindowId,
    onSelectWindow: (strId) => vSelected.push(strId),
    coverageNote: hook.coverageNote,
    statusNote: hook.statusNote,
  });
  const vSelects = findElements(tree, (node) => node.type === "select");
  check(vSelects.length === 1, "有窗口时渲染窗口选择器");
  check(vSelects[0].props.value === hook.windows[0].window_id &&
        vSelects[0].props.children.length === hook.windows.length,
    "选择器列出全部窗口并回显当前选择");
  vSelects[0].props.onChange({ target: { value: hook.windows[1].window_id } });
  check(vSelected.length === 1 && vSelected[0] === hook.windows[1].window_id,
    "选择窗口走注入回调（换窗需重新确认）");
  const strText = collectText(tree).join("");
  check(strText.includes("检查窗口") && strText.includes("段"), "面板显示窗口选择与段数摘要");

  // 打开逐窗授权确认，检查冻结摘要内容。
  const jsStart = collectButtons(tree).find((node) =>
    buttonLabel(node).includes("启动 AI 质检"));
  check(jsStart !== undefined, "ready 时出现启动入口");
  jsStart.props.onClick();
  await settle();
  check(vConfirmed.length === 1, "点击启动打开逐窗授权确认");
  const strDetails = (vConfirmed[0]?.arrDetails ?? [])
    .map((item) => `${item.strLabel}：${item.strValue}`).join("|");
  check(strDetails.includes("相机：head"), "授权摘要显式展示所选相机");
  check(strDetails.includes("本次窗口") && strDetails.includes("qcw-"),
    "授权摘要带所选窗口身份与段数");
  check(strDetails.includes("激活绑定") && strDetails.includes("代数 3"),
    "授权摘要带激活元数据");
  check(!/lease/i.test(strDetails), "授权摘要不展示租约令牌");
  check(fake.getCreateCount() === 0, "未确认前不创建任务");
}
{
  console.log("接线：真实 ReviewWorkbench 传入多窗口 runWindows 并支持切换到后续窗口");
  const fake = makeProductionApi({ pinnedEvents: kEpisodeSegments });
  const ws = {
    ...makeWorkspaceStub(mkFlow()),
    events: kEpisodeSegments,
    durationUs: 15_949_000,
    episodeRecord: { outcome: "pass", duration_us: 15_949_000 },
  };
  const { React, runtime } = createHooks();
  const vOverrides = [
    [(name) => name.includes("useAnnotationWorkspace"),
      () => ({ useAnnotationWorkspace: () => ws })],
    [(name) => name.includes("useReviewCurves"),
      () => ({ useReviewCurves: () => ({ kind: "hidden" }) })],
    [(name) => name.includes("WorkflowEpisodePanel"),
      () => ({ WorkflowEpisodePanel: (p) => ({ type: "WorkflowEpisodePanel", props: p }) })],
    [(name) => name.includes("PlaybackViews"),
      () => ({
        PlaybackCameras: (p) => ({ type: "PlaybackCameras", props: p }),
        PlaybackTimeline: (p) => ({ type: "PlaybackTimeline", props: p }),
      })],
    [(name) => name.includes("annotation/QcPanel"),
      () => ({ QcPanel: (p) => ({ type: "QcPanel", props: p }) })],
    [(name) => name.includes("ReviewCurvesPanel"),
      () => ({ ReviewCurvesPanel: (p) => ({ type: "ReviewCurvesPanel", props: p }) })],
  ];
  const { load } = makeLoader(React, vOverrides);
  const { ReviewWorkbenchPage } = load("pages/ReviewWorkbench.tsx");
  const { AiSegmentQcPanel } = load("ai/AiSegmentQcPanel.tsx");
  const pageProps = {
    api: fake.api, packageId: "c".repeat(32), version: 2, episode: 0,
    onBack: () => {}, onEpisodeChange: () => {},
  };
  let page = drawHook(ReviewWorkbenchPage, runtime, pageProps);
  for (let i = 0; i < 4; i += 1) {
    await settle();
    page = drawHook(ReviewWorkbenchPage, runtime, pageProps);
  }
  const elPanel1 = findElements(page, (node) => node.type === AiSegmentQcPanel)[0];
  check(Array.isArray(elPanel1?.props?.runWindows) && elPanel1.props.runWindows.length >= 2,
    "ReviewWorkbench 将多窗口 runWindows 列表传入面板");
  const panelHooks = createHooks();
  const { load: loadPanel } = makeLoader(panelHooks.React);
  const { AiSegmentQcPanel: RawPanel } = loadPanel("ai/AiSegmentQcPanel.tsx");
  const panelTree1 = drawHook(RawPanel, panelHooks.runtime, elPanel1.props);
  const vSelects = findElements(panelTree1, (node) => node.type === "select");
  check(vSelects.length === 1 && vSelects[0].props.children.length === elPanel1.props.runWindows.length,
    "ReviewWorkbench 下拉窗口选择器可见且包含全部窗口");
  const win2 = elPanel1.props.runWindows[1];
  vSelects[0].props.onChange({ target: { value: win2.window_id } });
  await settle();
  page = drawHook(ReviewWorkbenchPage, runtime, pageProps);
  const elPanel2 = findElements(page, (node) => node.type === AiSegmentQcPanel)[0];
  check(elPanel2.props.selectedWindowId === win2.window_id &&
        elPanel2.props.runReadiness?.kind === "ready" &&
        elPanel2.props.runReadiness?.profile?.window_id === win2.window_id,
    "用户在审核台切换窗口后选中后续窗口及对应运行范围");
}

console.log("面板：其余证据默认折叠，展开后仍是真实定位按钮");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiSegmentQcPanel } = load("ai/AiSegmentQcPanel.tsx");
  const vSeeks = [];
  const jsRow = {
    event_id: "e1",
    event: { event_id: "e1", kind: "interval", label_id: "c".repeat(32),
             start_us: 0, end_us: 1000 },
    state: "CURRENT", conclusion: "PROBLEM", conclusion_text: "发现问题",
    message: "说明", seek_us: 100,
    evidence: [1, 2, 3, 4, 5].map((n) => ({
      evidence_id: `ev-${n}`, sha256: "d".repeat(64), locator: { time_us: n * 100 },
    })),
  };
  const tree = drawHook(AiSegmentQcPanel, runtime, {
    rows: [jsRow], onSeekEvidence: (nUs) => vSeeks.push(nUs),
  });
  const vDetails = findElements(tree, (node) => node.type === "details");
  check(vDetails.length === 1, "超过三条证据时出现原生 details");
  const strSummary = collectText(vDetails[0].props.children[0]).join("").trim();
  check(strSummary === "其余 2 条证据", "摘要写明其余证据条数");
  check(vDetails[0].props.open === undefined, "默认折叠，不占版面");
  const vSeekButtons = collectButtons(tree).filter((node) => buttonLabel(node) === "定位");
  check(vSeekButtons.length === 5, "五条证据都有真实定位按钮（前三条直出 + 其余在 details 内）");
  vSeekButtons[vSeekButtons.length - 1].props.onClick();
  check(vSeeks.length === 1 && vSeeks[0] === 500, "最后一条证据的定位走注入回调");
  check(!JSON.stringify(tree).includes("href"), "仍然不拼任何证据 URL");
}

// ============================================================================
// 11. 整集模式（qc_scope=episode）：一次发送整集，不提供窗口选择
// ============================================================================
const kEpisodeDurationUs = 15_949_000;
const kEpisodeCapability = {
  ...kProductionCapability,
  qc_scope: "episode",
  qc_max_window_us: 20_000_000,
  qc_max_items: 4,
};

console.log("整集模式：规划要么整集一次发，要么具体拒绝");
{
  const { React } = createHooks();
  const { load } = makeLoader(React);
  const taskApi = load("ai/taskApi.ts");
  const plan = taskApi.planEpisodeQcWindow(
    kEpisodeSegments, kEpisodeDurationUs, 20_000_000, 4);
  check(plan.bSafe === true && plan.start_us === 0 && plan.end_us === kEpisodeDurationUs,
    "窗口固定为整集 0..15.949s");
  check(plan.included.length === 4 && plan.blocked.length === 0 &&
        plan.strReason === null, "四段全部纳入，没有被拒绝的段落");
  const bAllMembers = kEpisodeSegments.every((ev) =>
    taskApi.qcWindowContains(ev, plan.start_us, plan.end_us));
  check(bAllMembers, "后端严格交集在整集窗口内确实收到全部四段");
  // 超出授权上限 / 无法检查：整体拒绝，不静默部分发送。
  const tooLong = taskApi.planEpisodeQcWindow(
    kEpisodeSegments, kEpisodeDurationUs, 5_000_000, 4);
  check(tooLong.bSafe === false && tooLong.included.length === 0 &&
        tooLong.strReason.includes("超过授权单窗上限"),
    "整集时长超过授权单窗上限时拒绝并说明原因");
  const tooMany = taskApi.planEpisodeQcWindow(
    kEpisodeSegments, kEpisodeDurationUs, 20_000_000, 3);
  check(tooMany.bSafe === false && tooMany.strReason.includes("超过当前服务单次任务可处理的 3 段"),
    "超过服务任务容量时整体拒绝并说明原因");
  const vPointAtEnd = [...kEpisodeSegments, mkSeg("b".repeat(32), kEpisodeDurationUs, kEpisodeDurationUs)];
  const planPoint = taskApi.planEpisodeQcWindow(
    vPointAtEnd, kEpisodeDurationUs, 20_000_000, 5);
  check(planPoint.bSafe === false && planPoint.blocked.length === 1 &&
        planPoint.strReason.includes("点事件"),
    "点事件落在窗口起点/终点时拒绝（后端严格交集不会返回它）");
  const vPointAtZero = [...kEpisodeSegments, mkSeg("c".repeat(32), 0, 0)];
  const planZero = taskApi.planEpisodeQcWindow(
    vPointAtZero, kEpisodeDurationUs, 20_000_000, 5);
  check(planZero.bSafe === false && planZero.strReason.includes("点事件"),
    "起点 0 上的点事件同样拒绝，不声称覆盖");
  const vInvalid = [...kEpisodeSegments, mkSeg("d".repeat(32), 20_000_000, 21_000_000)];
  const planInvalid = taskApi.planEpisodeQcWindow(
    vInvalid, kEpisodeDurationUs, 20_000_000, 5);
  check(planInvalid.bSafe === false && planInvalid.strReason.includes("时间字段非法"),
    "时间字段非法的段落导致整集拒绝，不只发一部分");
}

console.log("整集模式：一次点击 → 整集授权 → 一次创建 → 四段结果");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const { AiSegmentQcPanel, buildAiQcRunConfirm } = load("ai/AiSegmentQcPanel.tsx");
  const fake = makeProductionApi({ capability: kEpisodeCapability });
  const props = makeProductionProps({
    api: fake.api, durationUs: kEpisodeDurationUs,
  });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.windows.length === 0, "整集模式不提供窗口选择");
  check(hook.readiness.kind === "ready", "整集模式在授权范围内 ready");
  const jsProfile = hook.readiness.profile;
  check(jsProfile.range.start_us === 0 && jsProfile.range.end_us === kEpisodeDurationUs &&
        jsProfile.episode_scope === true && jsProfile.window_segment_count === 4,
    "pin/consent scope 是整集 0..15.949s、4 段");
  const jsConfirm = buildAiQcRunConfirm(jsProfile);
  const strDetails = jsConfirm.arrDetails.map((d) => `${d.strLabel}：${d.strValue}`).join("|");
  check(strDetails.includes("整集范围") && strDetails.includes("15.949 s") &&
        strDetails.includes("共 4 段") && strDetails.includes("一次模型调用"),
    "授权摘要明确写出整集范围、段数与一次调用");
  await hook.authorizeRun(jsProfile);
  hook = drawHook(useAiQcRun, runtime, props);
  const vPosts = fake.vCalls.filter((call) => call.strMethod === "POST");
  check(vPosts.length === 1, "只创建一次任务（一次模型调用）");
  const jsBody = vPosts[0].jsOpts.json;
  check(jsBody.start_us === 0 && jsBody.end_us === kEpisodeDurationUs,
    "创建体窗口为整集 0..duration");
  check(jsBody.task_kind === "QC_ADVISORY" && jsBody.outbound_consent === true &&
        jsBody.lease_token === "lease-review" &&
        JSON.stringify(jsBody.qc_target) === JSON.stringify({
          submission_id: "sub-1", round: 2, annotation_digest: "a".repeat(64),
          qc_ref_sha256: "f".repeat(64),
        }),
    "其余 QC POST 字段与既有生产契约一致");
  check(hook.rows.length === 4 && hook.rows.every((row) => row.conclusion === "SUPPORTED"),
    "结果投影全部四段");
  check(hook.coverageNote !== null && hook.coverageNote.includes("4 / 共 4 段"),
    "覆盖说明如实反映四段全部返回结论");
}

console.log("整集模式：未确认不创建；声明整集但缺生产激活元数据时拒绝");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fake = makeProductionApi({ capability: kEpisodeCapability });
  const props = makeProductionProps({ api: fake.api, durationUs: kEpisodeDurationUs });
  const hook = await bootProductionHook(useAiQcRun, runtime, props);
  // 没有调用 authorizeRun（等价于未确认/取消）：不创建任务。
  check(fake.getCreateCount() === 0, "未确认时不创建任务、不产生费用");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fake = makeProductionApi({
    capability: { ...kCapability, qc_scope: "episode" },
  });
  const props = makeProductionProps({ api: fake.api, durationUs: kEpisodeDurationUs });
  const hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.readiness.kind === "not_ready" &&
        hook.readiness.reason.includes("qc_scope=episode") &&
        hook.readiness.reason.includes("缺少生产激活元数据"),
    "声明整集但没有生产激活元数据时拒绝，不退回窗口/legacy 模式");
  check(fake.getCreateCount() === 0, "拒绝时不创建任务");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  // 混合旧策略：capability 没有 qc_scope → 仍是显式窗口模式。
  const fake = makeProductionApi();
  const props = makeProductionProps({ api: fake.api, durationUs: kEpisodeDurationUs });
  const hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.windows.length === 3 && hook.readiness.kind === "ready",
    "没有 qc_scope 时保持既有显式窗口模式");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  // 整集模式仍只用固定已发布版本，不吃草稿。
  const vDraft = [mkSeg("d".repeat(32), 100_000, 200_000)];
  const fake = makeProductionApi({ capability: kEpisodeCapability });
  const props = makeProductionProps({
    api: fake.api, segments: vDraft, durationUs: kEpisodeDurationUs,
  });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.readiness.kind === "ready" &&
        hook.readiness.profile.window_segment_count === 4,
    "整集模式用固定已发布版本的四段，不受草稿影响");
  await hook.authorizeRun(hook.readiness.profile);
  hook = drawHook(useAiQcRun, runtime, props);
  check(hook.rows.length === 4 && hook.rows.every((row) => !row.event_id.startsWith("d")),
    "结果只含固定版本段落");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  // 整集模式 + 服务端阻塞：仍然不 ready、不创建。
  const fake = makeProductionApi({
    capability: { ...kEpisodeCapability, execution_blocker: "ai_worker_not_registered" },
  });
  const props = makeProductionProps({ api: fake.api, durationUs: kEpisodeDurationUs });
  const hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.readiness.kind === "not_ready" &&
        hook.readiness.code === "ai_worker_not_registered",
    "整集模式下服务端阻塞仍然阻断");
  await hook.authorizeRun({});
  await settle();
  check(fake.getCreateCount() === 0, "阻塞时不创建任务");
}
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  // 整集时长超过授权上限：不 ready、不创建。
  const fake = makeProductionApi({
    capability: { ...kEpisodeCapability, qc_max_window_us: 5_000_000 },
  });
  const props = makeProductionProps({ api: fake.api, durationUs: kEpisodeDurationUs });
  const hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.readiness.kind === "not_ready" &&
        hook.readiness.reason.includes("超过授权单窗上限"),
    "整集时长超出授权上限时具体拒绝");
  check(fake.getCreateCount() === 0, "拒绝时不创建任务");
}

// ============================================================================
// 12. 三路同步整集模式：新授权不可降级，也不能用旧相机列表确认。
// ============================================================================
const kSyncCameras = ["base_0_rgb", "left_wrist_0_rgb", "right_wrist_0_rgb"];
const kSyncSegments = [{ ...mkSeg("5".repeat(32), 0, 0, "起点标记"), kind: "point" },
  ...kEpisodeSegments];
const kSyncCapability = {
  ...kEpisodeCapability,
  command_version: 37,
  qc_scope: "episode_sync",
  qc_camera_key: undefined,
  qc_camera_keys: kSyncCameras,
  qc_max_items: 12,
};

console.log("三路同步整集模式：三路、五段、一次创建（含起点瞬时标记）");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const { buildAiQcRunConfirm } = load("ai/AiSegmentQcPanel.tsx");
  const fake = makeProductionApi({ capability: kSyncCapability, pinnedEvents: kSyncSegments });
  const props = makeProductionProps({ api: fake.api, durationUs: kEpisodeDurationUs });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.readiness.kind === "ready" && hook.windows.length === 0,
    "三路同步整集模式就绪，不提供分窗选择");
  const profile = hook.readiness.profile;
  check(profile.range.start_us === 0 && profile.range.end_us === kEpisodeDurationUs &&
    profile.window_segment_count === 5 && profile.not_checked_count === 0,
    "授权覆盖 0..15.949s 和全部五段，包括合法的起点点事件");
  const details = buildAiQcRunConfirm(profile).arrDetails.map((row) => row.strValue).join("|");
  check(kSyncCameras.every((key) => details.includes(key)) && details.includes("共 5 段"),
    "真实确认模型显示三路相机和五段完整覆盖");
  await hook.authorizeRun({ ...profile, camera_keys: kSyncCameras.slice(0, 1) });
  check(fake.getCreateCount() === 0, "相机变化时旧确认不能创建任务");
  await hook.authorizeRun(profile);
  hook = drawHook(useAiQcRun, runtime, props);
  const posts = fake.vCalls.filter((call) => call.strMethod === "POST");
  check(posts.length === 1 && posts[0].jsOpts.json.start_us === 0 &&
    posts[0].jsOpts.json.end_us === kEpisodeDurationUs &&
    posts[0].jsOpts.json.qc_scope === "episode_sync" &&
    !Object.hasOwn(posts[0].jsOpts.json, "camera_keys"),
    "一次提交整集范围和显式三路授权模式，任务端按激活绑定选相机");
  check(hook.rows.length === 5 && hook.rows.every((row) => row.conclusion === "SUPPORTED"),
    "五段分别返回结论，没有被第二段之后的分窗遮掉");
  check(hook.coverageNote?.includes("5 / 共 5 段") &&
    !hook.coverageNote.includes("其余显示未检查"), "完整返回五段时不再错误提示有段未检查");
}
for (const cameraKeys of [undefined, kSyncCameras.slice(0, 2), ["base", "left", "left"]]) {
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const fake = makeProductionApi({
    capability: { ...kSyncCapability, qc_camera_keys: cameraKeys }, pinnedEvents: kSyncSegments,
  });
  const props = makeProductionProps({ api: fake.api, durationUs: kEpisodeDurationUs });
  const hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.readiness.kind === "not_ready" && hook.windows.length === 0 && fake.getCreateCount() === 0,
    "缺失/数量不足/重复的三路相机一律拒绝，不退为单路分窗");
}

console.log("整集不按旧试点段数截断：单路五段、三路十三段");
for (const [baseCapability, count] of [[kEpisodeCapability, 5], [kSyncCapability, 13]]) {
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { useAiQcRun } = load("ai/useAiQcRun.ts");
  const { buildAiQcRunConfirm } = load("ai/AiSegmentQcPanel.tsx");
  const published = Array.from({ length: count }, (_, index) => mkSeg(
    (index + 1).toString(16).padStart(32, "0"),
    index * 1_000_000, (index + 1) * 1_000_000, `动作 ${index + 1}`));
  const fake = makeProductionApi({
    capability: { ...baseCapability, qc_max_items: 200 }, pinnedEvents: published,
  });
  const props = makeProductionProps({ api: fake.api, durationUs: kEpisodeDurationUs });
  let hook = await bootProductionHook(useAiQcRun, runtime, props);
  check(hook.readiness.kind === "ready" && hook.windows.length === 0,
    `${count} 段按整集就绪，不分窗也不因旧试点限制阻断`);
  if (hook.readiness.kind !== "ready") continue;
  const profile = hook.readiness.profile;
  const details = buildAiQcRunConfirm(profile).arrDetails.map((row) => row.strValue).join("|");
  check(details.includes(`共 ${count} 段`) && profile.not_checked_count === 0,
    `确认框显示实际 ${count} 段，未截取首批`);
  await hook.authorizeRun(profile);
  hook = drawHook(useAiQcRun, runtime, props);
  const posts = fake.vCalls.filter((call) => call.strMethod === "POST");
  check(posts.length === 1 && posts[0].jsOpts.json.start_us === 0 &&
    posts[0].jsOpts.json.end_us === kEpisodeDurationUs, `实际 ${count} 段只创建一个整集任务`);
  check(hook.rows.length === count && hook.rows.every((row, index) =>
    row.event_id === published[index].event_id && row.conclusion === "SUPPORTED"),
    `${count} 个已发布事件均有对应结果，没有漏段`);
}

// ============================================================================
// 13. ReviewWorkbench 保留规则 QC / 人工按钮，并接入 AI 面板
// ============================================================================
console.log("接线：ReviewWorkbench 保留既有 QC/人工入口并接入 AI 面板");
{
  const strPage = readFileSync(join(kRoot, "src", "pages", "ReviewWorkbench.tsx"), "utf8");
  check(/WorkflowEpisodePanel/.test(strPage) && /<QcPanel/.test(strPage),
    "规则 QC 与人工审核面板仍在");
  check(/useAiQcRun/.test(strPage) && /AiSegmentQcPanel/.test(strPage),
    "ReviewWorkbench 接入 AI QC hook/面板");
  check(/onSeekEvidence=\{fnShowAiEvidence\}/.test(strPage) &&
        /fnShowIssue\(us\)/.test(strPage),
    "AI 证据定位复用既有暂停/seek，并额外把画面滚回视野");
}

if (nFailed > 0) {
  console.error(`\nAI QC 契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\nAI QC 契约全部通过");
