// 页面内导航守卫纯逻辑测试（docs/lerobot-annotation-design.md §7）。
//
// 为什么需要：`beforeunload` 只在文档真正卸载时触发，Hash 导航（← 返回、episode 切换、
// 侧栏导航、浏览器前进/后退）不会触发它——自动保存对页面内导航失效，编辑后点"返回"
// 会静默丢掉未保存草稿。回归重点是 decideLeave 的决策分支，特别是"保存成功不得弹
// 「放弃」确认"（否则用户会误以为保存失败并丢弃成果）。
//
// src/annotation/navGuard.ts 不依赖 React 或浏览器 API，用 tsc 编译成 ESM 后直接用
// node 跑，与 test_client.mjs / test_annotation_model.mjs 同一做法（不引入打包器或
// 测试框架依赖）。
// 运行：node web/test_nav_guard.mjs

import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, statSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = new URL(".", import.meta.url).pathname;
const kSrc = new URL("./src/annotation/navGuard.ts", import.meta.url).pathname;
const dir = mkdtempSync(join(tmpdir(), "sp-nav-guard-"));
execFileSync(
  process.execPath,
  [fileURLToPath(new URL("./node_modules/typescript/bin/tsc", import.meta.url)), kSrc, "--outDir", dir, "--module", "esnext", "--target", "es2022",
   "--moduleResolution", "bundler", "--skipLibCheck"],
  { cwd: kRoot, stdio: "inherit" },
);

// navGuard.ts 无任何 import，产物通常平铺为 navGuard.js；仍递归定位产物，
// 避免将来加入导入（tsc 会保留目录层级）时测试静默找不到模块。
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
const strModulePath = findModule(dir, "navGuard.js");
assert.ok(strModulePath !== null, "未找到编译产物 navGuard.js");
const mod = await import(pathToFileURL(strModulePath).href);
const {
  setNavigationGuard, hasNavigationGuard, requestNavigation,
  kDiscardDraftMessage, decideLeave,
  runNavigationTransaction, navigationGeneration,
  setLeaveAction, runLeaveAction,
} = mod;

assert.equal(typeof setNavigationGuard, "function", "setNavigationGuard 必须是函数");
assert.equal(typeof hasNavigationGuard, "function", "hasNavigationGuard 必须是函数");
assert.equal(typeof requestNavigation, "function", "requestNavigation 必须是函数");
assert.equal(typeof decideLeave, "function", "decideLeave 必须是函数");
assert.equal(typeof runNavigationTransaction, "function", "runNavigationTransaction 必须是函数");
assert.equal(typeof navigationGeneration, "function", "navigationGeneration 必须是函数");
assert.equal(typeof setLeaveAction, "function", "setLeaveAction 必须是函数");
assert.equal(typeof runLeaveAction, "function", "runLeaveAction 必须是函数");
assert.equal(typeof kDiscardDraftMessage, "string", "kDiscardDraftMessage 必须是字符串");

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.log(`FAIL  ${strWhat}`);
  }
};

// 模块级守卫是全局状态，每个用例自己清理，避免用例间互相污染。
const resetGuard = () => setNavigationGuard(null);

// ------------------------------------------------- decideLeave（保存优先）

console.log("decideLeave：保存成功即放行，且绝不弹「放弃」确认");
{
  let nFlush = 0;
  let nConfirm = 0;
  const bLeave = await decideLeave(
    async () => { nFlush += 1; },
    () => { nConfirm += 1; return true; },
  );
  check(nFlush === 1, "flush 被调用恰 1 次");
  check(bLeave === true, "flush 成功 → 可以离开（true）");
  // 关键回归：保存成功却弹「确定放弃未保存修改」会让用户误以为保存失败。
  check(nConfirm === 0, "flush 成功 → fnConfirm 调用次数为 0（不得弹放弃确认）");
}

console.log("decideLeave：flush 抛错 → 必须让用户明确确认丢弃草稿");
{
  const vMessages = [];
  let nConfirm = 0;
  const bLeave = await decideLeave(
    async () => { throw new Error("network down"); },
    (strMessage) => { nConfirm += 1; vMessages.push(strMessage); return true; },
  );
  check(nConfirm === 1, "flush 失败 → fnConfirm 调用恰 1 次");
  check(vMessages[0] === kDiscardDraftMessage,
        "fnConfirm 收到 kDiscardDraftMessage（提示文案统一）");
  check(kDiscardDraftMessage.length > 0, "kDiscardDraftMessage 非空，可展示给用户");
  check(bLeave === true, "用户确认放弃 → 可以离开（true）");
}

console.log("decideLeave：flush 抛错 + 用户拒绝放弃 → 留在原地");
{
  let nConfirm = 0;
  const bLeave = await decideLeave(
    async () => { throw new Error("network down"); },
    () => { nConfirm += 1; return false; },
  );
  check(nConfirm === 1, "fnConfirm 调用恰 1 次");
  check(bLeave === false, "用户拒绝放弃 → 不得离开（false）");
}

