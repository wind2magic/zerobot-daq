// AI 标注面板与 AI 分段 QC 面板的展示契约测试。
//
// 覆盖：
// - 标注控制（工具栏按钮 + 一行紧凑状态）：非 ready/无入口时按钮禁用；一次显式外发
//   确认列出 scope/host/model/modalities+相机/整集 range/结果边界/费用；running 时
//   aria-busy；failed/stale/result 只经 role=status 活区呈现，不再有来源清单或草稿行。
// - QC 面板：消费 buildSegmentQcView 的投影行；中文状态；当前/已过期；支持/问题/
//   证据不足/未检查/超时互不混同；建议清洗；证据定位走注入回调而非拼 URL；无审批
//   动作；规则 QA 独立说明；loading/error/empty 可访问。
// 运行：node web/test_ai_workbench_panels.mjs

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

// ---- 最小 React hooks 运行时 ----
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

const settle = async (n = 80) => {
  for (let i = 0; i < n; i += 1) await Promise.resolve();
};

function makeLoader(React) {
  const cache = new Map();
  // 测试里用轻量 ConfirmDialog 形状替代 portal：保留既有 useConfirmAction 调用约定，
  // 让面板真实地经历“请求 -> 确认 -> resolve”流程；真实组件由生产代码引用。
  const confirmState = { options: [], resolve: null };
  const confirmStub = {
    useConfirmAction: () => {
      const [optOptions, setOptions] = React.useState(null);
      const request = (jsOptions) => {
        confirmState.options.push(jsOptions);
        setOptions(jsOptions);
        return new Promise((fnResolve) => {
          confirmState.resolve = fnResolve;
        });
      };
      const elConfirm = optOptions === null ? null : {
        type: "div",
        props: {
          role: "alertdialog",
          children: [
            { type: "h2", props: { children: optOptions.strTitle } },
            { type: "div", props: { children: optOptions.strMessage } },
            {
              type: "dl",
              props: {
                children: (optOptions.arrDetails ?? []).map((jsItem) => ({
                  type: "div",
                  props: {
                    children: [
                      { type: "dt", props: { children: jsItem.strLabel } },
                      { type: "dd", props: { children: jsItem.strValue } },
                    ],
                  },
                })),
              },
            },
            {
              type: "button",
              props: {
                type: "button",
                onClick: () => {
                  confirmState.resolve?.(false);
                  setOptions(null);
                },
                children: optOptions.strCancelLabel ?? "取消",
              },
            },
            {
              type: "button",
              props: {
                type: "button",
                onClick: () => {
                  confirmState.resolve?.(true);
                  setOptions(null);
                },
                children: optOptions.strConfirmLabel,
              },
            },
          ],
        },
      };
      return { elConfirm, request };
    },
  };
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const module = { exports: {} };
    const req = (name) => {
      if (name === "react") return React;
      if (name === "react/jsx-runtime") return jsx;
      if (name.endsWith("components/ConfirmDialog")) return confirmStub;
      if (name.endsWith("aiRunConsent")) return load("ai/aiRunConsent.ts");
      if (name.endsWith("segmentQc")) return load("ai/segmentQc.ts");
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(compile(strFile), {
      module,
      exports: module.exports,
      require: req,
      Date,
      console,
      TextEncoder,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  return { load, confirmState };
}

function renderComponent(Component, runtime, props) {
  runtime.active.cursor = 0;
  runtime.dirty = false;
  const tree = Component(props);
  const queue = runtime.effects;
  runtime.effects = [];
  queue.forEach((fn) => fn());
  return tree;
}

function collectText(node, out = []) {
  if (node === null || node === undefined || typeof node === "boolean") return out;
  if (typeof node === "string" || typeof node === "number") {
    out.push(String(node));
    return out;
  }
  if (Array.isArray(node)) {
    node.forEach((x) => collectText(x, out));
    return out;
  }
  if (typeof node === "object") collectText(node.props?.children, out);
  return out;
}
const pageText = (tree) => collectText(tree).join("");

function nodeByName(node, strName, out = []) {
  if (node === null || node === undefined || typeof node !== "object") return out;
  if (Array.isArray(node)) {
    node.forEach((x) => nodeByName(x, strName, out));
    return out;
  }
  if (node.type === strName) out.push(node);
  nodeByName(node.props?.children, strName, out);
  return out;
}

const buttonByText = (tree, strText) =>
  nodeByName(tree, "button").find((n) => pageText(n).trim() === strText);
const buttonContaining = (tree, strText) =>
  nodeByName(tree, "button").find((n) => pageText(n).includes(strText));
const buttonByAriaLabel = (tree, strLabel) =>
  nodeByName(tree, "button").find((n) => n.props?.["aria-label"] === strLabel);
function nodeByRole(node, strRole, out = []) {
  if (node === null || node === undefined || typeof node !== "object") return out;
  if (Array.isArray(node)) {
    node.forEach((x) => nodeByRole(x, strRole, out));
    return out;
  }
  if (node.props?.role === strRole) out.push(node);
  nodeByRole(node.props?.children, strRole, out);
  return out;
}

const hexId = (n) => n.toString(16).padStart(2, "0").repeat(16);
const mkDraftItem = (n) => {
  const strId = hexId(n);
  return {
    event_id: strId,
    event: {
      event_id: strId,
      kind: "interval",
      label_id: hexId(100 + n),
      label_name: `label-${n}`,
      start_us: n * 1000,
      end_us: n * 1000 + 500,
    },
    source: {
      event_id: strId,
      task_id: "task-1",
      window_id: `win-${n % 2}`,
      suggestion_id: hexId(200 + n),
      result_ref: "pkg/ref",
      import_action: "ACCEPT",
    },
    bEditable: true,
    bRequiresSecondConfirmation: false,
    bFormal: false,
  };
};

const kReadyProfile = {
  consent_scope_id: "scope-ann-1",
  frozen_revision: "ann-rev-7",
  host: "api.r4.codes",
  model: "gpt-5",
  // hook 把相机键并入图像模态（「图像（相机：…）」），授权框必须原样展示。
  modalities: ["图像（相机：head）", "状态"],
  // 整集范围：0 .. 权威 episode 时长（非整秒），与 hook 的新范围行为一致。
  range: { start_us: 0, end_us: 15_949_000 },
};

// ============================================================================
// 1. 标注控制：紧凑按钮 + role=status 状态行；未就绪/无入口时按钮禁用
// ============================================================================
console.log("标注控制：未就绪与无运行入口");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiAnnotationPanel } = load("ai/AiAnnotationPanel.tsx");

  let tree = renderComponent(AiAnnotationPanel, runtime, {
    lifecycle: { kind: "idle" },
    readiness: { kind: "not_ready", reason: "需要 READY 数据包与写入权限" },
  });
  const jsDisabled = buttonByAriaLabel(tree, "AI 标注");
  check(jsDisabled !== undefined, "工具栏按钮的可访问名为 AI 标注");
  check(jsDisabled?.props.disabled === true, "未 ready 时按钮禁用");
  check(buttonByText(tree, "确认并开始") === undefined, "未 ready 不显示确认按钮");
  const vDisabledStatus = nodeByRole(tree, "status");
  check(vDisabledStatus.length === 1 &&
        pageText(vDisabledStatus[0]).includes("需要 READY 数据包与写入权限"),
    "状态行以 role=status 展示未就绪原因");

  tree = renderComponent(AiAnnotationPanel, runtime, {
    lifecycle: { kind: "idle" },
    readiness: { kind: "ready", profile: kReadyProfile },
  });
  const jsNoEntry = buttonByAriaLabel(tree, "AI 标注");
  check(jsNoEntry !== undefined && jsNoEntry.props.disabled === true,
    "ready 但无注入入口时按钮保持禁用");
  const vNoEntryStatus = nodeByRole(tree, "status");
  check(vNoEntryStatus.length === 1 &&
        pageText(vNoEntryStatus[0]).includes("运行入口由调用方接入后才会出现"),
    "状态行说明运行入口未接入，不伪造请求");
}

// ============================================================================
// 2. 标注面板：一次显式外发确认
// ============================================================================
console.log("标注控制：一次显式外发确认");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiAnnotationPanel } = load("ai/AiAnnotationPanel.tsx");
  let nRun = 0;
  let jsConfirmed = null;
  const fnRun = (jsScope) => { nRun += 1; jsConfirmed = jsScope; };
  const props = {
    lifecycle: { kind: "idle" },
    readiness: { kind: "ready", profile: kReadyProfile },
    onAuthorizeRun: fnRun,
  };
  let tree = renderComponent(AiAnnotationPanel, runtime, props);
  const jsStart = buttonByAriaLabel(tree, "AI 标注");
  check(jsStart !== undefined, "权威 ready 且有入口时显示 AI 标注按钮");
  check(jsStart?.props.disabled === false, "可授权时按钮可点");
  check(jsStart?.props["aria-busy"] === false, "空闲时 aria-busy=false");
  check(pageText(jsStart).includes("AI 标注"), "按钮可见文字包含 AI 标注");
  // UI 压缩后，端点/模型/模态/范围不再常驻工具栏，只出现在授权对话框里。
  check(!pageText(tree).includes("api.r4.codes") && !pageText(tree).includes("gpt-5"),
    "ready 时工具栏不再展示端点/模型摘要");
  check(!pageText(tree).includes("0.000 s") && !pageText(tree).includes("15.949 s"),
    "ready 时工具栏不再展示范围摘要");

  jsStart.props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, props);
  check(pageText(tree).includes("首次外发授权"), "运行前出现一次显式外发确认");
  check(pageText(tree).includes("确认并开始"), "确认按钮存在");
  const vDetailLabels = nodeByName(tree, "dt").map((n) => pageText(n).trim());
  check(vDetailLabels.length === 7 &&
        ["Scope", "冻结 revision", "端点", "模型", "授权输入", "结果边界", "可能费用"]
          .every((label) => vDetailLabels.includes(label)),
    "确认对话框保留全部七个明细行");
  check(pageText(tree).includes("api.r4.codes") && pageText(tree).includes("gpt-5"),
    "确认对话框列出端点/模型");
  check(pageText(tree).includes("图像（相机：head）") && pageText(tree).includes("状态"),
    "确认对话框列出模态并带出相机");
  check(pageText(tree).includes("范围 0.000 s–15.949 s"),
    "确认对话框列出完整整集范围 0.000 s–15.949 s");
  check(pageText(tree).includes("scope-ann-1") && pageText(tree).includes("ann-rev-7"),
    "确认对话框列出 scope 与冻结 revision");
  check(pageText(tree).includes("授权输入") && pageText(tree).includes("结果边界") &&
        pageText(tree).includes("可能产生 provider 费用"),
    "确认框明确授权输入、结果边界与可能费用");
  check(nRun === 0, "确认前不调用运行入口（不创建任何外发任务）");

  buttonByText(tree, "确认并开始").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, props);
  check(nRun === 1, "确认后只调用一次运行入口");
  check(jsConfirmed !== null && jsConfirmed.consent_scope_id === "scope-ann-1" &&
        jsConfirmed.frozen_revision === "ann-rev-7" &&
        jsConfirmed.host === "api.r4.codes" && jsConfirmed.model === "gpt-5" &&
        jsConfirmed.range.start_us === 0 &&
        jsConfirmed.range.end_us === 15_949_000 &&
        jsConfirmed.modalities.join(",") === "图像（相机：head）,状态",
    "回调收到确认时冻结的完整 scope（含整集范围与相机）");
  check(jsConfirmed !== null && Object.isFrozen(jsConfirmed) &&
        Object.isFrozen(jsConfirmed.modalities) && Object.isFrozen(jsConfirmed.range),
    "回调 scope 及其嵌套字段被冻结");
  check(!pageText(tree).includes("首次外发授权"), "确认后对话框关闭，无第二次插入确认");
}

