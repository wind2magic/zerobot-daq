// 页面会话隔离契约。
//
// 覆盖两部分纯逻辑：
//   A. navGuard 导航事务：动作可为 Promise 且事务 await 其完成；事务进行中
//      isNavigationTransition() 为真（供 UI 冻结），结束/拒绝/抛错后解冻；队列仍串行、
//      下一项重读当前守卫与代际。
//   B. AuthProvider 认证代际：旧登录/旧端点/旧登录态的迟到响应被丢弃，不污染新会话；
//      同一会话内最新请求胜出；onUnauthorized 绑定回调创建时的代际，迟到 401 不清空
//      新会话。
//   C. 回调在创建时绑定 (客户端身份, 会话代际)，旧回调在**新会话建立后
//      主动调用**也不得生效（CSRF 刷新/401 清理）；认证读取不覆盖认证写入（切项目/登出
//      在途时旧 GET 不落地）；同用户仅 CSRF 轮换不重置会话。
//
// 用 typescript.transpileModule 把真实源码转 CommonJS，在 node vm 下跑（无浏览器、
// 无打包器）。AuthProvider 用最小 React hooks 运行时（参考 test_draft_autosave.mjs）。
// 运行：node web/test_session_isolation.mjs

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

const settle = async () => {
  for (let i = 0; i < 8; i += 1) await Promise.resolve();
  await new Promise((resolve) => setTimeout(resolve, 0));
};

const makeDeferred = () => {
  let fnResolve = null;
  let fnReject = null;
  const p = new Promise((resolve, reject) => { fnResolve = resolve; fnReject = reject; });
  return { p, resolve: fnResolve, reject: fnReject };
};

// navGuard.ts 无 import，直接 CommonJS 转译后在 vm 里加载。
function loadNavGuard() {
  const output = compile("annotation/navGuard.ts");
  const module = { exports: {} };
  vm.runInNewContext(output, { module, exports: module.exports, require: () => { throw new Error("unexpected import"); },
      AbortController, window: { setTimeout, clearTimeout, setInterval, clearInterval, addEventListener() {}, removeEventListener() {} } },
                    { filename: "navGuard.ts" });
  return module.exports;
}

const nav = loadNavGuard();
const {
  setNavigationGuard,
  runNavigationTransaction,
  navigationGeneration,
  isNavigationTransition,
  subscribeNavigationTransition,
} = nav;

const resetGuard = () => setNavigationGuard(null);

// ----------------------------------------------------------- A. 导航事务

console.log("导航事务：await 异步动作，且事务进行中为过渡（冻结）状态");
{
  resetGuard();
  const vOrder = [];
  setNavigationGuard(async () => true);
  const pRun = runNavigationTransaction(async () => {
    vOrder.push("action-start");
    await new Promise((resolve) => setTimeout(resolve, 5));
    vOrder.push("action-end");
  });
  // 事务已接受（动作尚未完成）：处于冻结态，动作的异步部分未结束。
  check(isNavigationTransition() === true, "调用后立即 isNavigationTransition() === true");
  check(!vOrder.includes("action-end"), "异步动作尚未完成，事务未返回");
  const bRan = await pRun;
  check(bRan === true, "守卫放行 → 事务返回 true");
  check(vOrder.join(",") === "action-start,action-end",
        "事务 await 异步动作完成（不只是同步发起）");
  check(isNavigationTransition() === false, "动作完成后解冻");
}

console.log("导航事务：解冻状态经 subscribeNavigationTransition 通知（true → false）");
{
  resetGuard();
  const vStates = [];
  const fnUnsub = subscribeNavigationTransition(() => {
    vStates.push(isNavigationTransition());
  });
  setNavigationGuard(async () => true);
  await runNavigationTransaction(() => {});
  fnUnsub();
  check(vStates.join(",") === "true,false", `通知顺序应为 true,false，实际=${vStates.join(",")}`);
  // 退订后不再收到通知。
  setNavigationGuard(async () => true);
  await runNavigationTransaction(() => {});
  check(vStates.length === 2, "退订后不再收到过渡状态通知");
}

