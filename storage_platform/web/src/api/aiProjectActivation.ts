/**
 * AI 项目激活的管理员客户端（仅供「AI 模型设置」页里的紧凑激活卡使用）。
 *
 * 为什么单独成文件：这些端点只被低频管理员页面调用，放在 ApiClient 里会让首屏
 * 入口 chunk 承担不需要的体积（同 aiOpenAi.ts 的 P1-10 约定）。ApiClient 只暴露
 * 公开的 `send`，凭据、CSRF、项目绑定与超时仍由它统一处理。
 *
 * 与并行后端的约定（URL 只在本文件出现；页面只按方法名调用）：
 * - GET  `/v1/admin/projects`                       → 管理员项目分页
 * - GET  `/v1/admin/projects/{id}/ai-activation`     → `AiProjectActivationSnapshot`
 * - PUT  同路径，体见 {@link AiActivationPutBody}     → 快照或空；调用方成功后重读
 * - POST `/v1/admin/projects/{id}/ai-activation/disable`，体 `{expected_revision}`
 * - GET  `/v1/admin/ai-workers?project_id={id}`       → `{items}`
 * - GET  `/v1/admin/projects/{id}/annotation-labels` → `{labels}`
 * - GET  `/v1/admin/users`                          → 管理员用户分页
 * - POST `/v1/admin/ai-workers`                     体 `{user_id,project_id,enabled}`
 *
 * 所有写请求都必须带 Idempotency-Key；键是否复用由页面按用户意图决定。
 */

import type { RequestOptions } from "./client";
import type { AnnotationLabel } from "./models";

/** 管理员可选项目。 */
export interface AiAdminProject {
  project_id: string;
  name: string;
}

/** 管理员账户（用于登记 Worker）。 */
export interface AiAdminUser {
  user_id: string;
  username: string;
  display_name?: string | null;
  admin: boolean;
  disabled: boolean;
}

/** 已登记的 Worker。字段名由后端定义，页面只读结构化字段或退回下标。 */
export interface AiAdminWorker {
  registration_id: string;
  registration_revision: number;
  credential_generation?: string | null;
  user_id?: string | null;
  label?: string | null;
  name?: string | null;
}

/** 激活快照中的一个标签。 */
export interface AiSnapshotLabel {
  label_id?: string | null;
  name: string;
  /** true 表示间隔级；缺省按点级。 */
  interval?: boolean;
}

/** 激活卡读取的快照；首次使用时 `{revision:0, enabled:false}`。 */
export interface AiProjectActivationSnapshot {
  enabled: boolean;
  revision: number;
  effective?: boolean;
  execution_blocker?: string | { code?: string; message?: string } | null;
  authorization_generation?: string | null;
  camera?: string | null;
  worker?: { registration_id: string; registration_revision: number } | null;
  labels?: AiSnapshotLabel[] | null;
  window?: { window_us: number; max_output_tokens: number } | null;
  /** 停用记录可能保留上一份完整策略；旧 summary 视图可能只有摘要字段。 */
  evidence?: {
    artifact_sha256?: string | null;
    attested_by?: string | null;
    expires_at_ms?: number;
    base_url?: string | null;
    model?: string | null;
    config_sha256?: string | null;
  } | null;
  config?: AiActivationModelConfig | null;
}

interface ListPage<T> {
  items: T[];
  next_cursor?: string | null;
}

interface WireWorker {
  worker_registration_id: string;
  revision: number;
  user_id: string;
  enabled: boolean;
}

function toWorker(worker: WireWorker): AiAdminWorker {
  return {
    registration_id: worker.worker_registration_id,
    registration_revision: worker.revision,
    credential_generation: String(worker.revision),
    user_id: worker.user_id,
  };
}

/** 激活卡的模型配置快照形状（与 OpenAiConfigSnapshot 字段一致）。 */
export interface AiActivationModelConfig {
  revision: number;
  sha256: string;
  base_url: string;
  protocol: string;
  model: string;
  expected_response_model: string;
  output_mode: string;
  chat_token_field: string;
}

/** PUT 请求体；字段与后端逐字对应。 */
export interface AiActivationPutBody {
  expected_revision: number;
  authorization_generation: string;
  profile: { id: string; kind: "annotation" };
  config: AiActivationModelConfig;
  worker: {
    registration_id: string;
    registration_revision: number;
    credential_generation: string;
  };
  camera: string;
  labels: { label_id: string; kind: "point" | "interval" }[];
  window: {
    window_us: number;
    input_mode: "image";
    max_calls_per_attempt: 1;
    max_output_tokens: number;
  };
  evidence: {
    source: "local_admin_provisioned";
    kind: "operator_declaration";
    artifact_sha256: string;
    attested_by: string;
    attested_at_ms: number;
    expires_at_ms: number;
    base_url: string;
    model: string;
    config_sha256: string;
    credential_generation: string;
  };
}

/** 本适配器实际用到的客户端能力：只转发请求。 */
export type RequestSender = {
  send<T>(strMethod: string, strPath: string, jsOptions?: RequestOptions): Promise<T>;
};

/** 编码路径段（项目 ID 是服务端标识，按段编码，不拼进查询）。 */
function seg(strValue: string): string {
  return encodeURIComponent(strValue);
}

/**
 * 管理员 AI 激活端点。
 *
 * Props 要点：`api` 必须已绑定当前会话；管理员身份由页面与接口层复核。
 */
export class AiProjectAdminApi {
  constructor(private readonly api: RequestSender) {}

