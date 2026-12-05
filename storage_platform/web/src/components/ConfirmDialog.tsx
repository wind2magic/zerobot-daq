/**
 * 阻断式确认对话框：危险动作的统一形状。
 *
 * 规则来自 DESIGN.md「不可逆动作必须经过审核单或确认」：对话框列出对象、后果与可选明细。
 *
 * - 默认焦点落在「取消」，Tab 圈定在面板内，Escape 取消，关闭后焦点归还触发器。
 * - 面板内的 Enter 不代用户确认，只有按钮自身处理。
 * - 用 portal 挂到 body，避免被表格 overflow、工作台 sticky 等局部布局裁剪。
 */

import { useCallback, useId, useRef, useState, type ReactNode } from "react";
import { createPortal } from "react-dom";
import { useModalA11y } from "./useModalA11y";

/** 一次确认请求的文案与形状。 */
export interface ConfirmOptions {
  strTitle: string;
  strMessage: ReactNode;
  strConfirmLabel: string;
  strCancelLabel?: string;
  bDanger?: boolean;
  arrDetails?: { strLabel: string; strValue: string }[];
}

/**
 * 渲染当前待确认动作；没有待确认动作时返回 null。
 *
 * Props 要点：
 * - `optOptions` 为 null 表示关闭，组件不渲染任何节点。
 * - `fnResolve` 被调用一次并以 true 表示确认、false 表示取消。
 */
export function ConfirmDialog({
  optOptions,
  fnResolve,
}: {
  optOptions: ConfirmOptions | null;
  fnResolve: (bAccept: boolean) => void;
}) {
  const refPanel = useRef<HTMLDivElement | null>(null);
  const refCancel = useRef<HTMLButtonElement | null>(null);
  const strTitleId = useId();
  const strMessageId = useId();
  const bOpen = optOptions !== null;
  const fnClose = useCallback(() => fnResolve(false), [fnResolve]);
  useModalA11y({ bOpen, refPanel, fnClose });
  if (optOptions === null) return null;
  return createPortal(
    <div className="confirm-scene" role="presentation">
      <div className="confirm-backdrop" aria-hidden="true" />
      <div
        className="confirm-card"
        ref={refPanel}
        role="alertdialog"
        aria-modal="true"
        aria-labelledby={strTitleId}
        aria-describedby={strMessageId}
        onKeyDown={(e) => {
          // 面板内的 Enter 不替用户确认危险动作：只有聚焦确认按钮时才提交。
          if (e.key === "Enter" && (e.target as HTMLElement).tagName !== "BUTTON") {
            e.preventDefault();
          }
        }}
      >
        <h2 id={strTitleId}>{optOptions.strTitle}</h2>
        <div id={strMessageId} className="confirm-message">{optOptions.strMessage}</div>
        {optOptions.arrDetails !== undefined && optOptions.arrDetails.length > 0 && (
          <dl className="confirm-details">
            {optOptions.arrDetails.map((jsItem) => (
              <div key={jsItem.strLabel}>
                <dt>{jsItem.strLabel}</dt>
                <dd>{jsItem.strValue}</dd>
              </div>
            ))}
          </dl>
        )}
        <div className="confirm-actions">
          <button ref={refCancel} type="button" onClick={() => fnResolve(false)}>
            {optOptions.strCancelLabel ?? "取消"}
          </button>
          <button
            type="button"
            className={optOptions.bDanger ? "danger" : "primary"}
            onClick={() => fnResolve(true)}
          >
            {optOptions.strConfirmLabel}
          </button>
        </div>
      </div>
    </div>,
    document.body,
  );
}

/**
 * 管理单个待确认动作。
 *
 * - 同一时刻只保留一个待确认动作。
 * - 新请求以 false 结束旧请求，避免一次点击被消费给两笔操作。
 *
 * @returns `request` 返回用户的选择；`elConfirm` 需由调用方渲染到树上。
 */
export function useConfirmAction() {
  const [optOptions, setOptions] = useState<ConfirmOptions | null>(null);
  const refResolve = useRef<((bAccept: boolean) => void) | null>(null);
  const request = useCallback((optNext: ConfirmOptions): Promise<boolean> => {
    refResolve.current?.(false);
    setOptions(optNext);
    return new Promise((fnResolve) => {
      refResolve.current = (bAccept: boolean) => {
        refResolve.current = null;
        setOptions(null);
        fnResolve(bAccept);
      };
    });
  }, []);
  const fnResolve = useCallback((bAccept: boolean) => {
    refResolve.current?.(bAccept);
  }, []);
  const elConfirm = <ConfirmDialog optOptions={optOptions} fnResolve={fnResolve} />;
  return { elConfirm, request };
}