console.log("decideLeave：flush 同步抛错也走确认分支（不能把异常泄给导航方）");
{
  let nConfirm = 0;
  const bLeave = await decideLeave(
    () => { throw new Error("sync boom"); },
    () => { nConfirm += 1; return true; },
  );
  check(nConfirm === 1, "同步抛错 → fnConfirm 调用恰 1 次");
  check(bLeave === true, "同步抛错 + 用户确认 → true");
}

console.log("decideLeave：必须先 await flush 完成，再决定是否离开");
{
  const vOrder = [];
  let resolveFlush;
  const pFlush = new Promise((resolve) => { resolveFlush = resolve; });
  const pLeave = decideLeave(
    async () => { vOrder.push("flush-start"); await pFlush; vOrder.push("flush-done"); },
    () => { vOrder.push("confirm"); return true; },
  );
  // 让出事件循环：此时 flush 尚未 resolve，decideLeave 不得提前返回。
  await new Promise((resolve) => setTimeout(resolve, 0));
  vOrder.push("before-resolve");
  resolveFlush();
  const bLeave = await pLeave;
  check(vOrder.join(",") === "flush-start,before-resolve,flush-done",
        `等待 flush 完成才返回（顺序 ${vOrder.join(" > ")}）`);
  check(bLeave === true, "flush 完成后 → true");
}

// ------------------------------------------------- 守卫注册表

console.log("守卫注册表：未注册守卫时导航放行（初始状态不拦截）");
resetGuard();
check(hasNavigationGuard() === false, "初始 hasNavigationGuard() === false");
check((await requestNavigation()) === true, "无守卫 → requestNavigation() === true");

console.log("守卫注册表：注册后由守卫决定，且只调用一次");
{
  let nCalls = 0;
  setNavigationGuard(async () => { nCalls += 1; return true; });
  check(hasNavigationGuard() === true, "注册后 hasNavigationGuard() === true");
  check((await requestNavigation()) === true, "守卫返回 true → requestNavigation() === true");
  check(nCalls === 1, "守卫被调用恰 1 次");
}
{
  let nCalls = 0;
  setNavigationGuard(async () => { nCalls += 1; return false; });
  check((await requestNavigation()) === false, "守卫返回 false → requestNavigation() === false");
  check(nCalls === 1, "守卫被调用恰 1 次（拒绝也不重试）");
}

console.log("守卫注册表：注销后恢复放行（编辑页卸载必须注销，否则永久锁死导航）");
{
  let nCalls = 0;
  setNavigationGuard(async () => { nCalls += 1; return false; });
  check(hasNavigationGuard() === true, "注销前 hasNavigationGuard() === true");
  setNavigationGuard(null);
  check(hasNavigationGuard() === false, "setNavigationGuard(null) 后 hasNavigationGuard() === false");
  check((await requestNavigation()) === true, "注销后 → requestNavigation() === true");
  check(nCalls === 0, "注销后不得再调用旧守卫");
}

console.log("守卫注册表：守卫抛错必须向调用方传播（await 语义，导航方才能兜底）");
{
  const errBoom = new Error("guard boom");
  let nCalls = 0;
  setNavigationGuard(async () => { nCalls += 1; throw errBoom; });
  let errCaught = null;
  try {
    await requestNavigation();
  } catch (e) {
    errCaught = e;
  }
  check(nCalls === 1, "抛错守卫被调用恰 1 次");
  check(errCaught === errBoom, "守卫的异常原样传播给调用方（未被吞掉或转成 false）");
  resetGuard();
}

resetGuard();
check(hasNavigationGuard() === false, "用例结束已清理：无残留守卫");

// ------------------------------------------------- 导航事务

console.log("导航事务：守卫通过后同步执行动作；守卫拒绝则不执行");
{
  resetGuard();
  let nActions = 0;
  setNavigationGuard(async () => true);
  const bRan = await runNavigationTransaction(() => { nActions += 1; });
  check(bRan === true && nActions === 1, "守卫放行 → 动作执行恰 1 次");

  setNavigationGuard(async () => false);
  const bRejected = await runNavigationTransaction(() => { nActions += 1; });
  check(bRejected === false && nActions === 1, "守卫拒绝 → 动作不执行");
  resetGuard();
}

console.log("导航事务：无守卫时同步放行（不等待）");
{
  resetGuard();
  let bSawNoGuard = false;
  const bRan = await runNavigationTransaction(() => { bSawNoGuard = hasNavigationGuard() === false; });
  check(bRan === true && bSawNoGuard, "无守卫 → 动作立即执行");
}

console.log("导航事务：等待期间守卫被替换（页面代际变化）→ 对当前页面重新检查");
{
  resetGuard();
  const vOrder = [];
  // 第一个守卫在等待期间被替换：它放行后，事务必须发现代际变化并对新守卫重新检查。
  setNavigationGuard(async () => {
    vOrder.push("old-guard");
    // 模拟"等待保存期间页面切换"：注销并注册新守卫（代际 +2）。
    setNavigationGuard(null);
    setNavigationGuard(async () => {
      vOrder.push("new-guard");
      return false;  // 新页面守卫拒绝
    });
    return true;  // 旧守卫放行
  });
  const bRan = await runNavigationTransaction(() => { vOrder.push("action"); });
  check(bRan === false, "新页面守卫拒绝 → 动作不得执行");
  check(vOrder.join(",") === "old-guard,new-guard",
        `必须先旧守卫、再对新守卫重检，实际=${vOrder.join(",")}`);
  resetGuard();
}