// ============================================================================
// 2b. 标注面板：确认期间 profile/ready 变化 -> fail closed
// ============================================================================
console.log("标注面板：确认期间 profile 变化 fail closed");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiAnnotationPanel } = load("ai/AiAnnotationPanel.tsx");
  let nRun = 0;
  const fnRun = () => { nRun += 1; };
  const propsA = {
    lifecycle: { kind: "idle" },
    readiness: { kind: "ready", profile: kReadyProfile },
    onAuthorizeRun: fnRun,
  };
  let tree = renderComponent(AiAnnotationPanel, runtime, propsA);
  buttonByAriaLabel(tree, "AI 标注").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, propsA);

  const propsB = {
    ...propsA,
    readiness: {
      kind: "ready",
      profile: { ...kReadyProfile, host: "api.openai.com", frozen_revision: "ann-rev-8" },
    },
  };
  tree = renderComponent(AiAnnotationPanel, runtime, propsB);
  buttonByText(tree, "确认并开始").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, propsB);
  check(nRun === 0, "确认期间 profile 变化时不调用下游运行入口");
  check(pageText(tree).includes("运行条件在确认期间已变化"),
    "profile 变化后显示 fail-closed 错误");
  const vProfileAlert = nodeByRole(tree, "alert");
  check(vProfileAlert.length === 1 &&
        pageText(vProfileAlert[0]).includes("运行条件在确认期间已变化"),
    "fail-closed 错误作为 role=alert 第二行展示");
}

