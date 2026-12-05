/**
 * 连接端点配置。
 *
 * - 端点存 sessionStorage：非敏感，标签页关闭即失效。
 * - 账号会话与 CSRF 只存内存，由 AuthProvider 管理；刷新页面时经
 *   GET /v1/auth/session 用 Cookie 恢复（docs/ui-username-password-auth-design.md §6.1）。
 * - 当前项目由服务端会话下发，前端不落盘；服务端每次请求仍校验授权。
 */

const kEndpoint = "sp.endpoint";

/**
 * 读取已保存的端点。
 *
 * @returns 完整 origin；未配置时返回空串，调用方按同源处理。
 */
export function loadEndpoint(): string {
  return sessionStorage.getItem(kEndpoint) ?? "";
}

/**
 * 保存端点。
 *
 * @param endpoint 完整 origin；空串表示同源（开发经 Vite 代理、生产经网关转发）。
 */
export function saveEndpoint(endpoint: string): void {
  sessionStorage.setItem(kEndpoint, endpoint);
}
