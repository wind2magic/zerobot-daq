/**
 * 请求超时与取消信号的组合。
 *
 * - 默认 30 秒后中止底层 fetch：服务端半开连接、被中间设备吞掉的请求不会让调用方
 *   永久等待，也不会只有静默挂起而无失败可观测。
 * - 调用方自己的 `AbortSignal` 仍可提前取消，两者任一触发即中止。
 * - 单独成模块是为能在 node 契约测试里直接覆盖默认超时、覆盖、组合三条分支。
 */

/** 默认请求超时（毫秒）。 */
export const kRequestTimeoutMs = 30_000;

// 按可选静态成员取用，避免绑定具体 TypeScript lib 版本；缺失时走下面的手工实现，
// 不退化成"无超时"。
interface AbortSignalStatics {
  timeout?: (nMilliseconds: number) => AbortSignal;
  any?: (vSignals: AbortSignal[]) => AbortSignal;
}
const kSignalStatics = AbortSignal as unknown as AbortSignalStatics;

/**
 * 生成到点自动中止的信号。
 *
 * @param nMilliseconds 超时毫秒数。
 * @returns 超时后以 `TimeoutError` 中止的信号。
 */
function timeoutSignal(nMilliseconds: number): AbortSignal {
  if (typeof kSignalStatics.timeout === "function") return kSignalStatics.timeout(nMilliseconds);
  const hController = new AbortController();
  setTimeout(() => hController.abort(new DOMException("请求超时", "TimeoutError")), nMilliseconds);
  return hController.signal;
}

/**
 * 组合调用方信号与默认超时信号。
 *
 * - `nTimeoutMs` 非正或非有限值表示关闭默认超时，长轮询、长连接由调用方自行控制。
 * - 返回 `undefined` 表示不带 signal：与传一个永不中止的信号语义相同，但少挂监听器。
 *
 * @param optSignal 调用方信号，可为 `undefined`。
 * @param nTimeoutMs 默认超时（毫秒）。
 * @returns 组合后的信号，或 `undefined`。
 */
export function composeRequestSignal(
  optSignal: AbortSignal | undefined,
  nTimeoutMs: number,
): AbortSignal | undefined {
  const vSignals: AbortSignal[] = [];
  if (optSignal !== undefined) vSignals.push(optSignal);
  if (Number.isFinite(nTimeoutMs) && nTimeoutMs > 0) vSignals.push(timeoutSignal(nTimeoutMs));
  if (vSignals.length === 0) return undefined;
  if (vSignals.length === 1) return vSignals[0];
  if (typeof kSignalStatics.any === "function") return kSignalStatics.any(vSignals);
  // 兜底：手工转发。只在本次请求生命周期内挂监听器，任一信号中止即中止组合信号。
  const hController = new AbortController();
  for (const hSignal of vSignals) {
    if (hSignal.aborted) {
      hController.abort(hSignal.reason);
      return hController.signal;
    }
    hSignal.addEventListener("abort", () => hController.abort(hSignal.reason), { once: true });
  }
  return hController.signal;
}