// ============================================================================
// 2b-b. 标注面板：确认期间整集范围变化 -> fail closed
// ============================================================================
console.log("标注面板：确认期间整集范围变化 fail closed");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiAnnotationPanel } = load("ai/AiAnnotationPanel.tsx");
  let nRun = 0;
  const fnRun = () => { nRun += 1; };
  const propsA = {
    lifecycle: { kind: "idle" },
    readiness: { kind: "ready", profile: kReadyProfile },
    onAuthorizeRun: fnRun,
  };
  let tree = renderComponent(AiAnnotationPanel, runtime, propsA);
  buttonByAriaLabel(tree, "AI 标注").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, propsA);

  const propsB = {
    ...propsA,
    readiness: {
      kind: "ready",
      profile: { ...kReadyProfile, range: { start_us: 0, end_us: 20_000_000 } },
    },
  };
  tree = renderComponent(AiAnnotationPanel, runtime, propsB);
  buttonByText(tree, "确认并开始").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, propsB);
  check(nRun === 0, "确认期间整集范围变化时不调用下游运行入口");
  check(pageText(tree).includes("运行条件在确认期间已变化"),
    "整集范围变化后显示 fail-closed 错误");
}

// ============================================================================
// 2c. 标注面板：重复点击只打开一个确认；取消不调用下游
// ============================================================================
console.log("标注面板：重复确认与取消");
{
  const { React, runtime } = createHooks();
  const { load, confirmState } = makeLoader(React);
  const { AiAnnotationPanel } = load("ai/AiAnnotationPanel.tsx");
  let nRun = 0;
  const fnRun = () => { nRun += 1; };
  const props = {
    lifecycle: { kind: "idle" },
    readiness: { kind: "ready", profile: kReadyProfile },
    onAuthorizeRun: fnRun,
  };
  let tree = renderComponent(AiAnnotationPanel, runtime, props);
  const jsStart = buttonByAriaLabel(tree, "AI 标注");
  jsStart.props.onClick();
  jsStart.props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, props);
  check(confirmState.options.length === 1, "重复点击只打开一个外发确认");
  check(nRun === 0, "确认前没有下游调用");

  buttonByText(tree, "取消").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, props);
  check(nRun === 0, "取消确认不调用下游运行入口");
  const jsAfterCancel = buttonByAriaLabel(tree, "AI 标注");
  check(jsAfterCancel !== undefined && jsAfterCancel.props.disabled === false,
    "取消后按钮仍可点，可重新发起确认");
}

