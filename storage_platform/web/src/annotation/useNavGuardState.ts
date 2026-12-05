/**
 * navGuard 状态的 React 订阅 hook。
 *
 * 约束：
 * - `navGuard.ts` 刻意不依赖 React，`web/test_nav_guard.mjs` 才能在 node 下直接编译回归；
 *   React 订阅属纯 UI 关注点，因此单独成模块。
 * - 三处调用点（App 的导航入口、ProjectSwitcher、标注工作台）共用本实现，不再各复制
 *   一份 `useState + useEffect`。
 * - 只用 useState / useEffect，不用 useSyncExternalStore：兼容仓库既有的无浏览器组件桩
 *   （`test_annotation_guard.mjs` 的最小 React 实现）。
 */

import { useEffect, useState } from "react";
import { subscribeNavigationTransition } from "./navGuard";

/**
 * 订阅导航过渡 / 编辑冻结状态。
 *
 * - `fnRead` 读取当前快照（如 isNavigationTransition、isEditingFrozen）；订阅回调触发时
 *   重新读取，state 与模块状态保持一致。
 * - `fnRead` 进入依赖数组；调用方需传入稳定引用，否则每次渲染都会重订阅。
 *
 * @param fnRead 返回当前布尔快照的读取函数。
 * @returns 当前快照；初始值与每次订阅通知后的读取结果一致。
 */
export function useNavGuardState(fnRead: () => boolean): boolean {
  const [bState, setState] = useState(fnRead);
  useEffect(
    () => subscribeNavigationTransition(() => setState(fnRead())),
    [fnRead],
  );
  return bState;
}
