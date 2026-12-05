// 草稿自动保存的会话代际契约（docs/lerobot-annotation-design.md §7）。
//
// 问题：重领（reset）/切换 episode 后，旧编辑会话仍在途或排队中的保存任务，可能
// 读取新会话的 pending、把新会话的 revision 覆盖成旧值、用旧失败标记/409 回调污染
// 新会话，或在 finally 里清掉新请求的 saving 状态。
//
// 做法：给保存器增加会话代际。入队时捕获代际，任务开始前、以及写入任何 ref/React
// 状态/调用 optOnConflict 前都重新校验；reset 递增代际使旧任务作废。
//
// 本用例用真实 `useDraftAutosave.ts` 源码 + 最小 React 运行时（无浏览器），驱动确定
// 性交错：分别延迟旧请求返回 409 / 成功 / 网络错误，重领后断言新会话状态不受影响。
// 运行：node web/test_draft_autosave.mjs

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
    },
  }).outputText;
};

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`FAIL ${strWhat}`); }
};

// 最小 React 运行时：hooks 绑定到单个持久帧；effect 收集到队列，由调用方冲刷。
function createHooks() {
  const runtime = { frame: { slots: [], cursor: 0 }, effects: [], dirty: false };
  const same = (a, b) =>
    a && b && a.length === b.length && a.every((v, i) => Object.is(v, b[i]));
  const React = {
    useState(initial) {
      const i = runtime.frame.cursor++;
      if (!runtime.frame.slots[i]) {
        runtime.frame.slots[i] = { value: typeof initial === "function" ? initial() : initial };
      }
      return [runtime.frame.slots[i].value, (next) => {
        runtime.frame.slots[i].value =
          typeof next === "function" ? next(runtime.frame.slots[i].value) : next;
        runtime.dirty = true;
      }];
    },
    useRef(initial) {
      const i = runtime.frame.cursor++;
      if (!runtime.frame.slots[i]) runtime.frame.slots[i] = { current: initial };
      return runtime.frame.slots[i];
    },
    useMemo(fn, deps) {
      const i = runtime.frame.cursor++;
      if (!runtime.frame.slots[i] || !same(runtime.frame.slots[i].deps, deps)) {
        runtime.frame.slots[i] = { value: fn(), deps };
      }
      return runtime.frame.slots[i].value;
    },
    useCallback(fn, deps) { return React.useMemo(() => fn, deps); },
    useEffect(fn, deps) {
      const i = runtime.frame.cursor++;
      if (!runtime.frame.slots[i] || !same(runtime.frame.slots[i].deps, deps)) {
        const old = runtime.frame.slots[i];
        runtime.frame.slots[i] = { deps, cleanup: old?.cleanup };
        runtime.effects.push(() => { old?.cleanup?.(); runtime.frame.slots[i].cleanup = fn(); });
      }
    },
  };
  return { React, runtime };
}

// 定时器/窗口桩：把 setTimeout 的回调收集起来，由用例显式触发（确定性防抖）。
function createWindow() {
  const timers = new Map();
  let nNext = 0;
  return {
    timers,
    window: {
      setTimeout(fn) { const id = ++nNext; timers.set(id, fn); return id; },
      clearTimeout(id) { timers.delete(id); },
      setInterval() { return ++nNext; },
      clearInterval() {},
      addEventListener() {},
      removeEventListener() {},
    },
  };
}

// 手工控制的 Promise（deferred）：让"在途保存"停在某个点，便于插入 reset。
function makeDeferred() {
  let fnResolve = null;
  let fnReject = null;
  const p = new Promise((resolve, reject) => { fnResolve = resolve; fnReject = reject; });
  return { p, resolve: fnResolve, reject: fnReject };
}

// 编译并加载 hook 模块，返回 hash 出来的模块导出。window 注入到 vm 上下文内。
function loadHook(React, window) {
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
  vm.runInNewContext(output,
                    { module, exports: module.exports, require: req, Promise, Date, window,
                      AbortController },
                    { filename: "useDraftAutosave.ts" });
  return { mod: module.exports, SpApiError };
}

// 渲染（每轮重置 cursor）并冲刷 effect。
function render(runtime, Hook, fnSave, optOnConflict) {
  runtime.frame.cursor = 0;
  runtime.dirty = false;
  const saver = Hook(fnSave, optOnConflict);
  const queue = runtime.effects;
  runtime.effects = [];
  queue.forEach((fn) => fn());
  return saver;
}

const kEvent = (strText) => [{ event_id: "e1", kind: "interval", start_us: 0, end_us: 1, note: strText }];