// ============================================================================
// 2d. 标注面板：确认期间 lifecycle/callback 变化 -> fail closed
// ============================================================================
console.log("标注面板：确认期间 lifecycle/callback 变化 fail closed");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiAnnotationPanel } = load("ai/AiAnnotationPanel.tsx");
  let nRun = 0;
  const fnRun = () => { nRun += 1; };
  const propsA = {
    lifecycle: { kind: "idle" },
    readiness: { kind: "ready", profile: kReadyProfile },
    onAuthorizeRun: fnRun,
  };
  let tree = renderComponent(AiAnnotationPanel, runtime, propsA);
  buttonByAriaLabel(tree, "AI 标注").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, propsA);

  const propsRunning = { ...propsA, lifecycle: { kind: "running", message: "已开始其它运行" } };
  tree = renderComponent(AiAnnotationPanel, runtime, propsRunning);
  buttonByText(tree, "确认并开始").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, propsRunning);
  check(nRun === 0, "确认期间进入 running 时不调用下游");
  check(pageText(tree).includes("运行条件在确认期间已变化"),
    "lifecycle 变化后显示 fail-closed 错误");
}

{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiAnnotationPanel } = load("ai/AiAnnotationPanel.tsx");
  let nA = 0;
  let nB = 0;
  const fnA = () => { nA += 1; };
  const fnB = () => { nB += 1; };
  const propsA = {
    lifecycle: { kind: "idle" },
    readiness: { kind: "ready", profile: kReadyProfile },
    onAuthorizeRun: fnA,
  };
  let tree = renderComponent(AiAnnotationPanel, runtime, propsA);
  buttonByAriaLabel(tree, "AI 标注").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, propsA);

  const propsB = { ...propsA, onAuthorizeRun: fnB };
  tree = renderComponent(AiAnnotationPanel, runtime, propsB);
  buttonByText(tree, "确认并开始").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, propsB);
  check(nA === 0 && nB === 0, "确认期间 callback 变化时不调用任一运行入口");
  check(pageText(tree).includes("运行条件在确认期间已变化"),
    "callback 变化后显示 fail-closed 错误");
}