console.log("导航事务：守卫拒绝 → 动作不执行并立即解冻");
{
  resetGuard();
  let nActions = 0;
  setNavigationGuard(async () => false);
  const bRan = await runNavigationTransaction(() => { nActions += 1; });
  check(bRan === false && nActions === 0, "守卫拒绝 → 动作不执行");
  check(isNavigationTransition() === false, "守卫拒绝后解冻");
}

console.log("导航事务：动作抛错向调用方传播，但事务仍解冻（不永久冻结界面）");
{
  resetGuard();
  setNavigationGuard(async () => true);
  let bThrew = false;
  try {
    await runNavigationTransaction(async () => { throw new Error("action boom"); });
  } catch {
    bThrew = true;
  }
  check(bThrew, "动作异常原样传播给调用方");
  check(isNavigationTransition() === false, "动作抛错后仍解冻");
}

console.log("导航事务：并发事务串行，排队者重读轮到它时的当前守卫");
{
  resetGuard();
  const vOrder = [];
  // 第一个事务阻塞在守卫；第二个事务入队后替换守卫，轮到第二个时必须用新守卫。
  let bRelease = false;
  setNavigationGuard(async () => {
    vOrder.push("guard1-enter");
    while (!bRelease) await Promise.resolve();
    vOrder.push("guard1-exit");
    return true;
  });
  const pFirst = runNavigationTransaction(async () => {
    vOrder.push("action1-start");
    await new Promise((resolve) => setTimeout(resolve, 1));
    vOrder.push("action1-end");
  });
  for (let i = 0; i < 5 && !vOrder.includes("guard1-enter"); i += 1) await Promise.resolve();
  check(vOrder.includes("guard1-enter"), "第一个事务已进入并阻塞");
  check(isNavigationTransition() === true, "两个事务在途 → 保持冻结");
  setNavigationGuard(async () => { vOrder.push("guard2"); return true; });
  const pSecond = runNavigationTransaction(() => { vOrder.push("action2"); });
  bRelease = true;
  const [bFirst, bSecond] = await Promise.all([pFirst, pSecond]);
  check(bFirst === true && bSecond === true, "两个事务都执行");
  check(vOrder.join("|") === "guard1-enter|guard1-exit|guard2|action1-start|action1-end|guard2|action2",
        `串行且排队者重读守卫，实际=${vOrder.join(",")}`);
  check(isNavigationTransition() === false, "全部事务结束后解冻");
}

console.log("导航事务：代际只在守卫注册/替换/注销时递增（回归）");
{
  resetGuard();
  const nBefore = navigationGeneration();
  setNavigationGuard(async () => true);
  check(navigationGeneration() === nBefore + 1, "注册守卫 → 代际 +1");
  setNavigationGuard(null);
  check(navigationGeneration() === nBefore + 2, "注销守卫 → 代际 +1");
}

// --------------------------------------------------- B. AuthProvider 代际

