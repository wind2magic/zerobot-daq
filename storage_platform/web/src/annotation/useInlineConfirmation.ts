/**
 * 就地二次确认（丢弃草稿类操作）的请求 / 响应状态。
 *
 * 约束：
 * - 每条待确认请求是一条 Promise；同一时刻只保留一条，新请求先以 false 结束旧请求。
 * - 取消、换 scope、组件卸载都以 false 完成，调用方不得留待确认 Promise 未决，
 *   否则导航冻结会一直悬挂。
 */

import { useCallback, useEffect, useRef, useState } from "react";

/**
 * 发起一条就地确认请求，并返回待确认文案与响应入口。
 *
 * - `strScope` 变化时清空文案，并把在手请求按“取消”完成。
 * - `resolve` 消费当前请求后立即置空，重复调用不会二次结算。
 *
 * @param strScope 确认上下文标识；变化即视为切换对象，旧请求作废。
 * @returns `message` 待确认文案（无请求时为 null）、`request` 发起请求、`resolve` 提交响应。
 */
export function useInlineConfirmation(strScope: string) {
  const [message, setMessage] = useState<string | null>(null);
  const pendingRef = useRef<((bAccept: boolean) => void) | null>(null);
  const resolve = useCallback((bAccept: boolean) => {
    const fnResolve = pendingRef.current;
    pendingRef.current = null;
    setMessage(null);
    fnResolve?.(bAccept);
  }, []);
  const request = useCallback((strMessage: string): Promise<boolean> => {
    // 新请求取消旧请求，绝不把一次点击消费给两笔丢弃操作。
    pendingRef.current?.(false);
    setMessage(strMessage);
    return new Promise((fnResolve) => { pendingRef.current = fnResolve; });
  }, []);
  useEffect(() => {
    setMessage(null);
    return () => {
      pendingRef.current?.(false);
      pendingRef.current = null;
    };
  }, [strScope]);
  return { message, request, resolve };
}