{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiAnnotationPanel } = load("ai/AiAnnotationPanel.tsx");
  let nRun = 0;
  const fnRun = () => { nRun += 1; };
  const propsA = {
    lifecycle: { kind: "idle" },
    readiness: { kind: "ready", profile: kReadyProfile },
    onAuthorizeRun: fnRun,
  };
  let tree = renderComponent(AiAnnotationPanel, runtime, propsA);
  buttonByAriaLabel(tree, "AI 标注").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, propsA);

  const propsNotReady = {
    ...propsA,
    readiness: { kind: "not_ready", reason: "调用方撤回 ready" },
  };
  tree = renderComponent(AiAnnotationPanel, runtime, propsNotReady);
  buttonByText(tree, "确认并开始").props.onClick();
  await settle();
  tree = renderComponent(AiAnnotationPanel, runtime, propsNotReady);
  check(nRun === 0, "确认期间 readiness 撤回时不调用下游");
  check(pageText(tree).includes("运行条件在确认期间已变化"),
    "readiness 撤回后显示 fail-closed 错误");
}

// ============================================================================
// 3. 标注控制：running/failed/stale 只经 role=status 活区呈现
// ============================================================================
console.log("标注控制：running/failed/stale 生命周期");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiAnnotationPanel } = load("ai/AiAnnotationPanel.tsx");

  let tree = renderComponent(AiAnnotationPanel, runtime, {
    lifecycle: { kind: "running", message: "正在分析 3 个窗口" },
    readiness: { kind: "ready", profile: kReadyProfile },
  });
  const jsRunning = buttonByAriaLabel(tree, "AI 标注");
  check(jsRunning !== undefined && jsRunning.props["aria-busy"] === true,
    "running 时按钮 aria-busy=true");
  check(jsRunning?.props.disabled === true, "running 时按钮禁用，不重复发起");
  const vRunningStatus = nodeByRole(tree, "status");
  check(vRunningStatus.length === 1 &&
        pageText(vRunningStatus[0]).includes("正在分析 3 个窗口"),
    "running 状态行展示进度说明");
  check(vRunningStatus[0].props["aria-live"] === "polite", "状态行是 polite 活区");

  tree = renderComponent(AiAnnotationPanel, runtime, {
    lifecycle: { kind: "failed", message: "上游超时" },
    readiness: { kind: "ready", profile: kReadyProfile },
  });
  const vFailedStatus = nodeByRole(tree, "status");
  check(vFailedStatus.length === 1 &&
        pageText(vFailedStatus[0]).includes("AI 标注失败：上游超时"),
    "failed 经状态行如实展示「AI 标注失败：<message>」");
  check(nodeByRole(tree, "alert").length === 0, "普通失败不伪装成确认 fail-closed");

  tree = renderComponent(AiAnnotationPanel, runtime, {
    lifecycle: { kind: "stale", reason: "任务来源版本已变化" },
    readiness: { kind: "ready", profile: kReadyProfile },
  });
  const vStaleStatus = nodeByRole(tree, "status");
  check(vStaleStatus.length === 1 &&
        pageText(vStaleStatus[0]).includes("AI 结果已过期：任务来源版本已变化"),
    "stale 经状态行展示「AI 结果已过期：<reason>」");
}

// ============================================================================
// 4. 标注控制：result 只在状态行报告计数，不再占位来源/逐条草稿
// ============================================================================
console.log("标注控制：result 计数与无插入动作");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiAnnotationPanel } = load("ai/AiAnnotationPanel.tsx");
  const vItems = Array.from({ length: 7 }, (_, i) => mkDraftItem(i + 1));
  const tree = renderComponent(AiAnnotationPanel, runtime, {
    lifecycle: { kind: "result", items: vItems, ignored_count: 2 },
    readiness: { kind: "ready", profile: kReadyProfile },
  });
  const vResultStatus = nodeByRole(tree, "status");
  check(vResultStatus.length === 1 &&
        pageText(vResultStatus[0]).includes("已加入草稿 7 条 · 忽略 2 条"),
    "result 状态行展示 added/ignored 计数");
  check(!pageText(tree).includes("label-1") && !pageText(tree).includes("task-1") &&
        !pageText(tree).includes("另有 2 条草稿") && !pageText(tree).includes("等 4 个来源"),
    "不再渲染来源清单与逐条草稿行");
  check(buttonByText(tree, "确认并开始") === undefined &&
        !nodeByName(tree, "button").some((n) => /提交/.test(pageText(n))),
    "result 没有插入确认或正式提交按钮");
  const vResultButtons = nodeByName(tree, "button");
  check(vResultButtons.length === 1 &&
        vResultButtons[0].props["aria-label"] === "AI 标注" &&
        vResultButtons[0].props.disabled === true,
    "result 仅保留一个禁用的 AI 标注按钮");
}