// 最小 React hooks 运行时（无浏览器），与 test_draft_autosave.mjs 同一做法。
function createHooks() {
  const runtime = { frame: { slots: [], cursor: 0 }, effects: [], dirty: false };
  const same = (a, b) =>
    a && b && a.length === b.length && a.every((v, i) => Object.is(v, b[i]));
  const React = {
    createContext(defaultValue) {
      const Ctx = function Context() {};
      Ctx.Provider = function Provider() {};
      Ctx._default = defaultValue;
      return Ctx;
    },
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

const jsxRuntime = {
  jsx: (type, props) => ({ type, props }),
  jsxs: (type, props) => ({ type, props }),
  Fragment: Symbol("Fragment"),
};

// 假 AuthClient：每个实例记录 endpoint，行为由共享 plan 决定（便于控制并发响应）。
function makeClientStub() {
  const clients = [];
  const plan = {
    loadSession: async () => null,
    login: async () => { throw new Error("login 未设置"); },
    logout: async () => {},
    selectProject: async () => { throw new Error("selectProject 未设置"); },
  };
  class AuthClient {
    constructor(endpoint) {
      this.endpoint = endpoint;
      clients.push(this);
    }
    loadSession() { return plan.loadSession(this); }
    login(username, password) { return plan.login(this, username, password); }
    logout(csrf) { return plan.logout(this, csrf); }
    selectProject(projectId, csrf) { return plan.selectProject(this, projectId, csrf); }
  }
  return { AuthClient, clients, plan };
}

function loadAuthProvider(React, AuthClient) {
  const output = compile("auth/AuthProvider.tsx");
  const module = { exports: {} };
  const req = (name) => {
    if (name === "react") return { ...React, default: React };
    if (name === "react/jsx-runtime" || name === "react/jsx-dev-runtime") return jsxRuntime;
    if (name === "./client" || name.endsWith("/client")) return { AuthClient };
    throw new Error(`未预期的 import：${name}`);
  };
  vm.runInNewContext(output,
                    { module, exports: module.exports, require: req, AbortController },
                    { filename: "AuthProvider.tsx" });
  return module.exports;
}

// 渲染一次（重置 cursor）并同步冲刷 effect，返回 context value。
function renderAuth(runtime, AuthProvider, endpoint) {
  runtime.frame.cursor = 0;
  runtime.dirty = false;
  const el = AuthProvider({ endpoint, children: null });
  const queue = runtime.effects;
  runtime.effects = [];
  queue.forEach((fn) => fn());
  return el.props.value;
}

const mkSession = (id, projectId) => ({
  user: { id, username: id, display_name: id },
  projects: [{ project_id: projectId, name: projectId, can_write: true }],
  current_project_id: projectId,
  csrf_token: `csrf-${id}`,
  expires_at: "2099-01-01T00:00:00Z",
});

console.log("认证代际：同一会话内先发起的旧登录响应不得覆盖更晚的登录");
{
  const { React, runtime } = createHooks();
  const { AuthClient, plan } = makeClientStub();
  const { AuthProvider } = loadAuthProvider(React, AuthClient);
  let ctx = renderAuth(runtime, AuthProvider, "https://a");
  ctx = renderAuth(runtime, AuthProvider, "https://a");  // 冲刷恢复会话的异步写入
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session === null, "初始未登录");

  const dA = makeDeferred();
  const dB = makeDeferred();
  plan.login = (client, username) => (username === "A" ? dA.p : dB.p);
  void ctx.login("A", "pw");
  void ctx.login("B", "pw");
  // 先返回 A（较旧），此时 op 已被 B 推进 → 必须丢弃。
  dA.resolve(mkSession("uA", "pA"));
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session === null, "旧登录 A 的迟到响应被丢弃（session 仍为空）");
  // 再返回 B（最新）。
  dB.resolve(mkSession("uB", "pB"));
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session !== null && ctx.session.user.id === "uB",
        "最新登录 B 生效（不被旧 A 覆盖）");
}

console.log("认证代际：端点变化后旧端点在途登录响应被丢弃");
{
  const { React, runtime } = createHooks();
  const { AuthClient, plan } = makeClientStub();
  const { AuthProvider } = loadAuthProvider(React, AuthClient);
  let ctx = renderAuth(runtime, AuthProvider, "https://a");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session === null, "旧端点初始未登录");

  const dLogin = makeDeferred();
  plan.login = () => dLogin.p;
  void ctx.login("A", "pw");
  // 端点切换：新 client + effect 递增代际。
  ctx = renderAuth(runtime, AuthProvider, "https://b");
  await settle();
  dLogin.resolve(mkSession("uA", "pA"));
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://b");
  check(ctx.session === null, "旧端点登录的迟到响应被丢弃（不得污染新端点会话）");
}

