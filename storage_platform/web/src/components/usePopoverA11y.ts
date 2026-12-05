/**
 * 就地弹层的键盘与焦点行为（docs/ui-username-password-auth-design.md §6.2、§9）。
 *
 * - 打开时把焦点移入面板首个可聚焦项，不停留在背后的触发器上。
 * - Escape 或外点关闭，关闭后把焦点归还触发按钮。
 * - Tab 在面板内循环，防止焦点逃逸到背景的顶栏与页面控件。
 * - settings、project-switcher 一类 `.settings` 面板共用此实现，键盘行为保持一致。
 */

import { useEffect } from "react";

/**
 * 为就地弹层挂键盘、外点与焦点行为。
 *
 * - 监听器在 `bOpen` 为 true 时注册，关闭时清除。
 *
 * @param opts 行为参数：
 *   - `bOpen` 弹层是否打开。
 *   - `refPanel` 弹层容器。
 *   - `refTrigger` 触发按钮，关闭后焦点归还到它。
 *   - `fnClose` 关闭回调。
 *   - `fnIgnoreOutside` 返回 true 的点击不算外部，例如触发按钮本身。
 */
export function usePopoverA11y(opts: {
  bOpen: boolean;
  refPanel: { current: HTMLElement | null };
  refTrigger: { current: HTMLElement | null };
  fnClose: () => void;
  fnIgnoreOutside?: (target: HTMLElement) => boolean;
}) {
  const { bOpen, refPanel, refTrigger, fnClose, fnIgnoreOutside } = opts;
  useEffect(() => {
    if (!bOpen) return;
    const elPanel = refPanel.current;
    const strSelector =
      'button:not([disabled]), [href], input:not([disabled]), select:not([disabled]), ' +
      'textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';
    // 打开即把焦点移入面板首个可聚焦项：键盘/读屏用户的焦点不再停留在背后的触发器上。
    elPanel?.querySelector<HTMLElement>(strSelector)?.focus();
    const onKey = (e: KeyboardEvent) => {
      if (e.key === "Escape") {
        e.preventDefault();
        fnClose();
        refTrigger.current?.focus();
        return;
      }
      if (e.key !== "Tab") return;
      const vItems = elPanel
        ? Array.from(elPanel.querySelectorAll<HTMLElement>(strSelector))
        : [];
      if (vItems.length === 0) return;
      const elFirst = vItems[0];
      const elLast = vItems[vItems.length - 1];
      const elActive = document.activeElement as HTMLElement | null;
      // 首尾接成环，焦点不出面板：Shift+Tab 在首项落末项，Tab 在末项回首项；
      // 焦点已逃出面板时一并拉回，避免继续外溢到背景控件。
      if (e.shiftKey && (elActive === elFirst || !elPanel?.contains(elActive))) {
        e.preventDefault();
        elLast.focus();
      } else if (!e.shiftKey && (elActive === elLast || !elPanel?.contains(elActive))) {
        e.preventDefault();
        elFirst.focus();
      }
    };
    const onDown = (e: PointerEvent) => {
      const target = e.target as HTMLElement | null;
      if (!target) return;
      if (elPanel?.contains(target)) return;
      if (fnIgnoreOutside && fnIgnoreOutside(target)) return;
      fnClose();
      refTrigger.current?.focus();
    };
    window.addEventListener("keydown", onKey);
    window.addEventListener("pointerdown", onDown);
    return () => {
      window.removeEventListener("keydown", onKey);
      window.removeEventListener("pointerdown", onDown);
      // 关闭时把焦点归还触发器（仅在焦点仍留在弹层内时）。
      if (document.activeElement && elPanel?.contains(document.activeElement)) {
        refTrigger.current?.focus();
      }
    };
    // fnClose 多为内联箭头函数，逐渲染变化；弹层生命周期只随 bOpen 走。
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [bOpen]);
}
