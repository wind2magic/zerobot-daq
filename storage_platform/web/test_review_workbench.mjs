// 单集审核工作台契约（ReviewWorkbench：#/review/<pkg>/<ver>/<ep>）。
//
// 页面把 workspace（useAnnotationWorkspace）、画面/时间轴（PlaybackViews）、
// 质检决策面板（WorkflowEpisodePanel / QcPanel）组合成审计台布局。这些重依赖
// 在桩环境里按名字替换成可观测的替身，测试只断言本页自己的编排行为：
//   - 进入即自动领取（恰一次，重渲染不重复；已有租约/只读/未就绪时不领）；
//   - 质量流开→WorkflowEpisodePanel（带 flow/leaseToken/onJump/onChanged）；
//     关→QcPanel（layout="page"）；未定→读取中文案/错误；
//   - 点问题行 = 暂停 + 跳转（onJump → setPlaying(false)+seekTo）；
//   - 画面可收起/展开；Episode 下拉切换；结果缺失补录横幅；
//   - 各类横幅（错误/只读原因/租约警告/发布成功/提交冲突/离开确认）。
// 运行：node web/test_review_workbench.mjs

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
const flatText = (node) => textOf(node).join("");
const buttonIn = (node, strText) =>
  nodes(node).find((x) => x.type === "button" && textOf(x).join("").trim() === strText) ?? null;

// 可变工作台状态：替身 hook 直接返回这个对象，测试里改字段即可改变页面输入。
// 追踪一律用闭包引用 ws（组件会解构调用这些方法，不能用 this）。
function makeWorkspace() {
  const ws = {
    quality: null,
    leaseToken: null,
    nClearLease: 0, clearLease: () => { ws.nClearLease += 1; },
    status: { enabled: true },
    error: null, note: null, setNote: () => {},
    busy: false,
    episodes: [
      { episode_index: 3, frame_count: 120, duration_us: 4_000_000 },
      { episode_index: 4, frame_count: 60, duration_us: 2_000_000 },
    ],
    labels: [],
    playhead: 0, setCurrentUs: () => {},
    confirmation: { message: null, vResolved: [], resolve: (v) => { ws.confirmation.vResolved.push(v); } },
    playing: true, vPlaying: [], setPlaying: (v) => { ws.playing = v; ws.vPlaying.push(v); },
    focusedKey: null, setFocusedKey: () => {},
    readOnlyReason: null, leaseWarning: null,
    submitState: { kind: "idle" },
    bNavFrozen: false, canEdit: true, bHasLease: false, bReady: true,
    durationUs: 4_000_000,
    saver: { state: "idle", error: null },
    vEpisodePatches: [], updateEpisode: (jsPatch) => { ws.vEpisodePatches.push(jsPatch); },
    cameraRef: { current: null },
    vSeeks: [], seekTo: (us) => { ws.vSeeks.push(us); },
    nClaims: 0, doClaim: async () => { ws.nClaims += 1; },
    doReview: () => {}, doSubmit: () => {},
    feeds: [], strSaveLabel: "已保存",
    episodeRecord: { outcome: "pass" },
    events: [], frames: null,
    nAuxDirty: 0, setAuxDirty: () => { ws.nAuxDirty += 1; },
    readError: null,
  };
  const makeQuality = (bEnabled, jsFlow = null, strError = null) => {
    const quality = {
      bEnabled, jsFlow, strError, nAccepts: 0, nRefreshes: 0,
      accept: () => { quality.nAccepts += 1; },
      refresh: async () => { quality.nRefreshes += 1; },
    };
    return quality;
  };
  ws.quality = makeQuality(null);
  ws.makeQuality = makeQuality;
  return ws;
}

