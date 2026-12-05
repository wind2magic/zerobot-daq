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
  return { render, update, get page() { return page; }, get vOpened() { return vOpened; } };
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
}

if (nFailed > 0) {
  console.error(`审核工作台契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("审核工作台契约全部通过");
