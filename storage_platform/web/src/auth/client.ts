/**
 * 账号会话 API 客户端（docs/ui-username-password-auth-design.md §6.2）。
 *
 * - 所有请求带 credentials: "include"，会话 Cookie 由浏览器附带；HttpOnly 使
 *   JavaScript 读不到它，XSS 拿不到会话（§1.3）。
 * - Cookie 会话的写请求必须带 X-CSRF-Token，缺失会被服务端拒绝。
 * - 401 表示会话无效，调用方回登录页；写请求不自动重放。
 */

import { SpApiError } from "../api/client";
import type { LoginResponse, ProjectSelection } from "./types";

export interface AuthClientConfig {
  endpoint: string;
}

/**
 * 把非 2xx 响应转成 SpApiError。
 *
 * @param res 已收到的响应；响应体只读一次。
 * @returns 带 status / code / message / requestId 的错误；非 JSON 错误体保留 HTTP 状态。
 */
async function parseError(res: Response): Promise<SpApiError> {
  let code = "http_error";
  let message = `HTTP ${res.status}`;
  let requestId: string | undefined;
  try {
    const body = (await res.json()) as {
      error?: { code?: string; message?: string; request_id?: string };
    };
    if (body.error) {
      code = body.error.code ?? code;
      message = body.error.message ?? message;
      requestId = body.error.request_id;
    }
  } catch {
    // 非 JSON 错误体：保留 HTTP 状态信息
  }
  return new SpApiError({ status: res.status, code, message, requestId });
}

/**
 * 浏览器账号会话的请求封装。
 *
 * - endpoint 为空串表示同源。
 * - fetch 抛错统一转成 status=0 的 network_error，调用方不必区分异常形态。
 */
export class AuthClient {
  private m_sessionRead: Promise<LoginResponse | null> | null = null;
  constructor(private readonly endpoint: string) {}

  /**
   * 发一次请求并解析 JSON。
   *
   * @param method HTTP 方法。
   * @param path 以 `/` 开头的路径，拼在 endpoint 之后。
   * @param opts json 为请求体（非 undefined 时带 Content-Type）；csrf 非空时带
   *   X-CSRF-Token。
   * @returns 响应体；204 返回 undefined。
   */
  private async request<T>(
    method: string,
    path: string,
    opts: { json?: unknown; csrf?: string } = {},
  ): Promise<T> {
    const headers: Record<string, string> = { Accept: "application/json" };
    if (opts.json !== undefined) headers["Content-Type"] = "application/json";
    // 写请求带 CSRF：Cookie 会话必需，程序会话不走本客户端。
    if (opts.csrf) headers["X-CSRF-Token"] = opts.csrf;
    let res: Response;
    try {
      res = await fetch(this.endpoint + path, {
        method,
        headers,
        credentials: "include",
        body: opts.json !== undefined ? JSON.stringify(opts.json) : undefined,
      });
    } catch (e) {
      throw new SpApiError({
        status: 0,
        code: "network_error",
        message: `无法连接服务端 ${this.endpoint || "(同源)"}：${String(e)}`,
      });
    }
    if (!res.ok) throw await parseError(res);
    if (res.status === 204) return undefined as T;
    return (await res.json()) as T;
  }

  /**
   * 用户名口令登录。
   *
   * @param username 账号名。
   * @param password 口令；只随本次请求体发送，不落任何存储。
   * @returns 会话、当前项目与 CSRF 令牌。
   */
  login(username: string, password: string): Promise<LoginResponse> {
    return this.request("POST", "/v1/auth/login", {
      json: { username, password, client: "browser" },
    });
  }

  /**
   * 刷新页面后恢复会话。
   *
   * - 无效或过期 Cookie 返回 null，由 UI 回登录页；其它错误照常抛出。
   * - GET session 会轮换 CSRF，因此并发调用共享同一次在途请求：迟到的旧响应会让
   *   刚恢复的上传携带已失效令牌。只合并在途请求，不缓存结果。
   *
   * @returns 恢复成功的会话；未登录返回 null。
   */
  loadSession(): Promise<LoginResponse | null> {
    if (this.m_sessionRead === null) {
      this.m_sessionRead = this.readSession().finally(() => { this.m_sessionRead = null; });
    }
    return this.m_sessionRead;
  }

  private async readSession(): Promise<LoginResponse | null> {
    try {
      return await this.request<LoginResponse>("GET", "/v1/auth/session");
    } catch (e) {
      if (e instanceof SpApiError && e.status === 401) return null;
      throw e;
    }
  }

  /**
   * 切换当前项目。
   *
   * @param projectId 登录响应里下发过的项目 ID。
   * @param csrf 当前 CSRF 令牌。
   * @returns 新会话的项目上下文。
   */
  selectProject(projectId: string, csrf: string): Promise<ProjectSelection> {
    return this.request("POST", "/v1/auth/project", {
      json: { project_id: projectId },
      csrf,
    });
  }

  /**
   * 注销会话。
   *
   * @param csrf 当前 CSRF 令牌。
   */
  logout(csrf: string): Promise<void> {
    return this.request("POST", "/v1/auth/logout", { json: {}, csrf });
  }
}