async function renderWorkbench(jsWorkspace, jsProps = {}) {
  const { React, runtime } = createHooks();
  // 页面只用到 document.getElementById 做「AI 质检」跳转：替身记录滚动/聚焦。
  const vDomCalls = [];
  const fakeDocument = {
    getElementById: (strId) => (["rwc-ai-qc", "rwc-playback", "rwc-timeline"].includes(strId) ? {
      scrollIntoView: (jsOpts) => vDomCalls.push({ strId, fn: "scrollIntoView", jsOpts }),
      focus: (jsOpts) => vDomCalls.push({ strId, fn: "focus", jsOpts }),
    } : null),
  };
  // 页面用到的 ConfirmDialog 替身：记录确认请求并按调用方指定的结果返回。
  const vConfirmCalls = [];
  const confirmStub = {
    useConfirmAction: () => ({
      elConfirm: null,
      request: async (jsOptions) => {
        vConfirmCalls.push(jsOptions);
        return jsProps.bConfirmAccept === true;
      },
    }),
  };
  const jsAiQc = {
    bFeatureAvailable: false, rows: [], loading: false, error: null,
    staleNotice: null, scopeNote: null,
    readiness: { kind: "not_ready", reason: "测试未接入 AI QC" },
    windows: [], selectedWindowId: null, selectWindow: () => {},
    coverageNote: null, statusNote: null, previousNotice: null,
    ...(jsProps.jsAiQc ?? {}),
    authorizeRun: jsProps.jsAiQc?.authorizeRun ?? (async () => {}),
  };
  // 曲线 hook 在页面里按默认状态替身：返回 hidden，等专门用例用 jsCurveState 指定。
  const stubs = {
    WorkflowEpisodePanel: (props) => ({ type: "WorkflowEpisodePanel", props }),
    QcPanel: (props) => ({ type: "QcPanel", props }),
    PlaybackCameras: (props) => ({ type: "PlaybackCameras", props }),
    PlaybackTimeline: (props) => ({ type: "PlaybackTimeline", props }),
    ReviewCurvesPanel: (props) => ({ type: "ReviewCurvesPanel", props }),
    useAnnotationWorkspace: () => jsWorkspace,
    useReviewCurves: (api, strScope, jsRoute, jsFlow) => (typeof jsProps.jsCurveState === "function"
      ? jsProps.jsCurveState(jsRoute, jsFlow)
      : jsProps.jsCurveState ?? { kind: "hidden" }),
  };
  const loadMod = (strFile) => {
    const module = { exports: {} };
    vm.runInNewContext(compile(strFile), {
      module, exports: module.exports,
      require: (name) => {
        if (name === "react") return React;
        if (name === "react/jsx-runtime") return jsx;
        if (name.endsWith("components/ConfirmDialog")) return confirmStub;
        if (name.includes("ai/aiRunConsent")) return loadMod("ai/aiRunConsent.ts");
        if (name.includes("ai/useAiQcRun")) return { useAiQcRun: () => jsAiQc };
        if (name.includes("AiSegmentQcPanel")) return {
          AiSegmentQcPanel: (props) => ({ type: "AiSegmentQcPanel", props }),
          buildAiQcRunConfirm: (jsProfile) => ({
            strTitle: "向模型发送授权输入并启动 AI 分段检查？",
            strConfirmLabel: "确认并启动",
            arrDetails: [{ strLabel: "相机", strValue: jsProfile.camera_key ?? "未提供" }],
          }),
          sameAiQcRunScope: (a, b) => a.consent_scope_id === b.consent_scope_id,
        };
        if (name.includes("useAnnotationWorkspace")) return stubs;
        if (name.includes("WorkflowEpisodePanel")) return stubs;
        if (name.includes("PlaybackViews")) return stubs;
        if (name.includes("QcPanel")) return stubs;
        if (name.includes("ReviewCurvesPanel")) return stubs;
        if (name.includes("useReviewCurves")) return stubs;
        if (name.includes("annotation/model")) return loadMod("annotation/model.ts");
        return new Proxy({}, { get: (_, key) => String(key) });
      },
      Date, console,
      document: fakeDocument,
      setInterval: () => 1, clearInterval() {},
    }, { filename: strFile });
    return module.exports;
  };
  const Page = loadMod("pages/ReviewWorkbench.tsx").ReviewWorkbenchPage;
  let page = null;
  const vOpened = [];
  const render = () => {
    runtime.active.cursor = 0;
    runtime.dirty = false;
    page = Page({
      api: {}, packageId: "p".repeat(24), version: 5, episode: 3,
      onBack: () => vOpened.push("back"), onEpisodeChange: () => {},
      ...jsProps,
    });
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
  return { render, update, get page() { return page; }, get vOpened() { return vOpened; },
           vDomCalls, vConfirmCalls };
}

// 桩组件以函数元素嵌在 JSX 里（type 是函数），按替身函数名定位。
const findPanel = (page, strType) =>
  nodes(page).find((x) => typeof x.type === "function" && x.type.name === strType) ?? null;

// ---- 进入即领取 -------------------------------------------------------------
{
  console.log("审核工作台：进入即自动领取，恰一次");
  const ws = makeWorkspace();
  const r = await renderWorkbench(ws);
  await r.update();
  check(ws.nClaims === 1, "可编辑且未持有租约时自动 doClaim 一次");
  // 重渲染（收起画面）不重复领取。
  buttonIn(r.page, "收起画面").props.onClick();
  await r.update();
  check(ws.nClaims === 1, "后续重渲染不重复领取");
  check(buttonIn(r.page, "展开画面") !== null, "收起后可再展开");
}
{
  console.log("审核工作台：已有租 lease / 只读 / 未就绪时不自动领取");
  const wsLease = makeWorkspace(); wsLease.bHasLease = true;
  await renderWorkbench(wsLease);
  check(wsLease.nClaims === 0, "已持有租约不再领取");

  const wsRo = makeWorkspace(); wsRo.canEdit = false;
  await renderWorkbench(wsRo);
  check(wsRo.nClaims === 0, "只读模式不领取");

  const wsBusy = makeWorkspace(); wsBusy.busy = true;
  await renderWorkbench(wsBusy);
  check(wsBusy.nClaims === 0, "忙时不领取（等空闲轮再领）");
}

// ---- 质量流开：WorkflowEpisodePanel 编排 -------------------------------------
{
  console.log("审核工作台：质量流开启时嵌入 WorkflowEpisodePanel 并接线");
  const jsFlow = { package_id: "p".repeat(24), episode_index: 3, state: "AWAITING_REVIEW", revision: 2, round: 1 };
  const ws = makeWorkspace();
  ws.quality = ws.makeQuality(true, jsFlow);
  ws.leaseToken = "lease-1";
  const r = await renderWorkbench(ws);
  const panel = findPanel(r.page, "WorkflowEpisodePanel");
  check(panel !== null, "质量流开启渲染 WorkflowEpisodePanel");
  check(panel?.props?.flow === jsFlow && panel?.props?.leaseToken === "lease-1",
        "flow 与租约令牌透传给面板");
  // onChanged：接受新 flow 并刷新。
  await panel.props.onChanged({ ...jsFlow, state: "RETURNED" });
  await r.update();
  check(ws.quality.nAccepts === 1 && ws.quality.nRefreshes >= 1, "面板 onChanged → accept + refresh");
  // onJump：暂停并定位。
  panel.props.onJump(123_456);
  await r.update();
  check(ws.vPlaying[ws.vPlaying.length - 1] === false && ws.vSeeks[ws.vSeeks.length - 1] === 123_456,
        "onJump 暂停画面并 seek 到问题区间");
  // onUnsavedChange → setAuxDirty。
  panel.props.onUnsavedChange(true);
  check(ws.nAuxDirty === 1, "面板脏状态透传给 workspace");
  // onRelease → clearLease。
  panel.props.onRelease();
  check(ws.nClearLease === 1, "面板释放回调透传 clearLease");
}

// ---- 质量流关：QcPanel 兜底 ---------------------------------------------------
{
  console.log("审核工作台：质量流关闭时回退 QcPanel（layout=page）");
  const ws = makeWorkspace();
  ws.quality = ws.makeQuality(false);
  const r = await renderWorkbench(ws);
  const panel = findPanel(r.page, "QcPanel");
  check(panel !== null && findPanel(r.page, "WorkflowEpisodePanel") === null,
        "质量流关闭渲染 QcPanel 而非工作流面板");
  check(panel?.props?.layout === "page" && panel?.props?.sourceVersion === 5
        && panel?.props?.episode === 3,
        "QcPanel 按页面布局接收包/版本/集参数");
}

// ---- 质量流未定 --------------------------------------------------------------
{
  console.log("审核工作台：质量流读取中/失败");
  const ws = makeWorkspace();
  const r = await renderWorkbench(ws);
  check(flatText(r.page).includes("正在读取质检状态…"), "读取中显示等待文案");

  const wsErr = makeWorkspace();
  wsErr.quality = wsErr.makeQuality(null, null, "质量网关 502");
  const rErr = await renderWorkbench(wsErr);
  check(flatText(rErr.page).includes("质量网关 502"), "读取失败原样展示错误");
}

// ---- 画面与时间轴 -----------------------------------------------------------
{
  console.log("审核工作台：画面可收起，时间轴常驻");
  const ws = makeWorkspace();
  ws.quality = ws.makeQuality(false);
  const r = await renderWorkbench(ws);
  check(findPanel(r.page, "PlaybackCameras") !== null && findPanel(r.page, "PlaybackTimeline") !== null,
        "默认画面与全片时间轴都在");
  const btnToggle = buttonIn(r.page, "收起画面");
  check(btnToggle?.props?.["aria-pressed"] === false, "收起按钮带 aria-pressed");
  btnToggle.props.onClick();
  await r.update();
  check(findPanel(r.page, "PlaybackCameras") === null && findPanel(r.page, "PlaybackTimeline") !== null,
        "收起画面后时间轴仍在");
  check(buttonIn(r.page, "展开画面")?.props?.["aria-pressed"] === true, "展开按钮状态翻转");
}

// ---- Episode 切换与结果补录 ---------------------------------------------------
{
  console.log("审核工作台：Episode 下拉切换与结果缺失补录");
  const vEpisodes = [];
  const ws = makeWorkspace();
  ws.episodeRecord = { outcome: null };
  ws.bHasLease = true;
  const r = await renderWorkbench(ws, { episode: 3, onEpisodeChange: (n) => vEpisodes.push(n) });
  const strText = flatText(r.page);
  check(strText.includes("#3") && strText.includes("#4"), "Episode 下拉列出工作台的集");
  check(strText.includes("这集还没填结果"), "结果缺失时出现补录提示");
  const selectEpisode = nodes(r.page).find((x) => x.type === "select" && String(x.props?.value) === "3");
  selectEpisode.props.onChange({ target: { value: "4" } });
  check(vEpisodes.length === 1 && vEpisodes[0] === 4, "切换集号透传 onEpisodeChange");

  const selectOutcome = nodes(r.page).find((x) => x.type === "select" && x.props?.value === "");
  check(selectOutcome !== null, "补录下拉存在");
  selectOutcome.props.onChange({ target: { value: "pass" } });
  check(ws.vEpisodePatches.length === 1 && ws.vEpisodePatches[0].outcome === "pass",
        "补录选择写入 episode outcome");
}

// ---- 横幅：错误 / 只读 / 租约警告 / 发布 / 冲突 / 确认 ------------------------
{
  console.log("审核工作台：状态横幅与离开确认");
  const ws = makeWorkspace();
  ws.error = "读取失败X";
  ws.readError = "记录损坏Y";
  ws.readOnlyReason = "他人持有租约";
  ws.leaseWarning = "租约即将过期";
  ws.submitState = { kind: "published", version: 6 };
  const r = await renderWorkbench(ws);
  const strText = flatText(r.page);
  check(strText.includes("读取失败X") && strText.includes("记录损坏Y"), "错误与读取失败横幅展示");
  check(strText.includes("他人持有租约") && strText.includes("租约即将过期"), "只读原因与租约警告展示");
  check(strText.includes("已发布：v6"), "发布成功横幅带新版本号");
  check(buttonIn(r.page, "重试进入") !== null, "无租约且只读时可重试进入");
  buttonIn(r.page, "重试进入").props.onClick();
  await r.update();
  check(ws.nClaims >= 2, "重试进入触发 doClaim");

  const wsConflict = makeWorkspace();
  wsConflict.submitState = { kind: "conflict", message: "版本已被他人提交", currentVersion: 8 };
  const rConflict = await renderWorkbench(wsConflict);
  const strConflict = flatText(rConflict.page);
  check(strConflict.includes("提交冲突：版本已被他人提交") && strConflict.includes("v8"),
        "提交冲突横幅带原因与当前版本");

  const wsConfirm = makeWorkspace();
  wsConfirm.confirmation.message = "放弃未保存的修改？";
  wsConfirm.canEdit = false; // 避免自动领取干扰计数
  const rConfirm = await renderWorkbench(wsConfirm);
  const strConfirm = flatText(rConfirm.page);
  check(strConfirm.includes("放弃未保存的修改？"), "确认横幅出现");
  buttonIn(rConfirm.page, "保留草稿").props.onClick();
  check(wsConfirm.confirmation.vResolved[0] === false, "保留草稿 resolve(false)");
  buttonIn(rConfirm.page, "放弃修改并继续").props.onClick();
  check(wsConfirm.confirmation.vResolved[1] === true, "放弃修改 resolve(true)");
}

// ---- 曲线面板挂载 -----------------------------------------------------------
{
  console.log("审核工作台：曲线面板只在有状态时挂载，并共用同一播放头");
  const ws = makeWorkspace();
  const hidden = await renderWorkbench(ws);
  check(findPanel(hidden.page, "ReviewCurvesPanel") === null, "hidden 状态不挂载面板");

  const wsLoaded = makeWorkspace();
  const jsCurveState = { kind: "none" };
  const shown = await renderWorkbench(wsLoaded, { jsCurveState });
  const jsPanel = findPanel(shown.page, "ReviewCurvesPanel");
  check(jsPanel !== null, "非 hidden 状态挂载面板");
  check(jsPanel && jsPanel.props.jsState === jsCurveState, "面板拿到同一状态对象");
  check(jsPanel && jsPanel.props.playhead === wsLoaded.playhead, "面板与画面/时间轴共用播放头");
  const arrSeeksBefore = wsLoaded.vSeeks.length;
  if (jsPanel?.props.onSeek) jsPanel.props.onSeek(1_500_000);
  check(wsLoaded.vSeeks.length === arrSeeksBefore + 1
        && wsLoaded.vSeeks[wsLoaded.vSeeks.length - 1] === 1_500_000, "面板定位走工作台 seekTo");
  check(wsLoaded.vPlaying[wsLoaded.vPlaying.length - 1] === false, "定位前先暂停");
}

// ---- 身份输入：路由/流转的任何一项变化都要传到 hook --------------------------
{
  console.log("审核工作台：曲线身份取自当前路由与固定 QC 版本，切换集号即换身份");
  const ws = makeWorkspace();
  const vSeen = [];
  const readState = (jsRoute, jsFlow) => { vSeen.push({ jsRoute, jsFlow }); return { kind: "none" }; };
  const r = await renderWorkbench(ws, { jsCurveState: readState });
  const jsFirst = vSeen[vSeen.length - 1];
  check(jsFirst.jsRoute.strPackageId === "p".repeat(24) && jsFirst.jsRoute.nEpisode === 3,
        "身份带当前包与集号");
  check(jsFirst.jsFlow.strQcPackageId === "" && jsFirst.jsFlow.nQcVersion === 0,
        "没有质检流转时不伪造 QC 版本");
  check(jsFirst.jsFlow.bSchema2 === false, "非 schema=2 时 hook 会把面板隐藏");

  // 换集：路由变化必须让 hook 收到新集号（hook 据此换身份键、遮蔽旧曲线）。
  const wsSwitch = makeWorkspace();
  wsSwitch.quality = wsSwitch.makeQuality(true, {
    quality_mode: "annotated_multimodal_v1", quality_report_schema_version: "2",
    generation: 4, qc_ref: { package_id: "q".repeat(24), version: 9, report_sha256: "a".repeat(64) },
  });
  const vRoutes = [];
  await renderWorkbench(wsSwitch, {
    jsCurveState: (jsRoute, jsFlow) => {
      vRoutes.push({ nEpisode: jsRoute.nEpisode, nQcVersion: jsFlow.nQcVersion,
                     strReport: jsFlow.jsQcRef?.report_sha256 });
      return { kind: "loaded", verified: { identity: { nEpisode: jsRoute.nEpisode },
        ref: {}, sidecar: { t_us: [0, 100], gaps_us: [], series: [] }, bGapsKnown: true,
        strAlignment: "aligned" } };
    },
    onEpisodeChange: () => {},
  });
  check(vRoutes[vRoutes.length - 1].nQcVersion === 9, "身份带固定的 QC 版本");
  check(vRoutes[vRoutes.length - 1].strReport === "a".repeat(64), "身份带流转的报告摘要");
  check(vRoutes[vRoutes.length - 1].nEpisode === 3, "首次渲染用当前集号");
  // 换集：上层改写路由后重渲染，身份键里的集号必须随之变化（hook 据此遮蔽旧曲线）。
  await renderWorkbench(wsSwitch, {
    episode: 4,
    jsCurveState: (jsRoute) => {
      vRoutes.push({ nEpisode: jsRoute.nEpisode });
      return { kind: "loading" };
    },
  });
  check(vRoutes[vRoutes.length - 1].nEpisode === 4, "换集后身份键里的集号随之变化");
}

// ---- AI 质检入口（播放栏）与右栏结果区 -------------------------------------
{
  console.log("审核工作台：播放栏 AI 质检入口直接开确认，右栏只放结果/就绪");
  // 就绪：点击直接打开既有外发确认；取消不创建。
  let nAuthorized = 0;
  const wsReady = makeWorkspace();
  wsReady.quality = wsReady.makeQuality(false);
  wsReady.bHasLease = true;
  wsReady.leaseToken = "lease-1";
  const jsProfile = { consent_scope_id: "scope-1", frozen_revision: "rev-1", host: "h",
    model: "m", modalities: ["图像"], range: { start_us: 0, end_us: 5_000_000 },
    submission_id: "sub-1", round: 1, annotation_digest: "a".repeat(64),
    qc_ref_sha256: "b".repeat(64), window_id: "qcw-0-5000000-1", camera_key: "head" };
  const rReady = await renderWorkbench(wsReady, {
    jsAiQc: { readiness: { kind: "ready", profile: jsProfile },
              authorizeRun: async () => { nAuthorized += 1; } },
    bConfirmAccept: false,
  });
  const elCameras = findPanel(rReady.page, "PlaybackCameras");
  const vEntry = nodes(elCameras.props.extraControls);
  const btnEntry = vEntry.find((x) => x.type === "button");
  check(btnEntry !== null && textOf(btnEntry).join("").trim() === "AI 质检",
    "播放栏「播放」旁有 AI 质检主动作");
  check(btnEntry?.props?.id === "rwc-ai-qc-entry", "入口有稳定选择器 #rwc-ai-qc-entry");
  check(!flatText(elCameras.props.extraControls).includes("可启动"),
    "就绪时不再重复「可启动」文案（省宽度）");
  check(buttonIn(rReady.page, "AI 质检") === null, "工具条不再有第二个 AI 质检入口");
  btnEntry.props.onClick();
  await rReady.update();
  check(rReady.vConfirmCalls.length === 1, "点击直接打开既有外发确认（不隐藏点击）");
  check(rReady.vConfirmCalls[0].strTitle.includes("启动 AI 分段检查"),
    "确认框就是既有的外发授权确认");
  check(nAuthorized === 0, "取消确认不创建任务");
  const elPanel = findPanel(rReady.page, "AiSegmentQcPanel");
  check(elPanel?.props?.onAuthorizeRun === undefined &&
        elPanel?.props?.bShowRunEntry === false,
    "右栏面板只放结果/就绪，不再有第二个启动按钮");
  check(findPanel(rReady.page, "AiSegmentQcPanel") !== null, "仍然只有一个 AI 面板实例");
}
{
  console.log("审核工作台：确认通过才运行；缺租约时入口复用既有领取动作");
  let nAuthorized = 0;
  const ws = makeWorkspace();
  ws.quality = ws.makeQuality(false);
  ws.bHasLease = true;
  ws.leaseToken = "lease-1";
  const jsProfile = { consent_scope_id: "scope-1", frozen_revision: "rev-1", host: "h",
    model: "m", modalities: ["图像"], range: { start_us: 0, end_us: 5_000_000 },
    submission_id: "sub-1", round: 1, annotation_digest: "a".repeat(64),
    qc_ref_sha256: "b".repeat(64), window_id: "qcw-0-5000000-1" };
  const r = await renderWorkbench(ws, {
    jsAiQc: { readiness: { kind: "ready", profile: jsProfile },
              authorizeRun: async () => { nAuthorized += 1; } },
    bConfirmAccept: true,
  });
  const btn = nodes(findPanel(r.page, "PlaybackCameras").props.extraControls)
    .find((x) => x.type === "button");
  btn.props.onClick();
  await r.update();
  check(nAuthorized === 1, "确认通过后只调用一次运行入口");

  // 缺租约：入口仍在，点击复用既有 doClaim，不绕过租约。
  const wsNoLease = makeWorkspace();
  wsNoLease.quality = wsNoLease.makeQuality(false);
  wsNoLease.bHasLease = false;
  wsNoLease.canEdit = true;
  const rNoLease = await renderWorkbench(wsNoLease);
  const elEntry = nodes(findPanel(rNoLease.page, "PlaybackCameras").props.extraControls);
  const btnNoLease = elEntry.find((x) => x.type === "button");
  check(btnNoLease !== null, "缺租约时入口仍可见");
  check(flatText(findPanel(rNoLease.page, "PlaybackCameras").props.extraControls)
        .includes("需要本集审核权"), "缺租约时给出简短本地原因");
  // 不能领取时给出「见下方说明」（结果区在下方，不再是右侧）。
  const wsReadOnly = makeWorkspace();
  wsReadOnly.quality = wsReadOnly.makeQuality(false);
  wsReadOnly.canEdit = false;
  const rReadOnly = await renderWorkbench(wsReadOnly);
  check(flatText(findPanel(rReadOnly.page, "PlaybackCameras").props.extraControls)
        .includes("见下方说明"), "未就绪时指向下方的结果/说明区");
  const nClaimsBefore = wsNoLease.nClaims;
  btnNoLease.props.onClick();
  await rNoLease.update();
  check(wsNoLease.nClaims === nClaimsBefore + 1, "点击复用既有领取动作");
  check(rNoLease.vConfirmCalls.length === 0, "缺租约时不打开外发确认");
}
{
  console.log("审核工作台：收起画面时入口改挂工具条，始终只有一个可达入口");
  const ws = makeWorkspace();
  ws.quality = ws.makeQuality(false);
  const r = await renderWorkbench(ws);
  const nBefore = nodes(findPanel(r.page, "PlaybackCameras").props.extraControls)
    .filter((x) => x.type === "button").length;
  check(nBefore === 1, "展开时入口只在播放栏");
  buttonIn(r.page, "收起画面").props.onClick();
  await r.update();
  check(findPanel(r.page, "PlaybackCameras") === null, "收起后播放栏不渲染");
  const btnToolbar = buttonIn(r.page, "AI 质检");
  check(btnToolbar !== null, "收起后工具条出现等价入口");
  check(nodes(r.page).filter((x) => x.type === "button" &&
        textOf(x).join("").trim() === "AI 质检").length === 1, "始终只有一个可达入口");
}
{
  console.log("审核工作台：AI 结果单独一行横跨两栏，右栏只留规则 QC");
  const ws = makeWorkspace();
  ws.quality = ws.makeQuality(true, { package_id: "p".repeat(24), episode_index: 3,
    state: "AWAITING_REVIEW", revision: 2, round: 1 });
  const jsRow = { event_id: "e1", event: { event_id: "e1", kind: "interval",
    label_id: "c".repeat(32), start_us: 0, end_us: 1000 }, state: "CURRENT",
    conclusion: "PROBLEM", conclusion_text: "发现问题", message: "起点偏晚",
    evidence: [], seek_us: null };
  const r = await renderWorkbench(ws, { jsAiQc: { rows: [jsRow] } });
  const elSide = nodes(r.page).find((x) => x.type === "aside");
  check(elSide !== null &&
        !nodes(elSide).some((x) => typeof x.type === "function" &&
          x.type.name === "AiSegmentQcPanel"),
    "右栏不再包含 AI 质检面板（只留规则 QC/人工审核）");
  const elResults = nodes(r.page).find((x) => x.props?.id === "rwc-ai-qc");
  check(elResults !== null && typeof elResults.props.className === "string" &&
        elResults.props.className.includes("rwc-results"),
    "AI 结果区是独立一行（.rwc-results，id=rwc-ai-qc）");
  check(elResults?.props?.tabIndex === -1 &&
        elResults?.props?.["aria-label"] === "AI 分段质检结果" &&
        elResults?.props?.role === "region",
    "结果区可聚焦、有可访问名且是命名区域");
  const elConsole = nodes(r.page).find((x) =>
    typeof x.props?.className === "string" && x.props.className === "rw-console");
  check(elConsole !== undefined &&
        !nodes(elConsole).some((x) => x.props?.id === "rwc-ai-qc"),
    "结果区在固定高度的 .rw-console 之外（兄弟区域，按页面自然流）");
  check(nodes(elResults).some((x) => typeof x.type === "function" &&
        x.type.name === "AiSegmentQcPanel"), "结果区里就是那一个面板实例");
  check(nodes(r.page).filter((x) => typeof x.type === "function" &&
        x.type.name === "AiSegmentQcPanel").length === 1, "仍然只有一个 AI 面板实例");

  // 结果出现后，播放栏旁出现「查看 AI 质检结果」：只滚动/聚焦，不打断播放。
  const elCameras = findPanel(r.page, "PlaybackCameras");
  const btnJump = nodes(elCameras.props.extraControls).find((x) =>
    x.type === "button" && textOf(x).join("").trim() === "查看 AI 质检结果");
  check(btnJump !== null, "有结论后入口旁出现「查看 AI 质检结果」");
  const nSeeks = ws.vSeeks.length;
  const nPlaying = ws.vPlaying.length;
  btnJump.props.onClick();
  await r.update();
  check(r.vDomCalls.some((c) => c.fn === "scrollIntoView" && c.strId === "rwc-ai-qc") &&
        r.vDomCalls.some((c) => c.fn === "focus" && c.strId === "rwc-ai-qc"),
    "点击滚动到结果区并聚焦");
  check(r.vDomCalls.some((c) => c.fn === "focus" && c.jsOpts?.preventScroll === true),
    "聚焦不冲掉 scroll-margin-top 算好的偏移（preventScroll）");
  check(ws.vSeeks.length === nSeeks && ws.vPlaying.length === nPlaying,
    "跳转不打断播放（不暂停、不 seek）");
  check(r.vConfirmCalls.length === 0, "跳转不打开外发确认");

  const rEmpty = await renderWorkbench(ws);
  check(nodes(findPanel(rEmpty.page, "PlaybackCameras").props.extraControls)
        .every((x) => x.type !== "button" ||
          textOf(x).join("").trim() !== "查看 AI 质检结果"),
    "没有结论时不显示跳转入口");
}

// ---- 标注能力关闭 -----------------------------------------------------------
{
  console.log("审核工作台：数据集不支持事件标注时整页提示");
  const ws = makeWorkspace();
  ws.status = { enabled: false, reason: "未生成派生数据" };
  const r = await renderWorkbench(ws);
  const strText = flatText(r.page);
  check(strText.includes("该数据集不支持事件标注") && strText.includes("未生成派生数据"),
        "不支持标注时展示原因");
  check(findPanel(r.page, "PlaybackCameras") === null, "不渲染画面区");
  check(findPanel(r.page, "AiSegmentQcPanel") === null,
        "不支持标注的审核台不挂 AI 分段质检面板");
}

// ---- AI 分段质检常驻 --------------------------------------------------------
{
  console.log("审核工作台：AI 分段质检面板常驻（能力关闭/无结果也显示）");
  const ws = makeWorkspace();
  ws.quality = ws.makeQuality(false);
  const r = await renderWorkbench(ws);
  const panel = findPanel(r.page, "AiSegmentQcPanel");
  check(panel !== null, "能力关闭且没有结果行时仍挂载 AI 质检面板");
  check(panel?.props?.rows?.length === 0, "面板收到空结果行");
  check(panel?.props?.runReadiness?.kind === "not_ready" &&
        panel?.props?.bShowRunEntry === false &&
        panel?.props?.onAuthorizeRun === undefined,
        "面板拿到真实就绪状态，且不再自带启动入口（入口在播放栏）");
  check(panel?.props?.onSeekEvidence !== undefined, "证据定位入口已接入");
  // AI 结果里的「定位」：暂停+seek 之外，还要把画面（或收起后的时间轴）滚回视野。
  panel.props.onSeekEvidence(123_456);
  await r.update();
  check(ws.vPlaying[ws.vPlaying.length - 1] === false &&
        ws.vSeeks[ws.vSeeks.length - 1] === 123_456,
    "AI 定位仍走既有暂停 + seek");
  check(r.vDomCalls.some((c) => c.fn === "scrollIntoView" && c.strId === "rwc-playback"),
    "AI 定位把画面滚回视野（审核员原本停在下方结果区）");
  check(!r.vDomCalls.some((c) => c.fn === "focus"), "只滚动，不抢焦点");
  buttonIn(r.page, "收起画面").props.onClick();
  await r.update();
  const panelCollapsed = findPanel(r.page, "AiSegmentQcPanel");
  panelCollapsed.props.onSeekEvidence(654_321);
  await r.update();
  check(r.vDomCalls.some((c) => c.fn === "scrollIntoView" && c.strId === "rwc-timeline"),
    "画面收起时改把时间轴滚回视野");
  check(r.vConfirmCalls.length === 0, "定位不打开确认、不重跑");
  const strText = flatText(r.page);
  check(!strText.includes("启动 AI 分段检查"), "未就绪时不出现启动入口");
  check(!nodes(r.page).some((x) => typeof x.props?.href === "string"),
        "不给不存在的管理入口拼链接");
}

if (nFailed > 0) {
  console.error(`审核工作台契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("审核工作台契约全部通过");
