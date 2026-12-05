/**
 * 传输作业的 HTTP 通道：注入身份头、CSRF、超时与取消，并按状态码有界重试。
 *
 * - 作业绑定提交时的端点、用户与项目，三个头逐请求写入；`Authorization` 被移除。
 * - 非幂等 POST 不自动重放：超时或网络故障下不能假定服务端未执行，交用户决定。
 * - 429 可重试任意方法；502/503/504 只对幂等请求自动重放。
 * - 401 与 csrf_failed 交给 `fnOnAuthError` 刷新 CSRF，写请求仍不自动重放。
 */

import { SpApiError } from "../api/client";

/** 传输作业的作用域；构造时固定，作业期间不随账号切换变化。 */
export interface TransferScope {
  strEndpoint: string;
  strUserId: string;
  strProject: string;
  fnGetCsrf: () => string;
  fnOnAuthError: (errAuth: SpApiError) => Promise<void>;
}

export const kRetryBaseMs = 500;
export const kRetryCapMs = 10_000;
export const kRetryJitterMs = 500;
// 响应头时限：上传 PUT 不设总时限，避免慢速链路上误杀正常上传；HEAD/GET 与完成、
// 创建等小请求必须有界，半开连接不能把作业永久挂在 RUNNING。
export const kSmallRequestTimeoutMs = 30_000;
export const kCommitRequestTimeoutMs = 60_000;

/**
 * 按方法与路径选定本次请求的时限。
 *
 * @param strMethod HTTP 方法。
 * @param strPath 相对端点的请求路径。
 * @returns 毫秒数；0 表示不设总时限。
 */
function requestTimeoutMs(strMethod: string, strPath: string): number {
  const strUpper = strMethod.toUpperCase();
  if (strUpper === "PUT") return 0; // 分片正文：由分片大小与退避控制，不设总时限
  if (strUpper === "HEAD" || strUpper === "GET") return kSmallRequestTimeoutMs;
  if (strPath.endsWith("/complete") || strPath.endsWith("/claim") || strPath.endsWith("/renew")) {
    return kCommitRequestTimeoutMs;
  }
  return kCommitRequestTimeoutMs;
}

/**
 * 计算指数退避的基数，不含抖动。
 *
 * @param nAttempt 已重试次数，从 0 起。
 * @returns 退避毫秒数，上限 10000 毫秒；后台等待过长会让手动重试失去意义。
 */
export function retryBackoffMs(nAttempt: number): number {
  return Math.min(kRetryCapMs, kRetryBaseMs * 2 ** Math.max(0, nAttempt));
}

/**
 * 在退避值上加随机抖动，得到本次重试的等待时间。
 *
 * - 抖动让重试时刻散开：多个作业或标签页同时遇到限流、断网时，相同退避值会在
 *   同一毫秒一起重试，把限流解开后再打满一次。
 * - 传输重试与下载断点重试共用这一实现。
 * - `optFloorMs` 用于尊重服务端 Retry-After：取两者较大值后再加抖动。
 *
 * @param nAttempt 已重试次数，从 0 起。
 * @param optFloorMs 等待下限（毫秒），通常来自 Retry-After。
 * @returns 本次等待毫秒数。
 */
export function retryDelayMs(nAttempt: number, optFloorMs = 0): number {
  return Math.max(optFloorMs, retryBackoffMs(nAttempt)) + Math.random() * kRetryJitterMs;
}

/**
 * 等待指定毫秒，可被取消信号提前打断。
 *
 * - 已中止的信号直接抛出其 reason，不进入等待。
 *
 * @param nMilliseconds 等待毫秒数。
 * @param signalAbort 作业的取消信号。
 * @returns 等待结束或被中止时 settled。
 */
export function waitRetry(nMilliseconds: number, signalAbort: AbortSignal): Promise<void> {
  signalAbort.throwIfAborted();
  return new Promise((fnResolve, fnReject) => {
    const fnAbort = () => {
      clearTimeout(hTimer);
      fnReject(signalAbort.reason);
    };
    const hTimer = setTimeout(() => {
      signalAbort.removeEventListener("abort", fnAbort);
      fnResolve();
    }, nMilliseconds);
    signalAbort.addEventListener("abort", fnAbort, { once: true });
  });
}

/** 单个传输作业的 HTTP 通道；作用域与取消信号在构造时固定。 */
export class TransferTransport {
  constructor(private m_scope: TransferScope, private m_signal: AbortSignal) {}