console.log("导航事务：并发请求串行化，且排队者读取轮到它时的守卫");
{
  resetGuard();
  const vOrder = [];
  let bReleaseFirst = false;
  // 第一个守卫阻塞在保存上；第二个事务排队等待，轮到它时才读取当时的守卫。
  setNavigationGuard(async () => {
    vOrder.push("guard1-enter");
    while (!bReleaseFirst) await Promise.resolve();
    vOrder.push("guard1-exit");
    return true;
  });
  const pFirst = runNavigationTransaction(() => { vOrder.push("action1"); });
  // 让队列真正调度第一个事务（否则它尚未进入，替换守卫会被它读到）。
  for (let i = 0; i < 5 && !vOrder.includes("guard1-enter"); i += 1) {
    await Promise.resolve();
  }
  check(vOrder.includes("guard1-enter"), "第一个事务已进入并阻塞在守卫上");
  // 第一个事务在途时替换守卫；第二个事务排队，轮到它时必须用新守卫。
  setNavigationGuard(async () => {
    vOrder.push("guard2");
    return true;
  });
  const pSecond = runNavigationTransaction(() => { vOrder.push("action2"); });
  // 允许第一个守卫继续；两个事务应严格串行。
  bReleaseFirst = true;
  const [bFirst, bSecond] = await Promise.all([pFirst, pSecond]);
  check(bFirst === true && bSecond === true, "两个事务都执行");
  // 第一个事务的守卫放行后，因期间守卫被替换（代际变化）而对**当前**守卫重检，
  // 通过后才执行 action1；随后排队中的第二个事务才轮到，用当前守卫并执行 action2。
  check(vOrder.join("|") === "guard1-enter|guard1-exit|guard2|action1|guard2|action2",
        `串行顺序应为 guard1-enter/exit,guard2,action1,guard2,action2（动作绝不交错），`
        + `实际=${vOrder.join(",")}`);
  resetGuard();
}

console.log("导航事务：代际只在守卫注册/替换/注销时递增");
{
  resetGuard();
  const nBefore = navigationGeneration();
  setNavigationGuard(async () => true);
  check(navigationGeneration() === nBefore + 1, "注册守卫 → 代际 +1");
  setNavigationGuard(null);
  check(navigationGeneration() === nBefore + 2, "注销守卫 → 代际 +1");
}

resetGuard();
check(hasNavigationGuard() === false, "用例结束已清理：无残留守卫");

// ------------------------------------------------- 离开前置动作
// 释放租约必须在守卫通过后、会话失效之前主动 await。旧实现把它放在 React 卸载 cleanup
// 里，而 logout() 已先让会话失效，DELETE 返回 401 被吞。

console.log("离开动作：在守卫通过后、切换动作之前 await 执行（会话仍有效时可发释放请求）");
{
  resetGuard();
  setLeaveAction(null);
  const vOrder = [];
  setLeaveAction(async () => { vOrder.push("release-start"); await Promise.resolve(); vOrder.push("release-done"); });
  setNavigationGuard(async () => { vOrder.push("guard"); return true; });
  const bRan = await runNavigationTransaction(() => { vOrder.push("action"); });
  check(bRan === true, "守卫放行 + 动作执行");
  check(vOrder.join(",") === "guard,release-start,release-done,action",
        `顺序应为 守卫→释放(await)→切换动作，实际=${vOrder.join(",")}`);
  resetGuard();
  setLeaveAction(null);
}

console.log("离开动作：守卫拒绝时不执行（被留下就不释放租约）");
{
  resetGuard();
  let nLeave = 0;
  setLeaveAction(async () => { nLeave += 1; });
  setNavigationGuard(async () => false);
  const bRan = await runNavigationTransaction(() => {});
  check(bRan === false && nLeave === 0, "守卫拒绝 → 不得执行离开动作");
  resetGuard();
  setLeaveAction(null);
}

console.log("离开动作：无守卫时仍执行（浏览器前进/后退等直接离开也要释放）");
{
  resetGuard();
  let nLeave = 0;
  setLeaveAction(async () => { nLeave += 1; });
  const bRan = await runNavigationTransaction(() => {});
  check(bRan === true && nLeave === 1, "无守卫 → 离开动作仍执行恰 1 次");
  setLeaveAction(null);
}

console.log("离开动作：注册后可由 cleanup 清除（页面卸载后不再释放下一会话的租约）");
{
  resetGuard();
  let nLeave = 0;
  setLeaveAction(async () => { nLeave += 1; });
  setLeaveAction(null);
  await runNavigationTransaction(() => {});
  check(nLeave === 0, "清除后不再执行");
}

console.log(nFailed === 0 ? "\n全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