// ============================================================================
// 5. QC 面板：按 buildSegmentQcView 投影行展示中文状态/建议/证据
// ============================================================================
console.log("QC 面板：中文状态、建议与证据定位");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const segmentQc = load("ai/segmentQc.ts");
  const { AiSegmentQcPanel, toAiSegmentQcPanelRows } = load("ai/AiSegmentQcPanel.tsx");

  const jsContext = {
    submission_id: "sub-1",
    round: 2,
    annotation_digest: "a".repeat(64),
    qc_ref_sha256: "b".repeat(64),
  };
  const jsStaleContext = { ...jsContext, round: 1 };
  const segments = [
    { event_id: "e1", kind: "interval", label_id: "c".repeat(32), label_name: "抓取", start_us: 1000, end_us: 2000 },
    { event_id: "e2", kind: "interval", label_id: "c".repeat(32), label_name: "抓取", start_us: 3000, end_us: 4000 },
    { event_id: "e3", kind: "interval", label_id: "c".repeat(32), label_name: "放置", start_us: 5000, end_us: 6000 },
    { event_id: "e4", kind: "point", label_id: "c".repeat(32), label_name: "抓取", start_us: 7000, end_us: 7000 },
    { event_id: "e5", kind: "interval", label_id: "c".repeat(32), label_name: "放置", start_us: 8000, end_us: 9000 },
    { event_id: "e6", kind: "point", label_id: "c".repeat(32), label_name: "抓取", start_us: 9500, end_us: 9500 },
  ];
  const evidence = (strId, nTime) => ({
    evidence_id: strId,
    sha256: "d".repeat(64),
    locator: { time_us: nTime, camera_key: "head" },
  });
  const result = (strId, strResult, jsExtra = {}) => ({
    event_id: strId,
    result: strResult,
    message: `说明 ${strId}`,
    evidence: [],
    context: jsContext,
    ...jsExtra,
  });
  const view = segmentQc.buildSegmentQcView({
    segments,
    results: [
      result("e1", "SUPPORTED", { evidence: [evidence("ev-1", 1200)] }),
      result("e2", "PROBLEM", { evidence: [evidence("ev-2", 3200)] }),
      result("e3", "INSUFFICIENT_EVIDENCE"),
      result("e5", "PROBLEM", { context: jsStaleContext, evidence: [evidence("ev-5", 8200)] }),
    ],
    timed_out_event_ids: ["e4"],
    current_context: jsContext,
  });
  const rows = toAiSegmentQcPanelRows(view.rows, {
    e1: "\u0000 建议保持范围 \n",
    e2: "建议复核起点边界",
  });
  let nSeek = -1;
  let tree = renderComponent(AiSegmentQcPanel, runtime, {
    rows,
    onSeekEvidence: (nTime) => { nSeek = nTime; },
  });
  check(pageText(tree).includes("AI 分段质检") &&
        !pageText(tree).includes("QC_SEGMENT_REVIEW v2"),
    "展示用户向标题，不显示内部 prompt 版本");
  check(!pageText(tree).includes("规则 QA 结果独立"), "移除重复的功能边界说明段落");
  check(pageText(tree).includes("支持") && pageText(tree).includes("发现问题") &&
        pageText(tree).includes("证据不足") && pageText(tree).includes("检查超时") &&
        pageText(tree).includes("未检查"),
    "五种中文结论均可见");
  check(pageText(tree).includes("已过期") && pageText(tree).includes("当前"),
    "当前/已过期分开显示");
  check(pageText(tree).includes("建议：建议保持范围") &&
        pageText(tree).includes("建议：建议复核起点边界"),
    "建议清洗后展示");
  check(pageText(tree).includes("ev-1") && pageText(tree).includes("ev-2"),
    "展示实际 evidence_id");
  const vSeekButtons = nodeByName(tree, "button").filter((n) => pageText(n).trim() === "定位");
  check(vSeekButtons.length > 0, "有定位按钮");
  vSeekButtons[0].props.onClick();
  check(nSeek === 1200, "定位走注入回调与证据 time_us");
  check(nodeByName(tree, "a").length === 0, "没有拼出的证据 URL");
  check(!nodeByName(tree, "button").some((n) =>
        /通过|批准|APPROVED|PASS/.test(pageText(n))), "没有审批动作");
}