// ============================================================================
// 场景 A：旧请求返回 409 → 不得影响新会话（不置失败标记、不回调 conflict）
// ============================================================================
{
  console.log("会话代际 A：旧 409 响应不得污染新会话（optOnConflict/失败标记/pending）");
  const { React, runtime } = createHooks();
  const { window, timers } = createWindow();
  const { mod, SpApiError } = loadHook(React, window);
  const deferred = makeDeferred();
  let nConflict = 0;
  let nSaveCalls = 0;
  const fnSave = () => { nSaveCalls += 1; return deferred.p; };
  let saver = render(runtime, mod.useDraftAutosave, fnSave, () => { nConflict += 1; });

  saver.markDirty(kEvent("old"), null);
  // 触发防抖：doSave 开始，停在 deferred 上。
  const fnTimer = [...timers.values()][0];
  timers.clear();
  fnTimer();
  await Promise.resolve();
  check(nSaveCalls === 1, "旧会话保存已发起");

  // 重领：reset 递增代际。旧请求此刻仍未返回。
  saver.reset(7, null);
  // 旧请求返回 409。
  deferred.reject(new SpApiError(409, "draft_conflict"));
  await Promise.resolve();
  await Promise.resolve();
  await Promise.resolve();

  check(nConflict === 0, "旧会话的 409 不得触发 optOnConflict（新会话无冲突）");
  check(saver.hasPending === false, "reset 后 hasPending 为假（旧残留不明新会话）");
  // state/revision 是渲染快照：重新渲染读取当前值。
  const viewA = render(runtime, mod.useDraftAutosave, fnSave, () => { nConflict += 1; });
  check(viewA.state === "idle", "reset 后状态为 idle，旧失败不得置 failed");
  check(viewA.revision === 7, "reset 后的 revision 保持 7（旧响应不得改写）");
}

// ============================================================================
// 场景 B：旧请求成功 → 不得把新会话 revision 覆盖成旧值
// ============================================================================
{
  console.log("会话代际 B：旧成功响应不得覆盖新会话 revision / savedAt");
  const { React, runtime } = createHooks();
  const { window, timers } = createWindow();
  const { mod } = loadHook(React, window);
  const deferred = makeDeferred();
  let nSaveCalls = 0;
  const fnSave = () => { nSaveCalls += 1; return deferred.p; };
  const saver = render(runtime, mod.useDraftAutosave, fnSave, () => {});

  saver.markDirty(kEvent("old"), null);
  const fnTimer = [...timers.values()][0];
  timers.clear();
  fnTimer();
  await Promise.resolve();
  check(nSaveCalls === 1, "旧会话保存已发起");

  saver.reset(9, "2026-01-01T00:00:00Z");
  deferred.resolve({ draft_revision: 1, saved_at: "OLD" });
  await Promise.resolve();
  await Promise.resolve();
  await Promise.resolve();

  const viewB = render(runtime, mod.useDraftAutosave, fnSave, () => {});
  check(viewB.revision === 9, "新会话 revision 保持 9（旧成功响应的 1 不得覆盖）");
  check(viewB.savedAt === "2026-01-01T00:00:00Z", "新会话 savedAt 不被旧响应改写");
  check(viewB.state === "idle", "新会话状态保持 idle（旧响应不得置 saved）");
}

// ============================================================================
// 场景 C：旧请求网络错误 → 不得置新会话失败标记
// ============================================================================
{
  console.log("会话代际 C：旧网络错误不得置新会话失败标记（hasPending 保持假）");
  const { React, runtime } = createHooks();
  const { window, timers } = createWindow();
  const { mod } = loadHook(React, window);
  const deferred = makeDeferred();
  let nSaveCalls = 0;
  const fnSave = () => { nSaveCalls += 1; return deferred.p; };
  const saver = render(runtime, mod.useDraftAutosave, fnSave, () => {});

  saver.markDirty(kEvent("old"), null);
  const fnTimer = [...timers.values()][0];
  timers.clear();
  fnTimer();
  await Promise.resolve();
  check(nSaveCalls === 1, "旧会话保存已发起");

  saver.reset(0, null);
  deferred.reject(new Error("network down"));
  await Promise.resolve();
  await Promise.resolve();
  await Promise.resolve();

  check(saver.hasPending === false, "旧网络错误不得让新会话 hasPending 为真");
  const viewC = render(runtime, mod.useDraftAutosave, fnSave, () => {});
  check(viewC.state === "idle", "旧网络错误不得把新会话置为 failed");
  check(viewC.error === null, "旧网络错误不得写入新会话 error");
}

