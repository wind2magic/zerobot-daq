/**
 * 页面内导航守卫：把保存检查与离开动作放进同一事务。
 *
 * `beforeunload` 只在文档真正卸载时触发，Hash 导航（返回、切换集、侧栏导航、浏览器
 * 前进后退）都不触发它，自动保存因此对页面内导航不生效，编辑后返回会静默丢掉草稿。
 *
 * 导航事务 `runNavigationTransaction` 负责（docs/lerobot-annotation-design.md §7）：
 * - 串行化：同一时刻只执行一个离开事务；后到者排队，轮到它时才读取当前守卫，
 *   不提前捕获旧守卫。
 * - 冻结：事务被接受即进入导航过渡，UI 据此禁用导航入口（项目切换、退出登录、
 *   端点切换），避免守卫等待保存期间继续编辑或重复点击。
 * - 核验：等待保存与确认之后核对页面代际；页面已变化（守卫被重新注册）则作废旧
 *   判断，对当前页面重新检查。
 * - 完成：核验通过后执行切换动作并 await 其完成，解冻以动作完成为准。动作的同步
 *   部分仍在核验后立即执行，两者之间不插入额外 await。
 *
 * 本模块不依赖 React 与浏览器 API；`decideLeave` 与事务排队逻辑由
 * web/test_nav_guard.mjs、web/test_session_isolation.mjs 在 node 下回归。
 */

/** 导航守卫：解析为 true 时允许离开。 */
export type NavigationGuard = () => Promise<boolean>;
// 离开动作：同步执行，或返回 Promise 由事务 await 完成后才解冻。
export type NavigationAction = () => void | Promise<void>;

// 同时只可能有一个编辑页在前台，因此只保留一个守卫。
let s_optGuard: NavigationGuard | null = null;
// 离开前置动作：由前台编辑页注册，在守卫通过之后、页面卸载之前执行（如释放租约）。
// 与守卫分开的原因：守卫只回答能否离开，而释放这类副作用依赖会话仍然有效。放进
// React 卸载 cleanup 时登出或切项目已让会话失效，DELETE 会 401 被吞。返回 Promise
// 时事务等它完成再解冻。
let s_optLeave: (() => Promise<void>) | null = null;
// 页面代际：守卫每次注册、替换、注销时递增。等待保存期间若代际变化，说明前台页面
// 已切换，旧守卫的放行判断不再适用于新页面。
let s_nGeneration = 0;
// 离开事务串行队列：同一时刻只执行一个事务，排队者读取的是轮到它时的守卫。
let s_upQueue: Promise<unknown> = Promise.resolve();
// 进行中的导航事务计数（含已入队但尚未轮到的事务）。>0 即处于导航过渡，UI 应冻结
// 导航入口。用计数而非布尔，连续事务之间才不会有瞬时解冻窗口。
let s_nTransactions = 0;
// 显式编辑锁计数：提交在途等场景由调用方临时冻结「新增编辑」。与导航事务分开计数，
// 但共用同一份冻结判据与订阅通知，UI 只订阅一处即可覆盖两种冻结来源。
let s_nEditLocks = 0;
// 过渡状态订阅者。本模块不引入 React，只在冻结 0↔非0 变化时通知。
const s_setFrozenSubscribers = new Set<() => void>();

/** UI 判断是否处于导航过渡；订阅回调也用它读取当前快照。 */
export function isNavigationTransition(): boolean {
  return s_nTransactions > 0;
}

/**
 * 编辑是否冻结：导航过渡或显式编辑锁期间为真。
 *
 * - 修改回调必须用它同步判断，不能只看 React state，否则拦不住同一 tick 内的调用。
 */
export function isEditingFrozen(): boolean {
  return s_nTransactions > 0 || s_nEditLocks > 0;
}

/**
 * 临时冻结编辑（提交在途等），与导航事务共用同一冻结通知。
 *
 * - 返回幂等的解冻函数；调用方须在提交结束时调用，失败与取消同样解冻。
 *
 * @returns 解冻函数，重复调用无效。
 */
export function lockEditingFrozen(): () => void {
  const bWasFrozen = isEditingFrozen();
  s_nEditLocks += 1;
  if (bWasFrozen !== isEditingFrozen()) notifyFrozenSubscribers();
  let bReleased = false;
  return () => {
    if (bReleased) return;
    bReleased = true;
    const bWas = isEditingFrozen();
    s_nEditLocks -= 1;
    if (bWas !== isEditingFrozen()) notifyFrozenSubscribers();
  };
}

/**
 * 订阅冻结状态变化。
 *
 * - 回调不接收参数，订阅方用 `isNavigationTransition()` 或 `isEditingFrozen()`
 *   读取当前快照。
 *
 * @param fnSubscriber 冻结状态变化时的回调。
 * @returns 退订函数。
 */
export function subscribeNavigationTransition(fnSubscriber: () => void): () => void {
  s_setFrozenSubscribers.add(fnSubscriber);
  return () => {
    s_setFrozenSubscribers.delete(fnSubscriber);
  };
}

