/**
 * 模态弹层的统一键盘与焦点行为。
 *
 * - 打开时把焦点移入面板首个可聚焦项；Tab 与 Shift+Tab 圈定在面板内。
 * - Escape 关闭；关闭后把焦点归还触发器。
 * - 用于声明 `aria-modal` 的阻断式弹层：背景不可交互，所以不注册外点关闭，
 *   外点由遮罩吞掉。
 * - 与 usePopoverA11y 的差别在归还条件：这里焦点已逃出面板也归还。
 */

import { useEffect, useRef } from "react";

const kFocusableSelector =
  'button:not([disabled]), [href], input:not([disabled]), select:not([disabled]), ' +
  'textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';

/**
 * 判断元素当前能否接收焦点。
 *
 * @param el 待检查元素，可为 null。
 * @returns 元素在文档内、有盒、可见、未禁用且不在 `inert` 子树中时为 true。
 */
function canFocus(el: HTMLElement | null): el is HTMLElement {
  return el !== null && el.isConnected && el.getClientRects().length > 0
    && getComputedStyle(el).visibility === "visible"
    && !el.matches(":disabled") && el.closest("[inert]") === null;
}

/**
 * 为阻断式模态弹层挂键盘与焦点行为。
 *
 * - 弹层生命周期只随 `bOpen` 变化，回调经 ref 读取最新值。
 *
 * @param opts 行为参数：
 *   - `bOpen` 开关，只在 false→true 时注册监听。
 *   - `refPanel` 面板容器。
 *   - `fnClose` 关闭回调。
 *   - `refTrigger` 触发元素，关闭后焦点优先归还给它。
 */
export function useModalA11y(opts: {
  bOpen: boolean;
  refPanel: { current: HTMLElement | null };
  fnClose: () => void;
  refTrigger?: { current: HTMLElement | null };
  optLabelId?: string;
}) {
  const { bOpen, refPanel, fnClose, refTrigger } = opts;
  const refClose = useRef(fnClose);
  refClose.current = fnClose;
  useEffect(() => {
    if (!bOpen) return;
    const elPanel = refPanel.current;
    const elPrevious = document.activeElement as HTMLElement | null;
    const first = Array.from(elPanel?.querySelectorAll<HTMLElement>(kFocusableSelector) ?? [])
      .find(canFocus);
    first?.focus();
    const onKey = (e: KeyboardEvent) => {
      if (e.key === "Escape") {
        e.preventDefault();
        e.stopPropagation();
        refClose.current();
        return;
      }
      if (e.key !== "Tab" || elPanel === null) return;
      const vItems = Array.from(elPanel.querySelectorAll<HTMLElement>(kFocusableSelector))
        .filter(canFocus);
      if (vItems.length === 0) {
        e.preventDefault();
        return;
      }
      const elFirst = vItems[0];
      const elLast = vItems[vItems.length - 1];
      const elActive = document.activeElement as HTMLElement | null;
      if (e.shiftKey && (elActive === elFirst || !elPanel.contains(elActive))) {
        e.preventDefault();
        elLast.focus();
      } else if (!e.shiftKey && (elActive === elLast || !elPanel.contains(elActive))) {
        e.preventDefault();
        elFirst.focus();
      }
    };
    window.addEventListener("keydown", onKey, true);
    return () => {
      window.removeEventListener("keydown", onKey, true);
      // 关闭后把焦点交还触发器；若触发器已不在文档中（页面卸载），退回已记录元素。
      const elTrigger = refTrigger?.current ?? null;
      if (canFocus(elTrigger)) elTrigger.focus();
      else if (canFocus(elPrevious)) elPrevious.focus();
    };
    // 弹层生命周期只随开关走；回调经 ref 读取最新值。
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [bOpen]);
}