console.log("认证代际：刷新响应不得覆盖更晚的 selectProject 结果");
{
  const { React, runtime } = createHooks();
  const { AuthClient, plan } = makeClientStub();
  const { AuthProvider } = loadAuthProvider(React, AuthClient);
  plan.login = async () => mkSession("uA", "pOld");
  let ctx = renderAuth(runtime, AuthProvider, "https://a");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  await ctx.login("A", "pw");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session.current_project_id === "pOld", "登录后当前项目为 pOld");

  const dRefresh = makeDeferred();
  const dSelect = makeDeferred();
  plan.loadSession = () => dRefresh.p;
  plan.selectProject = () => dSelect.p;
  void ctx.refreshSession();
  void ctx.selectProject("pNew");
  // selectProject 后返回（更新），refresh 先返回（旧）——旧 refresh 必须被丢弃。
  dSelect.resolve({ current_project_id: "pNew", projects: [], csrf_token: "csrf-new" });
  await settle();
  dRefresh.resolve(mkSession("uA", "pOldFromRefresh"));
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session.current_project_id === "pNew",
        "新 selectProject 结果不被更早的 refresh 响应覆盖");
}

console.log("认证代际：onUnauthorized 绑定回调创建时代际，迟到 401 不清新会话");
{
  const { React, runtime } = createHooks();
  const { AuthClient, plan } = makeClientStub();
  const { AuthProvider } = loadAuthProvider(React, AuthClient);
  plan.login = async () => mkSession("uA", "pA");
  // 首次渲染拿到"旧代际"的 onUnauthorized（此时尚未登录）。
  let ctxOld = renderAuth(runtime, AuthProvider, "https://a");
  await settle();
  ctxOld = renderAuth(runtime, AuthProvider, "https://a");
  await ctxOld.login("A", "pw");
  await settle();
  // 登录成功递增代际；渲染拿到新代际的 ctx。
  const ctxNew = renderAuth(runtime, AuthProvider, "https://a");
  check(ctxNew.session !== null, "登录成功，会话存在");
  // 旧回调（旧代际）触发 401：不得清空新会话。
  ctxOld.onUnauthorized();
  const ctxAfterOld = renderAuth(runtime, AuthProvider, "https://a");
  check(ctxAfterOld.session !== null, "旧代际 onUnauthorized 被忽略（会话保持）");
  // 新回调触发 401：正常清理。
  ctxNew.onUnauthorized();
  const ctxAfterNew = renderAuth(runtime, AuthProvider, "https://a");
  check(ctxAfterNew.session === null, "当前代际 onUnauthorized 正常清空会话");
}

// ---------------------------------------- C. 客户端身份绑定 / 读不覆盖写

console.log("B 已恢复登录后，A 的旧回调触发 CSRF 刷新 → 不启动有效刷新、不覆盖 B");
{
  const { React, runtime } = createHooks();
  const { AuthClient, plan } = makeClientStub();
  const { AuthProvider } = loadAuthProvider(React, AuthClient);
  plan.login = async (_client, username) => mkSession(username, `p${username}`);
  let ctx = renderAuth(runtime, AuthProvider, "https://a");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  await ctx.login("A", "pw");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  const ctxA = ctx; // 保存 A 会话期间的旧回调
  // 建立 B 会话（不同用户 → 递增代际）。
  await ctx.login("B", "pw");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session !== null && ctx.session.user.id === "B", "B 已恢复登录");

  let nLoad = 0;
  plan.loadSession = async () => { nLoad += 1; return mkSession("A", "pA"); };
  void ctxA.refreshSession(); // 旧回调：新会话建立后主动调用
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(nLoad === 0, "A 旧回调不启动有效的新刷新");
  check(ctx.session !== null && ctx.session.user.id === "B", "B 会话不被旧刷新覆盖");
}