function notifyFrozenSubscribers(): void {
  // 复制一份再遍历：订阅者在通知中退订不应影响本次通知。
  for (const fnSubscriber of [...s_setFrozenSubscribers]) fnSubscriber();
}

function setTransactionCount(nCount: number): void {
  const bWasFrozen = isEditingFrozen();
  s_nTransactions = nCount;
  if (bWasFrozen !== isEditingFrozen()) notifyFrozenSubscribers();
}

/** 注册或清除当前页面的守卫；每次调用都推进页面代际。 */
export function setNavigationGuard(optGuard: NavigationGuard | null): void {
  s_optGuard = optGuard;
  s_nGeneration += 1;
}

/** 注册或清除离开前置动作；同单槽，只有前台编辑页一个。 */
export function setLeaveAction(optLeave: (() => Promise<void>) | null): void {
  s_optLeave = optLeave;
}

/**
 * 执行当前注册的离开前置动作；未注册时直接返回。
 *
 * - 事务在守卫通过后、执行切换动作前调用，此时会话仍有效。
 * - 动作抛错时异常向上传播，切换动作不执行，事务以拒绝结束。
 */
export async function runLeaveAction(): Promise<void> {
  const optLeave = s_optLeave;
  if (optLeave === null) return;
  await optLeave();
}

/** 当前是否已注册守卫；供测试与诊断使用。 */
export function hasNavigationGuard(): boolean {
  return s_optGuard !== null;
}

/** 当前页面代际；供测试与诊断使用。 */
export function navigationGeneration(): number {
  return s_nGeneration;
}

/**
 * 只读询问守卫，不执行任何切换动作。
 *
 * - 保留给只需询问的调用方与既有回归用例；应用内导航一律走
 *   `runNavigationTransaction`。
 *
 * @returns 没有守卫或守卫放行时为 true。
 */
export async function requestNavigation(): Promise<boolean> {
  const optGuard = s_optGuard;
  if (optGuard === null || optGuard === undefined) return true;
  return optGuard();
}

/**
 * 在事务中完成「守卫检查 → 离开动作 → 切换动作」。
 *
 * - 入队即冻结：排在前面的事务执行期间，本事务也算在途，界面不得再发起导航。
 * - 队列串行；前一个事务成败都不阻塞后续事务。
 * - 守卫拒绝时返回 false，动作不执行，页面留在原地。
 *
 * @param fnAction 切换动作；返回 Promise 时事务等它完成再解冻。
 * @returns true 表示动作已执行并完成；false 表示被守卫拒绝。
 */
export async function runNavigationTransaction(fnAction: NavigationAction): Promise<boolean> {
  // 从入队起即置冻结：前面的事务执行期间本事务也算在途，界面不得再发起导航。
  setTransactionCount(s_nTransactions + 1);
  let bReleased = false;
  const release = (): void => {
    if (bReleased) return;
    bReleased = true;
    setTransactionCount(s_nTransactions - 1);
  };
  // 串行化：把本次事务接到队列尾部。前一个事务无论成败都不阻塞后续事务。
  const pRun: Promise<boolean> = s_upQueue.then(
    () => runTransactionInner(fnAction),
    () => runTransactionInner(fnAction),
  );
  s_upQueue = pRun.then(
    () => undefined,
    () => undefined,
  );
  try {
    return await pRun;
  } finally {
    // 守卫拒绝、动作抛错或成功都要解冻；失败时页面与草稿保持原样，错误由动作向
    // 调用方传播。
    release();
  }
}

/**
 * 在队列中执行一次事务：核验页面代际后才切换。
 *
 * @param fnAction 切换动作。
 * @returns true 表示动作已执行；false 表示守卫拒绝。
 */
async function runTransactionInner(fnAction: NavigationAction): Promise<boolean> {
  // 循环处理「等待期间页面代际变化」：旧判断作废，用当前守卫重新检查。
  for (;;) {
    const optGuard = s_optGuard;
    const nGenAtCheck = s_nGeneration;
    if (optGuard === null || optGuard === undefined) {
      // 无守卫：无需等保存，直接执行动作。离开前置动作仍要执行，它必须在会话或
      // 端点失效之前完成。
      await runLeaveAction();
      await fnAction();
      return true;
    }
    const bAllowed = await optGuard();
    if (!bAllowed) {
      return false;  // 用户取消或保存失败未确认：动作不执行。
    }
    if (nGenAtCheck !== s_nGeneration) {
      // 等待保存期间页面已切换（守卫被重新注册）：对新页面重新检查，不带着旧守卫
      // 的结论切换。
      continue;
    }
    // 先做离开前置动作（释放租约等，此时会话仍有效），再切换。不能把释放挪到 React
    // 卸载 cleanup：登出或切项目会先让会话失效，那里的 DELETE 必然 401 被吞。
    await runLeaveAction();
    // 离开动作可能耗时；期间代际若变化同样重新检查。
    if (nGenAtCheck !== s_nGeneration) continue;
    // 核验与动作之间不插入额外 await；异步切换要等它完成，冻结以动作完成为准。
    await fnAction();
    return true;
  }
}