  private async listAll<T>(strPath: string, signal?: AbortSignal): Promise<T[]> {
    const items: T[] = [];
    const seen = new Set<string>();
    let cursor: string | null | undefined;
    do {
      const query = new URLSearchParams({ limit: "200" });
      if (cursor) query.set("cursor", cursor);
      const page: ListPage<T> = await this.api.send("GET", `${strPath}?${query}`, { signal });
      items.push(...page.items);
      cursor = page.next_cursor;
      if (cursor) {
        if (seen.has(cursor) || seen.size >= 50) throw new Error("无法完整读取管理列表，请刷新后重试。");
        seen.add(cursor);
      }
    } while (cursor);
    return items;
  }

  /** 管理员可选项目清单。 */
  listProjects(signal?: AbortSignal): Promise<AiAdminProject[]> {
    return this.listAll("/v1/admin/projects", signal);
  }

  /** 单个项目的激活快照。 */
  async getActivation(strProjectId: string, signal?: AbortSignal): Promise<AiProjectActivationSnapshot> {
    type WireActivation = Omit<AiProjectActivationSnapshot, "labels"> & {
      labels?: { label_id: string; kind: "interval" | "point" }[];
    };
    const snapshot: WireActivation = await this.api.send("GET", `/v1/admin/projects/${seg(strProjectId)}/ai-activation`, { signal });
    return { ...snapshot, labels: snapshot.labels?.map((label) => ({
      label_id: label.label_id, name: "", interval: label.kind === "interval",
    })) };
  }

  /** 项目已登记的 Worker。 */
  async listWorkers(strProjectId: string, signal?: AbortSignal): Promise<AiAdminWorker[]> {
    const query = new URLSearchParams({ project_id: strProjectId, limit: "200" });
    const page: ListPage<WireWorker> = await this.api.send("GET", `/v1/admin/ai-workers?${query}`, { signal });
    return page.items.filter((worker) => worker.enabled).map(toWorker);
  }

  /** 项目可用标签（新增的管理员路由由后端提供）。 */
  async listLabels(strProjectId: string, signal?: AbortSignal): Promise<AnnotationLabel[]> {
    const labels: { labels: AnnotationLabel[] } = await this.api.send("GET", `/v1/admin/projects/${seg(strProjectId)}/annotation-labels`, { signal });
    return labels.labels;
  }

  /** 管理员账户清单（登记 Worker 用）。 */
  listUsers(signal?: AbortSignal): Promise<AiAdminUser[]> {
    return this.listAll("/v1/admin/users", signal);
  }

  /** 为项目登记一个 Worker（由指定账户承担推理）。 */
  async registerWorker(
    strProjectId: string,
    strUserId: string,
    strIdempotencyKey: string,
    signal?: AbortSignal,
  ): Promise<AiAdminWorker> {
    if (strIdempotencyKey.trim() === "") {
      return Promise.reject(new TypeError("Idempotency-Key 不能为空"));
    }
    const worker: WireWorker = await this.api.send("POST", "/v1/admin/ai-workers", {
      json: { user_id: strUserId, project_id: strProjectId, enabled: true },
      idempotencyKey: strIdempotencyKey,
      signal,
    });
    return toWorker(worker);
  }

  /** 写入（启用/更新）激活；响应正文不作为状态来源，调用方成功后重读。 */
  putActivation(
    strProjectId: string,
    jsBody: AiActivationPutBody,
    strIdempotencyKey: string,
    signal?: AbortSignal,
  ): Promise<unknown> {
    if (strIdempotencyKey.trim() === "") {
      return Promise.reject(new TypeError("Idempotency-Key 不能为空"));
    }
    if (!Number.isSafeInteger(jsBody.expected_revision) || jsBody.expected_revision < 0) {
      return Promise.reject(new TypeError("expected_revision 必须是非负整数"));
    }
    return this.api.send("PUT", `/v1/admin/projects/${seg(strProjectId)}/ai-activation`, {
      json: jsBody,
      idempotencyKey: strIdempotencyKey,
      signal,
    });
  }

  /** 停用；带 CAS revision。 */
  disableActivation(
    strProjectId: string,
    nRevision: number,
    strIdempotencyKey: string,
    signal?: AbortSignal,
  ): Promise<unknown> {
    if (strIdempotencyKey.trim() === "") {
      return Promise.reject(new TypeError("Idempotency-Key 不能为空"));
    }
    if (!Number.isSafeInteger(nRevision) || nRevision < 0) {
      return Promise.reject(new TypeError("expected_revision 必须是非负整数"));
    }
    return this.api.send(
      "POST",
      `/v1/admin/projects/${seg(strProjectId)}/ai-activation/disable`,
      { json: { expected_revision: nRevision }, idempotencyKey: strIdempotencyKey, signal },
    );
  }
}

/**
 * 计算本次重新批准应写的授权代数。
 *
 * - 首次（旧值为空）从 `"1"` 开始。
 * - 否则按十进制字符串 +1（BigInt，避免超过 2^53 后丢精度）。
 * - 旧值不是十进制数字串时返回 null：不替服务端猜测，页面要求先刷新状态。
 *
 * @param strOld 快照里的 authorization_generation。
 * @returns 下一代字符串；无法解析时为 null。
 */
export function nextAuthorizationGeneration(strOld: string | null | undefined): string | null {
  if (strOld === null || strOld === undefined || strOld.trim() === "") return "1";
  const strTrimmed = strOld.trim();
  if (!/^\d+$/.test(strTrimmed)) return null;
  return (BigInt(strTrimmed) + 1n).toString();
}