console.log("B 已恢复登录后，A 返回 401（含旧客户端标识）→ B 会话不变");
{
  const { React, runtime } = createHooks();
  const { AuthClient, plan } = makeClientStub();
  const { AuthProvider } = loadAuthProvider(React, AuthClient);
  plan.login = async (_client, username) => mkSession(username, `p${username}`);
  let ctx = renderAuth(runtime, AuthProvider, "https://a");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  await ctx.login("A", "pw");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  const ctxA = ctx; // 旧回调（A 会话）
  await ctx.login("B", "pw");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");

  ctxA.onUnauthorized(); // 旧代际回调，迟到 401
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session !== null && ctx.session.user.id === "B", "旧代际 401 被忽略，B 会话不变");

  // 即便代际当前，携带**错误的客户端标识**也必须作废。
  ctx.onUnauthorized("https://some-old-endpoint");
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session !== null && ctx.session.user.id === "B", "客户端标识不符的 401 被忽略");
}

console.log("刷新在途收到有效 401 → 会话清空；刷新随后返回不得恢复旧会话");
{
  const { React, runtime } = createHooks();
  const { AuthClient, plan } = makeClientStub();
  const { AuthProvider } = loadAuthProvider(React, AuthClient);
  plan.login = async () => mkSession("uA", "pA");
  let ctx = renderAuth(runtime, AuthProvider, "https://a");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  await ctx.login("A", "pw");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session !== null, "已登录 A");

  const dRefresh = makeDeferred();
  plan.loadSession = () => dRefresh.p;
  void ctx.refreshSession();
  await settle();
  // 刷新仍在途：有效 401（当前代际/客户端）→ 清空会话并递增代际。
  ctx.onUnauthorized();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session === null, "在途刷新期间的有效 401 清空会话");
  // 刷新迟到返回旧登录态：不得恢复。
  dRefresh.resolve(mkSession("uA", "pA"));
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session === null, "在途刷新迟到返回不恢复旧会话");
}

console.log("刷新把用户 A 更新为 B，随后 A 的旧回调返回 → B 不受影响");
{
  const { React, runtime } = createHooks();
  const { AuthClient, plan } = makeClientStub();
  const { AuthProvider } = loadAuthProvider(React, AuthClient);
  plan.login = async () => mkSession("uA", "pA");
  let ctx = renderAuth(runtime, AuthProvider, "https://a");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  await ctx.login("A", "pw");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  const ctxA = ctx; // A 会话的旧回调

  plan.loadSession = async () => mkSession("uB", "pB"); // 刷新观察到换用户
  await ctx.refreshSession();
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session !== null && ctx.session.user.id === "uB", "刷新换用户 → 应用到 B");

  // A 的旧回调迟到：401 与刷新都不得影响 B。
  ctxA.onUnauthorized();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session !== null && ctx.session.user.id === "uB", "A 旧 401 不影响 B");
  let nLoad = 0;
  plan.loadSession = async () => { nLoad += 1; return mkSession("uA", "pA"); };
  void ctxA.refreshSession();
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(nLoad === 0 && ctx.session.user.id === "uB", "A 旧刷新不启动且不影响 B");
}

console.log("切项目 POST 在途，GET 返回旧项目，随后 POST 成功 → 最终目标项目");
{
  const { React, runtime } = createHooks();
  const { AuthClient, plan } = makeClientStub();
  const { AuthProvider } = loadAuthProvider(React, AuthClient);
  plan.login = async () => mkSession("uA", "pOld");
  let ctx = renderAuth(runtime, AuthProvider, "https://a");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  await ctx.login("A", "pw");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session.current_project_id === "pOld", "登录后当前项目 pOld");

  const dRefresh = makeDeferred();
  const dSelect = makeDeferred();
  plan.loadSession = () => dRefresh.p;
  plan.selectProject = () => dSelect.p;
  void ctx.selectProject("pNew"); // 变更在途
  void ctx.refreshSession();      // 交错读取
  await settle();
  // GET 先返回旧项目：不得落地（变更在途）。
  dRefresh.resolve(mkSession("uA", "pOldFromRefresh"));
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session.current_project_id === "pOld", "GET 旧项目不落地（变更仍在对）");
  // POST 成功 → 目标项目。
  dSelect.resolve({ current_project_id: "pNew", projects: [], csrf_token: "csrf-new" });
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session.current_project_id === "pNew", "切项目 POST 成功 → 最终 pNew");
  check(ctx.session.csrf_token === "csrf-new", "切项目成功后应用服务端新 CSRF");
}