/** 放弃未保存修改前的确认文案；不能静默丢弃。 */
export const kDiscardDraftMessage =
  "草稿尚未保存成功（可能网络中断）。确定放弃这些未保存的修改并离开吗？";

// 释放租约的请求预算（设计 §8.1）：登出或切项目前必须释放，但会话不可达时不能无限
// 等待。超预算后停止等待并提示「租约可能保留至到期」，已确认的离开仍放行——失败不能
// 改写成成功，也不阻断登出。
export const kReleaseBudgetMs = 5_000;
// 超时与抛错两条失败路径给出同一语义：失败不等于成功，租约可能保留至到期。
export const kReleaseBudgetMessage = "租约可能保留至到期：释放请求超时或失败。";
const kReleaseFailureLead = "租约可能保留至到期：释放租约失败";
export const kReleaseFailureMessage = `${kReleaseFailureLead}。`;

/**
 * 在预算内执行一次释放。
 *
 * - `fnRelease` 收到 `AbortSignal`，超时即中止底层请求。
 * - `bOk=false` 只表示「未确认释放」，调用方据此提示，但不得据此阻断离开。
 * - 重复调用的幂等由调用方（按令牌去重）负责，本函数只管预算与结果。
 *
 * @param fnRelease 实际释放动作。
 * @param nBudgetMs 预算毫秒数，默认 5000。
 * @param optTimers 定时器实现，测试可注入。
 * @returns 是否确认释放，以及失败原因文案。
 */
export async function releaseWithinBudget(
  fnRelease: (signalAbort: AbortSignal) => Promise<void>,
  nBudgetMs: number = kReleaseBudgetMs,
  optTimers: { setTimeout: (fn: () => void, ms: number) => unknown;
               clearTimeout: (h: unknown) => void } = {
    setTimeout: (fn, ms) => setTimeout(fn, ms),
    clearTimeout: (h) => clearTimeout(h as ReturnType<typeof setTimeout>),
  },
): Promise<{ bOk: boolean; error?: string }> {
  const controller = new AbortController();
  let hTimer: unknown = null;
  const pTimeout = new Promise<"timeout">((resolve) => {
    hTimer = optTimers.setTimeout(() => {
      controller.abort();
      resolve("timeout");
    }, nBudgetMs);
  });
  try {
    const race = await Promise.race([
      fnRelease(controller.signal).then(() => "done" as const),
      pTimeout,
    ]);
    if (race === "timeout") return { bOk: false, error: kReleaseBudgetMessage };
    return { bOk: true };
  } catch (e) {
    // 抛错与超时同一语义：都只说明未确认释放，不能改写成成功。提示去掉 Error 对象
    // 字符串化自带的 "Error: " 前缀，避免出现「失败：Error: ...」的重复前缀，同时保留
    // 底层原因以便定位。
    const strReason = (e instanceof Error ? e.message : String(e))
      .replace(/^(\s*Error:\s*)+/, "").trim();
    return { bOk: false,
             error: strReason === "" ? kReleaseFailureMessage
                                     : `${kReleaseFailureLead}（${strReason}）。` };
  } finally {
    if (hTimer !== null) optTimers.clearTimeout(hTimer);
  }
}

// 离开提示通道：释放失败要能被离开后的界面（App 顶栏）看到。页面卸载后其本地 state
// 不可见，所以放模块级单槽加订阅；新提示覆盖旧提示，消费后清空。
let s_strLeaveNotice: string | null = null;
const s_setNoticeSubscribers = new Set<() => void>();

/** 写入离开提示；null 表示清空。 */
export function setLeaveNotice(strNotice: string | null): void {
  s_strLeaveNotice = strNotice;
  for (const fn of [...s_setNoticeSubscribers]) fn();
}

/** 读取当前离开提示；未消费过则为 null。 */
export function getLeaveNotice(): string | null {
  return s_strLeaveNotice;
}

/**
 * 订阅离开提示变化。
 *
 * @param fnSubscriber 变化回调，不接收参数。
 * @returns 退订函数。
 */
export function subscribeLeaveNotice(fnSubscriber: () => void): () => void {
  s_setNoticeSubscribers.add(fnSubscriber);
  return () => {
    s_setNoticeSubscribers.delete(fnSubscriber);
  };
}


/**
 * 统一判断能否离开：先等最后一次保存，只有保存失败才要求用户确认丢弃。
 *
 * - 纯函数，便于在无浏览器环境下回归，包括「保存成功不得弹确认」。
 * - `fnFlush` 必须保存当前全部待保存内容，失败时抛错；等待期间新增的编辑会被这次
 *   flush 一并送达，不会凭更早某次 PUT 成功就放行。
 *
 * @param fnFlush 保存动作，失败时抛错。
 * @param fnConfirm 丢弃确认；返回 true 表示用户接受丢弃。
 * @returns 是否允许离开。
 */
export async function decideLeave(
  fnFlush: () => Promise<unknown>,
  fnConfirm: (strMessage: string) => boolean | Promise<boolean>,
): Promise<boolean> {
  try {
    await fnFlush();
    return true;
  } catch {
    return fnConfirm(kDiscardDraftMessage);
  }
}