// ============================================================================
// 6. QC 面板：loading/error/empty 与无回调时不伪造链接
// ============================================================================
console.log("QC 面板：loading/error/empty");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiSegmentQcPanel, toAiSegmentQcPanelRows } = load("ai/AiSegmentQcPanel.tsx");

  let tree = renderComponent(AiSegmentQcPanel, runtime, { rows: [], loading: true });
  check(pageText(tree).includes("正在读取检查结果"), "loading 文案可见");
  check(nodeByName(tree, "p").some((n) => n.props.role === "status"), "loading 有可访问状态");

  tree = renderComponent(AiSegmentQcPanel, runtime, {
    rows: [],
    error: "\u0000 provider boom",
  });
  check(pageText(tree).includes("provider boom"), "error 文案清洗后可见");
  check(nodeByName(tree, "p").some((n) => n.props.role === "alert"), "error 使用 alert");

  tree = renderComponent(AiSegmentQcPanel, runtime, { rows: [] });
  check(pageText(tree).includes("尚未运行分段质检"), "empty 文案简洁可见");
  tree = renderComponent(AiSegmentQcPanel, runtime, {
    rows: [],
    runReadiness: { kind: "not_ready", reason: "AI 能力未启用", hint: "管理员需激活项目 QC" },
    onAuthorizeRun: () => {},
  });
  const jsBlockedStart = buttonByText(tree, "AI 质检未就绪");
  check(jsBlockedStart !== undefined && jsBlockedStart.props.disabled === true,
    "未就绪时启动按钮显示明确阻塞状态且不可点击");
  check(pageText(tree).includes("管理员需激活项目 QC"), "未就绪仍给出下一步提示");

  const row = {
    event_id: "e1",
    event: { event_id: "e1", kind: "interval", label_id: "c".repeat(32), start_us: 0, end_us: 1000 },
    state: "CURRENT",
    conclusion: "PROBLEM",
    conclusion_text: "发现问题",
    message: "说明",
    evidence: [{
      evidence_id: "ev-1",
      sha256: "d".repeat(64),
      locator: { time_us: 500 },
    }],
    seek_us: 500,
  };
  tree = renderComponent(AiSegmentQcPanel, runtime, {
    rows: toAiSegmentQcPanelRows([row]),
  });
  check(pageText(tree).includes("未接入定位"), "无定位回调时不伪造可点链接");
  check(buttonByText(tree, "定位") === undefined, "无回调时不显示定位按钮");
}

// ============================================================================
// 6b. QC 面板：同一门控的启动入口（冻结 submission/round）
// ============================================================================
const kQcRunProfile = {
  consent_scope_id: "scope-qc-1",
  frozen_revision: "qc-rev-3",
  host: "api.r4.codes",
  model: "gpt-5",
  modalities: ["图像", "状态"],
  range: { start_us: 0, end_us: 10_000 },
  submission_id: "sub-1",
  round: 2,
  annotation_digest: "a".repeat(64),
  qc_ref_sha256: "b".repeat(64),
};

console.log("QC 面板：启动入口与冻结上下文");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiSegmentQcPanel } = load("ai/AiSegmentQcPanel.tsx");
  let nRun = 0;
  let jsConfirmed = null;
  const fnRun = (jsScope) => { nRun += 1; jsConfirmed = jsScope; };
  const props = {
    rows: [],
    runReadiness: { kind: "ready", profile: kQcRunProfile },
    onAuthorizeRun: fnRun,
  };
  let tree = renderComponent(AiSegmentQcPanel, runtime, props);
  const jsStart = buttonByText(tree, "启动 AI 质检");
  check(jsStart !== undefined, "QC ready 时面板内显示启动按钮");
  check(!pageText(tree).includes("api.r4.codes") &&
        !pageText(tree).includes("deepseek-v4.1-flash"),
    "结果面板不重复列出外发配置");

  jsStart.props.onClick();
  await settle();
  tree = renderComponent(AiSegmentQcPanel, runtime, props);
  check(pageText(tree).includes("首次外发授权") &&
        pageText(tree).includes("scope-qc-1") &&
        pageText(tree).includes("submission") &&
        pageText(tree).includes("round") &&
        pageText(tree).includes("可能产生 provider 费用"),
    "QC 确认框列出 scope/submission/round/费用");
  check(nRun === 0, "QC 确认前不调用运行入口");

  buttonByText(tree, "确认并启动").props.onClick();
  await settle();
  tree = renderComponent(AiSegmentQcPanel, runtime, props);
  check(nRun === 1, "QC 确认后只调用一次运行入口");
  check(jsConfirmed !== null && jsConfirmed.consent_scope_id === "scope-qc-1" &&
        jsConfirmed.submission_id === "sub-1" && jsConfirmed.round === 2 &&
        jsConfirmed.annotation_digest === "a".repeat(64) &&
        jsConfirmed.qc_ref_sha256 === "b".repeat(64) &&
        Object.isFrozen(jsConfirmed),
    "QC 回调收到冻结 submission/round/digest scope");
}

