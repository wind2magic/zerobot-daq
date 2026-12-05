/**
 * API 通用类型与错误对象。
 *
 * - 契约类型集中在此，供 client 与服务端字段对齐时复用。
 * - 错误对象的 status 与 code 决定界面提示与处置方式。
 */

export interface ApiError {
  status: number;
  code: string;
  message: string;
  requestId?: string;
  // 冲突响应附带的业务上下文（如领取冲突的当前领取者），用于给出可操作提示。
  // 只在这类冲突里出现，不是通用错误载荷。
  details?: Record<string, unknown>;
}

export class SpApiError extends Error implements ApiError {
  status: number;
  code: string;
  requestId?: string;
  details?: Record<string, unknown>;

  constructor(err: ApiError) {
    super(err.message || `HTTP ${err.status} ${err.code}`);
    this.status = err.status;
    this.code = err.code;
    this.requestId = err.requestId;
    this.details = err.details;
  }
}


export interface ProjectSummary {
  packages_total: number;
  conversions: {
    QUEUED: number;
    RUNNING: number;
    SUCCEEDED: number;
    FAILED: number;
    CANCELED: number;
  };
}

export interface HealthStatus {
  status: string;
  database?: boolean;
  storage?: boolean;
  database_detail?: string;
  storage_detail?: string;
  /** 0–1 的磁盘可用比例；采样失败为 null/缺省。 */
  disk_free_ratio?: number | null;
}

/**
 * 业务请求的客户端配置。
 *
 * - 端点为空串表示同源：开发经 Vite 代理，生产经受控 Web 服务器转发。
 * - 账号会话下没有项目 Token；业务请求带 Cookie（credentials: include），
 *   Cookie 写请求自动附带 X-CSRF-Token（docs/ui-username-password-auth-design.md §6.3）。
 * - project / user 逐次随 X-Project-ID / X-User-ID 发送，另一个标签页切换项目
 *   或重新登录都不改变本页请求的归属；空值表示不发该头。
 */
export interface ApiConfig {
  admin?: boolean;
  permissions?: string[];
  onPermissionsChanged?: (clientId?: string) => void;
  endpoint: string;
  project: string;
  user: string;
  csrfToken: string;
  // CSRF 失效时刷新令牌；原请求不自动重放，避免非幂等写入重复执行。
  // 入参是客户端归属标识（endpoint），上层据此确认仍是当前客户端；
  // 旧客户端的迟到回调不会污染新端点或新会话。
  onCsrfFailed: (clientId?: string) => void;
  // 401 时回调：清理会话并回登录页，且不重放原写请求（§6.3）。
  // 入参同上，供调用方校验身份。
  onUnauthorized: (clientId?: string) => void;
  // 业务请求默认超时（毫秒）。省略时用 kRequestTimeoutMs（30s）；<=0 关闭默认超时，
  // 供确实需要长时间等待的调用方覆盖。单次请求仍可在 request 内部覆盖该值。
  requestTimeoutMs?: number;
}

/**
 * 标注能力状态（docs/lerobot-annotation-design.md §5）。
 *
 * - enabled 由服务端按候选数据集的格式与约束判定；请求成功不代表能力已启用。
 * - enabled=true 也不代表预览就绪，进度看 preparation.state。
 */