// ============================================================================
// 场景 D：reset 后旧队列任务的 flush 必须失败，不返回新会话 revision
// ============================================================================
{
  console.log("会话代际 D：reset 期间在途 flush 必须抛错（不返回新会话 revision）");
  const { React, runtime } = createHooks();
  const { window, timers } = createWindow();
  const { mod } = loadHook(React, window);
  const deferred = makeDeferred();
  const fnSave = () => deferred.p;
  const saver = render(runtime, mod.useDraftAutosave, fnSave, () => {});

  saver.markDirty(kEvent("old"), null);
  const fnTimer = [...timers.values()][0];
  timers.clear();
  fnTimer();
  await Promise.resolve();

  // flush 绑定旧会话代际，随后 reset 使会话变化；旧 flush 必须失败。
  const pFlush = saver.flush();
  saver.reset(3, null);
  deferred.resolve({ draft_revision: 1, saved_at: "OLD" });
  let bFlushThrew = false;
  try {
    await pFlush;
  } catch {
    bFlushThrew = true;
  }
  check(bFlushThrew, "会话切换后旧 flush 必须抛错（不得把新会话 revision 当结果返回）");

  // 新会话的正常保存不受旧任务影响。
  const deferred2 = makeDeferred();
  let nNewCalls = 0;
  const saver2 = (() => {
    // 用新 fnSave 重建（模拟重领后的新保存回调），并驱动一次成功保存。
    return saver;
  })();
  void saver2;
  const fnSaveNew = () => { nNewCalls += 1; return deferred2.p; };
  const saver3 = render(runtime, mod.useDraftAutosave, fnSaveNew, () => {});
  saver3.reset(3, null);
  saver3.markDirty(kEvent("new"), null);
  const fnTimer2 = [...timers.values()][0];
  timers.clear();
  fnTimer2();
  await Promise.resolve();
  deferred2.resolve({ draft_revision: 4, saved_at: "NEW" });
  await Promise.resolve();
  await Promise.resolve();
  await Promise.resolve();
  const viewD = render(runtime, mod.useDraftAutosave, fnSaveNew, () => {});
  check(viewD.revision === 4 && viewD.savedAt === "NEW", "新会话保存正常生效（revision=4）");
  check(viewD.hasPending === false, "新会话保存成功后 hasPending 为假");
}

// ============================================================================
// 场景 E：组件卸载（导航离开/换 episode 重新挂载）后，在途保存的迟到响应不得生效
// ============================================================================
{
  console.log("会话代际 E：卸载后旧保存的迟到响应不得触碰已卸载实例");
  const { React, runtime } = createHooks();
  const { window, timers } = createWindow();
  const { mod } = loadHook(React, window);
  const deferred = makeDeferred();
  let nSaveCalls = 0;
  const fnSave = () => { nSaveCalls += 1; return deferred.p; };
  const saver = render(runtime, mod.useDraftAutosave, fnSave, () => {});

  saver.markDirty(kEvent("old"), null);
  const fnTimer = [...timers.values()][0];
  timers.clear();
  fnTimer();
  await Promise.resolve();
  check(nSaveCalls === 1, "卸载场景：旧会话保存已发起");

  // 模拟卸载：冲刷 effect 的 cleanup（含新增的"卸载失效代际"effect）。
  const cleanups = [];
  for (const slot of runtime.frame.slots) {
    if (slot && typeof slot.cleanup === "function") cleanups.push(slot.cleanup);
  }
  for (const fnCleanup of cleanups) fnCleanup();

  // 旧请求在卸载后才返回成功：不得写入任何状态（组件已卸载，写入会表现为泄漏/错状态）。
  deferred.resolve({ draft_revision: 99, saved_at: "LATE" });
  await Promise.resolve();
  await Promise.resolve();
  await Promise.resolve();
  const viewE = render(runtime, mod.useDraftAutosave, fnSave, () => {});
  check(viewE.revision !== 99, "卸载场景：迟到响应的 revision 不得写入（保持非 99）");
  check(viewE.savedAt !== "LATE", "卸载场景：迟到响应的 savedAt 不得写入");
}

// ============================================================================
// 场景 F：409 冲突必须把服务端错误码传给回调——
// draft_conflict 与 lease_conflict 都是 409，调用方据此区分提示，不能笼统报"修订号冲突"。
// ============================================================================
{
  console.log("冲突码 F：409 必须把 e.code 传给 optOnConflict（区分 lease_conflict / draft_conflict）");
  for (const [strCode, strWhat] of [
    ["draft_conflict", "draft_conflict 原样传给回调"],
    ["lease_conflict", "lease_conflict 原样传给回调（不得被当成 draft_conflict）"],
  ]) {
    const { React, runtime } = createHooks();
    const { window, timers } = createWindow();
    const { mod, SpApiError } = loadHook(React, window);
    const deferred = makeDeferred();
    const vCalled = [];
    const fnOnConflict = (strMessage, strGot) => { vCalled.push({ strMessage, strGot }); };
    render(runtime, mod.useDraftAutosave, () => deferred.p, fnOnConflict)
      .markDirty(kEvent(strCode), null);
    const fnTimer = [...timers.values()][0];
    timers.clear();
    fnTimer();
    await Promise.resolve();
    deferred.reject(new SpApiError(409, strCode));
    await Promise.resolve();
    await Promise.resolve();
    await Promise.resolve();
    check(vCalled.length === 1 && vCalled[0].strGot === strCode, strWhat);
    // hasPending 是渲染期快照，必须重新渲染读取当前值。
    const view = render(runtime, mod.useDraftAutosave, () => deferred.p, fnOnConflict);
    check(view.hasPending === true, `${strCode} 后仍有未保存内容（pending 保留）`);
  }
}

if (nFailed > 0) {
  console.error(`\n草稿自动保存会话代际测试：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\n草稿自动保存会话代际测试全部通过");