console.log("QC 面板：确认期间上下文变化 fail closed");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const { AiSegmentQcPanel } = load("ai/AiSegmentQcPanel.tsx");
  let nRun = 0;
  const fnRun = () => { nRun += 1; };
  const propsA = {
    rows: [],
    runReadiness: { kind: "ready", profile: kQcRunProfile },
    onAuthorizeRun: fnRun,
  };
  let tree = renderComponent(AiSegmentQcPanel, runtime, propsA);
  buttonByText(tree, "启动 AI 质检").props.onClick();
  await settle();
  tree = renderComponent(AiSegmentQcPanel, runtime, propsA);

  const propsB = {
    ...propsA,
    runReadiness: {
      kind: "ready",
      profile: { ...kQcRunProfile, round: 3, frozen_revision: "qc-rev-4" },
    },
  };
  tree = renderComponent(AiSegmentQcPanel, runtime, propsB);
  buttonByText(tree, "确认并启动").props.onClick();
  await settle();
  tree = renderComponent(AiSegmentQcPanel, runtime, propsB);
  check(nRun === 0, "QC 确认期间 round/profile 变化时不调用下游");
  check(pageText(tree).includes("QC 运行条件在确认期间已变化"),
    "QC 上下文变化后显示 fail-closed 错误");
}

console.log("QC 面板：重复启动只打开一个确认");
{
  const { React, runtime } = createHooks();
  const { load, confirmState } = makeLoader(React);
  const { AiSegmentQcPanel } = load("ai/AiSegmentQcPanel.tsx");
  let nRun = 0;
  const props = {
    rows: [],
    runReadiness: { kind: "ready", profile: kQcRunProfile },
    onAuthorizeRun: () => { nRun += 1; },
  };
  let tree = renderComponent(AiSegmentQcPanel, runtime, props);
  const jsStart = buttonByText(tree, "启动 AI 质检");
  jsStart.props.onClick();
  jsStart.props.onClick();
  await settle();
  tree = renderComponent(AiSegmentQcPanel, runtime, props);
  check(confirmState.options.length === 1, "QC 重复点击只打开一个确认");
  buttonByText(tree, "确认并启动").props.onClick();
  await settle();
  tree = renderComponent(AiSegmentQcPanel, runtime, props);
  check(nRun === 1, "QC 重复确认只调用一次下游");
}

// ============================================================================
// 7. 纯展示边界：无网络/无 live 接线
// ============================================================================
console.log("纯展示边界：无网络与 live 接线");
{
  for (const strFile of ["ai/AiAnnotationPanel.tsx", "ai/AiSegmentQcPanel.tsx"]) {
    const strSource = readFileSync(join(kRoot, "src", strFile), "utf8");
    check(!/fetch\(|XMLHttpRequest|window\.open|href=/.test(strSource),
      `${strFile} 不含网络/外链`);
  }
  const strAnnotation = readFileSync(join(kRoot, "src", "ai", "AiAnnotationPanel.tsx"), "utf8");
  const strConsent = readFileSync(join(kRoot, "src", "ai", "aiRunConsent.ts"), "utf8");
  check(/useGatedRunConsent/.test(strAnnotation) && /useConfirmAction/.test(strConsent) &&
        /components\/ConfirmDialog/.test(strConsent),
    "标注面板复用共享门控与既有确认约定");
  check(!/type="password"|localStorage|sessionStorage/.test(strAnnotation) &&
        !/fetch\(|XMLHttpRequest|window\.open|href=/.test(strConsent),
    "标注/共享门控不收集密钥、不持久化、不联网");
  const strApp = readFileSync(join(kRoot, "src", "App.tsx"), "utf8");
  check(!/AiAnnotationPanel|AiSegmentQcPanel/.test(strApp),
    "live App 未接入本 lane 组件");
}

if (nFailed > 0) {
  console.error(`\nAI 工作台面板契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\nAI 工作台面板契约全部通过");
