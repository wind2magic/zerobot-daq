/**
 * Web 账号会话的 DTO 与错误码（docs/ui-username-password-auth-design.md §6.1/§6.2）。
 *
 * - 会话与 CSRF Token 只保存在 React 内存。
 * - 端点与项目偏好可存 sessionStorage，这两项不是敏感数据。
 * - 密码不进入 URL、localStorage、日志或错误消息。
 */

export type ProjectPermission = "data.read" | "data.manage" | "data.convert" | "annotation.edit" | "quality.review" | "training.deliver";

export interface WebUser {
  admin?: boolean;
  id: string;
  username: string;
  display_name: string;
}

export interface WebProject {
  permissions?: ProjectPermission[];
  project_id: string;
  name: string;
  can_write: boolean;
}

export interface AuthSession {
  user: WebUser;
  projects: WebProject[];
  current_project_id: string | null;
  csrf_token: string;
  expires_at: string;
}

export interface LoginResponse {
  user: WebUser;
  projects: WebProject[];
  current_project_id: string | null;
  csrf_token: string;
  expires_at: string;
}

/**
 * `POST /v1/auth/project` 的响应：只有项目字段与新签发的 CSRF，不含 user（§4.3）。
 *
 * - 调用方必须把它合并进已有会话，不能整体替换，否则会丢掉 user。
 */
export interface ProjectSelection {
  current_project_id: string | null;
  projects: WebProject[];
  can_write?: boolean;
  csrf_token?: string;
}

/** 服务端错误码（§8.1）；前端只据 `code` 决定提示与行为。 */
export type AuthErrorCode =
  | "invalid_request"
  | "invalid_credentials"
  | "unauthorized"
  | "session_expired"
  | "auth_ambiguous"
  | "legacy_token_disabled"
  | "project_required"
  | "csrf_failed"
  | "not_found"
  | "username_exists"
  | "rate_limited"
  | "service_unavailable";
