/**
 * 传输管理器的作用域注入。
 *
 * - `manager` 每个 Provider 实例持有，端点/用户变化时由上层 key 重挂并取消在途作业。
 * - `getScope` 在提交时核对登录用户与会话，用户已切换则拒绝提交，CSRF 失效只刷新会话。
 * - 作业进度按 200ms 发布，订阅与否由调用方选择，避免详情页整树重渲染。
 */

import { createContext, useContext, useEffect, useMemo, useRef, useSyncExternalStore, type ReactNode } from "react";
import { useAuth } from "../auth/AuthProvider";
import { TransferManager } from "./manager";
import type { TransferScope } from "./transport";

interface TransferContextValue {
  manager: TransferManager;
  getScope: (strProject: string) => TransferScope;
  vInterrupted: import("./manager").InterruptedTransfer[];
  clearInterrupted: () => void;
}
const TransferContext = createContext<TransferContextValue | null>(null);

/**
 * 为子树提供传输能力。
 *
 * Props 要点：
 * - `strEndpoint` / `strUserId`：传输作用域；任一变化时上层以 key 重挂，本组件卸载即
 *   `cancelAll`，因此父组件需要提前提示会取消的在途作业数。
 * - `onActiveChange`：在途作业数（PENDING/RUNNING/PAUSED）上报，卸载后归零。
 * - `onInterruptedChange`：待恢复作业数上报。
 * - `children`：被包裹的页面。
 */
export function TransferProvider({ strEndpoint, strUserId, onActiveChange, onInterruptedChange, children }: {
  strEndpoint: string;
  strUserId: string;
  // 在途作业数上报给父组件（顶栏设置面板）：切换端点前据此提示会取消的传输数量。
  onActiveChange?: (nActive: number) => void;
  onInterruptedChange?: (nInterrupted: number) => void;
  children: ReactNode;
}) {
  const auth = useAuth();
  const refAuth = useRef(auth);
  refAuth.current = auth;
  const manager = useMemo(() => new TransferManager(), []);
  const refLifecycle = useRef(0);
  // 回调放 ref：调用方常传内联箭头函数，不放进依赖可避免订阅 effect 每次渲染重建；
  // 重建会反复调度卸载清理，lifecycle 守卫虽能挡住误取消，但纯属多余。
  const refOnActiveChange = useRef(onActiveChange);
  refOnActiveChange.current = onActiveChange;
  const refOnInterruptedChange = useRef(onInterruptedChange);
  refOnInterruptedChange.current = onInterruptedChange;
  const vInterrupted = useSyncExternalStore(manager.subscribe, manager.getInterruptedSnapshot);
  const ctxValue = useMemo<TransferContextValue>(() => ({
    manager,
    vInterrupted,
    clearInterrupted: () => manager.clearInterrupted(),
    getScope: (strProject) => ({
    strEndpoint, strUserId, strProject,
    fnGetCsrf: () => {
      if (refAuth.current.session?.user.id !== strUserId) throw new Error("登录用户已改变，请重新提交任务");
      return refAuth.current.csrfToken;
    },
    fnOnAuthError: async (errAuth) => {
      if (errAuth.status === 401) refAuth.current.onUnauthorized();
      else if (errAuth.code === "csrf_failed") await refAuth.current.refreshSession();
    },
  }) }), [manager, strEndpoint, strUserId, vInterrupted]);
  const vJobs = useSyncExternalStore(manager.subscribe, manager.getSnapshot);
  const nActive = vJobs.filter((job) => ["PENDING", "RUNNING", "PAUSED"].includes(job.strState)).length;
  const bActive = nActive > 0;
  // 在途作业数上报给父组件，避免 key 重挂引发的 cancelAll 静默丢作业。
  useEffect(() => {
    refOnActiveChange.current?.(nActive);
  }, [nActive]);
  useEffect(() => {
    refOnInterruptedChange.current?.(vInterrupted.length);
  }, [vInterrupted.length]);
  useEffect(() => {
    const nLifecycle = ++refLifecycle.current;
    return () => {
      // StrictMode 的挂载检查会立即重新建立 effect，不能误取消此时提交的作业。
      queueMicrotask(() => {
        if (refLifecycle.current !== nLifecycle) return;
        manager.cancelAll();
        // 卸载后不再有本 Provider 的作业；不清零会让下次挂载前的提示读到旧数字。
        refOnActiveChange.current?.(0);
      });
    };
  }, [manager]);
  useEffect(() => {
    if (!bActive) return;
    const fnBeforeUnload = (evtUnload: BeforeUnloadEvent) => { evtUnload.preventDefault(); evtUnload.returnValue = ""; };
    window.addEventListener("beforeunload", fnBeforeUnload);
    return () => window.removeEventListener("beforeunload", fnBeforeUnload);
  }, [bActive]);
  return <TransferContext.Provider value={ctxValue}>{children}</TransferContext.Provider>;
}

/**
 * 只取传输能力，不订阅作业快照。
 *
 * `manager` 与 `getScope` 是 Provider 内 `useMemo` 的稳定引用，调用方不会随进度重渲染。
 * 详情页只需要提交下载的能力；订阅进度的是传输页。
 *
 * @returns 传输上下文；不在 Provider 内时抛错。
 */
export function useTransferScope() {
  const ctxValue = useContext(TransferContext);
  if (!ctxValue) throw new Error("传输组件必须位于 TransferProvider 中");
  return ctxValue;
}

/**
 * 取传输能力并订阅作业列表。
 *
 * 仅传输页使用：每次进度发布都会让调用方重渲染。
 *
 * @returns 传输上下文与当前作业列表。
 */
export function useTransfers() {
  const ctxValue = useTransferScope();
  const vJobs = useSyncExternalStore(ctxValue.manager.subscribe, ctxValue.manager.getSnapshot);
  return { ...ctxValue, vJobs };
}