  /**
   * 发一个请求，并按状态码做有界重试。
   *
   * - 重试预算：`nAttempt` 达到 5 即放弃，不再重放。
   * - 每次尝试重新读取 CSRF；401 时由 `fnOnAuthError` 刷新后再抛错。
   * - 作业取消优先于超时判定：信号中止时抛出其 reason，不报成超时。
   *
   * @param strPath 相对端点的请求路径。
   * @param jsInit 额外请求选项；方法缺省为 GET。
   * @returns 成功的响应；非 2xx 一律抛出 `SpApiError`。
   */
  async request(strPath: string, jsInit: RequestInit = {}): Promise<Response> {
    const strMethod = (jsInit.method ?? "GET").toUpperCase();
    for (let nAttempt = 0; ; nAttempt += 1) {
      this.m_signal.throwIfAborted();
      const strCsrf = this.m_scope.fnGetCsrf();
      const mapHeaders = new Headers(jsInit.headers);
      mapHeaders.delete("Authorization");
      mapHeaders.set("X-Project-ID", this.m_scope.strProject);
      mapHeaders.set("X-User-ID", this.m_scope.strUserId);
      if (!["GET", "HEAD"].includes(strMethod)) {
        mapHeaders.set("X-CSRF-Token", strCsrf);
      }
      // 组合"作业取消"与"响应头时限"：任一触发都中止 fetch，且超时不会被误报为用户取消。
      const hAbort = new AbortController();
      const fnForwardAbort = () => hAbort.abort(this.m_signal.reason);
      this.m_signal.addEventListener("abort", fnForwardAbort, { once: true });
      const nTimeoutMs = requestTimeoutMs(strMethod, strPath);
      let bTimedOut = false;
      const hTimer = nTimeoutMs > 0
        ? setTimeout(() => { bTimedOut = true; hAbort.abort(new DOMException("timeout", "TimeoutError")); }, nTimeoutMs)
        : null;
      let resHttp: Response;
      try {
        // 请求项目固定为作业提交时的项目；后端按当前账号授权校验。
        resHttp = await fetch(this.m_scope.strEndpoint + strPath, {
          ...jsInit, headers: mapHeaders, credentials: "include", signal: hAbort.signal,
        });
      } catch (errNetwork) {
        if (this.m_signal.aborted) throw this.m_signal.reason ?? errNetwork;
        // 非幂等 POST 在超时/网络故障下不能假定服务端未执行，交给用户重试，绝不自动重放。
        const bSafeToRetry = strMethod !== "POST";
        if (!bSafeToRetry || nAttempt >= 5) {
          if (bTimedOut) {
            throw new SpApiError({ status: 0, code: "request_timeout",
              message: `传输请求超时（${nTimeoutMs}ms）：${strPath}` });
          }
          throw errNetwork;
        }
        await waitRetry(retryDelayMs(nAttempt), this.m_signal);
        continue;
      } finally {
        if (hTimer !== null) clearTimeout(hTimer);
        this.m_signal.removeEventListener("abort", fnForwardAbort);
      }
      if (resHttp.ok) return resHttp;
      if (nAttempt < 5 && [429, 502, 503, 504].includes(resHttp.status)) {
        const strRetry = resHttp.headers.get("Retry-After");
        const nSeconds = strRetry && /^\d+$/.test(strRetry) ? Number(strRetry) : 0;
        const nDateDelay = strRetry && !nSeconds ? Date.parse(strRetry) - Date.now() : 0;
        await resHttp.body?.cancel();
        // 429 可安全重试任意方法；其余 5xx 只对幂等请求自动重放。
        if (resHttp.status !== 429 && strMethod === "POST") {
          // 落到下方错误解析，由调用方决定是否重试。
        } else {
          await waitRetry(retryDelayMs(nAttempt, Math.max(nSeconds * 1000, nDateDelay || 0)),
            this.m_signal);
          continue;
        }
      }
      const jsError = await resHttp.json().catch(() => ({}));
      const errAuth = new SpApiError({ status: resHttp.status, code: jsError.error?.code ?? "http_error",
        message: jsError.error?.message ?? `HTTP ${resHttp.status}` });
      if (errAuth.status === 401 || errAuth.code === "csrf_failed") {
        // 刷新 CSRF 供用户重试；鉴权失败的写请求不能自动重放。
        await this.m_scope.fnOnAuthError(errAuth);
      }
      throw errAuth;
    }
  }

  /**
   * 发请求并把响应体按 JSON 解析。
   *
   * @param strPath 相对端点的请求路径。
   * @param strMethod HTTP 方法，默认 GET。
   * @param jsBody 可选的 JSON 请求体。
   * @param mapExtra 额外请求头。
   * @returns 解析后的响应体。
   */
  async json<T>(strPath: string, strMethod = "GET", jsBody?: unknown, mapExtra?: Record<string, string>): Promise<T> {
    const resHttp = await this.request(strPath, { method: strMethod,
      headers: { ...mapExtra, ...(jsBody === undefined ? {} : { "Content-Type": "application/json" }) },
      body: jsBody === undefined ? undefined : JSON.stringify(jsBody) });
    return resHttp.json() as Promise<T>;
  }
}