console.log("登出 POST 在途，GET 返回已登录，随后登出成功 → 最终退出");
{
  const { React, runtime } = createHooks();
  const { AuthClient, plan } = makeClientStub();
  const { AuthProvider } = loadAuthProvider(React, AuthClient);
  plan.login = async () => mkSession("uA", "pA");
  let ctx = renderAuth(runtime, AuthProvider, "https://a");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  await ctx.login("A", "pw");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session !== null, "已登录");

  const dLogout = makeDeferred();
  const dRefresh = makeDeferred();
  plan.logout = () => dLogout.p;
  plan.loadSession = () => dRefresh.p;
  void ctx.logout();          // 登出在途
  void ctx.refreshSession();  // 交错读取
  await settle();
  // GET 先返回"仍登录"：不得落地。
  dRefresh.resolve(mkSession("uA", "pA"));
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session !== null, "登出在途时 GET 已登录不落地");
  // 登出成功 → 最终退出。
  dLogout.resolve();
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session === null, "登出成功 → 最终退出（不被交错 GET 恢复）");
}

console.log("同用户仅 CSRF 变化 → 不重置会话（user/项目不变），token 更新");
{
  const { React, runtime } = createHooks();
  const { AuthClient, plan } = makeClientStub();
  const { AuthProvider } = loadAuthProvider(React, AuthClient);
  plan.login = async () => mkSession("uA", "pA");
  let ctx = renderAuth(runtime, AuthProvider, "https://a");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  await ctx.login("A", "pw");
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  const strUserBefore = ctx.session.user.id;
  const strProjBefore = ctx.session.current_project_id;
  check(ctx.csrfToken === "csrf-uA", "初始 CSRF");

  const sameUser = mkSession("uA", "pA");
  sameUser.csrf_token = "csrf-rotated";
  plan.loadSession = async () => sameUser;
  await ctx.refreshSession();
  await settle();
  ctx = renderAuth(runtime, AuthProvider, "https://a");
  check(ctx.session.user.id === strUserBefore && ctx.session.current_project_id === strProjBefore,
        "同用户 CSRF 轮换不改变 user/项目（编辑会话不重置）");
  check(ctx.csrfToken === "csrf-rotated", "后续请求使用更新后的 token");
}

console.log("真实 AuthClient：并发恢复只轮换一次 CSRF，成功或失败后均可重新读取");
{
  let nReads = 0;
  const pending = makeDeferred();
  const module = { exports: {} };
  class ApiError extends Error {
    constructor(options) { super(options.message); Object.assign(this, options); }
  }
  let fnFetch = async () => { nReads += 1; return pending.p; };
  vm.runInNewContext(compile("auth/client.ts"), {
    module, exports: module.exports,
    require: () => ({ SpApiError: ApiError }),
    fetch: (...args) => fnFetch(...args),
  }, { filename: "auth/client.ts" });
  const client = new module.exports.AuthClient("https://a");
  const first = client.loadSession();
  const second = client.loadSession();
  check(nReads === 1 && first === second, "并发恢复共享同一在途请求，不会双轮换 CSRF");
  pending.resolve({ ok: true, status: 200, json: async () => ({ csrf_token: "one-rotation" }) });
  check((await first).csrf_token === "one-rotation" && (await second).csrf_token === "one-rotation",
        "两个调用方拿到相同服务端令牌");
  fnFetch = async () => { nReads += 1; throw new Error("network down"); };
  await assert.rejects(client.loadSession(), /network down/);
  fnFetch = async () => { nReads += 1; return { ok: true, status: 200, json: async () => ({ csrf_token: "fresh" }) }; };
  check((await client.loadSession()).csrf_token === "fresh" && nReads === 3,
        "不缓存旧结果，失败后允许新请求恢复");
}

if (nFailed > 0) {
  console.error(`\n页面会话隔离测试：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\n页面会话隔离测试全部通过");