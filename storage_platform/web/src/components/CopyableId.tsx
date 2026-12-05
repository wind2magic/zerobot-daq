/**
 * 渲染可复制的长标识符（Blob ID / package_id / task_id / hash）。
 *
 * 约束：
 * - 等宽字体加前缀截断，避免 64 位十六进制 ID 撑破表格列。
 * - `title` 保留全文；复制按钮失败时用户仍可取回完整值。
 * - 复制结果只经 `role="status"` 播报，不弹横幅、不抢焦点。
 * - 提示 1600 ms 后自动回落；卸载时清掉定时器。
 */

import { useEffect, useRef, useState } from "react";

/**
 * 渲染一个可复制的前缀截断标识符。
 *
 * Props 要点：
 * - `value`：完整标识符，复制与 `title` 都使用原值。
 * - `head`：保留的前缀字符数，默认 12。
 * - `label`：可选的可见前缀标签，同时参与按钮的可访问名称。
 *
 * @returns 等宽 ID、复制按钮与读屏播报区。
 */
export function CopyableId({
  value,
  // 8 位前缀易撞、全文又会撑列，取 12。
  head = 12,
  label,
}: {
  value: string;
  head?: number;
  label?: string;
}) {
  const [bCopied, setBCopied] = useState(false);
  const timerRef = useRef(0);
  useEffect(() => () => window.clearTimeout(timerRef.current), []);

  const strShort = value.length > head ? `${value.slice(0, head)}…` : value;
  const copy = async () => {
    try {
      await navigator.clipboard.writeText(value);
      setBCopied(true);
      window.clearTimeout(timerRef.current);
      timerRef.current = window.setTimeout(() => setBCopied(false), 1600);
    } catch {
      // 剪贴板被拒（权限不足或非安全上下文）：不提示成功，全文仍可从 title 取得。
      setBCopied(false);
    }
  };

  return (
    <span className="copyable-id">
      {label !== undefined && <span className="muted">{label}</span>}
      <code className="mono small" title={value}>{strShort}</code>
      <button
        type="button"
        className="copy-btn"
        aria-label={`复制${label ?? "标识符"}`}
        onClick={() => void copy()}
      >
        {bCopied ? "已复制" : "复制"}
      </button>
      <span role="status" aria-live="polite" className="visually-hidden">
        {bCopied ? "已复制到剪贴板" : ""}
      </span>
    </span>
  );
}
