/**
 * 服务端 HTTP API 客户端（契约见 docs/api.md）。
 *
 * - 会话令牌只保存在内存（App 级 state），不写入 URL、日志或 localStorage（设计文档 §8）。
 * - 每个业务请求固定携带本页的项目与用户，服务端逐次校验授权。
 * - 需要去重的写请求带 Idempotency-Key；键的生成与复用策略由调用方或 ./keys 决定。
 * - 契约类型在 ./models，幂等键与路径编码在 ./keys，此处保留客户端方法与兼容导出。
 */

import type { QualityFlow, QualityPage, QualityHistory, TrainingSnapshot, ManagedUser } from "./workflow";
import type { ActiveLearningCapability, ActiveLearningCollection, ActiveLearningPageResult } from "./activeLearning";
import { mergeEpisodeIndexes } from "../annotation/model";
import { discoverQcPackage } from "../annotation/qcDiscovery";

import {
  SpApiError,
  PackagePage,
  VersionInfo,
  VersionPage,
  ConversionTask,
  ConversionPage,
  HealthStatus,
  ProjectSummary,
  ApiConfig,
  AnnotationPreparation,
  AnnotationStatus,
  AnnotationEvent,
  AnnotationEpisodeRecord,
  AnnotationLabel,
  AnnotationLabelSet,
  AnnotationEpisodeView,
  AnnotationClaim,
  AnnotationRenewResult,
  AnnotationDraftResult,
  AnnotationAiImportResult,
  AnnotationSubmitResult,
  AnnotationReviewContext,
  AnnotationReviewDecisionRequest,
  AnnotationReviewResult,
  AnnotationReviewPage,
  AnnotationEpisodeStatusPage,
  AnnotationPreviewIndex,
  AnnotationPreviewSummary,
  AnnotationPreviewEpisodeResult,
  UploadPage,
} from "./models";
import { stableConversionKey, seg } from "./keys";
import { readBoundedBody } from "../review/curves/model";
import { issuesQcRefQuery, nextIssuesCursor, type IssuesPage } from "../quality/actionPayload";
import { composeRequestSignal, kRequestTimeoutMs } from "./requestSignal";

export * from "./models";
export * from "./keys";

export const kNodeNotMemberCode = "node_not_member";

/** 单次业务请求的可选项（供 send 转发）。 */
export type RequestOptions = {
  json?: unknown;
  idempotencyKey?: string;
  signal?: AbortSignal;
  /** 含临时密钥：仅 HTTPS/本机回环，不跟随重定向，不使用缓存。 */
  sensitive?: boolean;
};

function isProtectedApiUrl(url: URL): boolean {
  return url.protocol === "https:" || (url.protocol === "http:" &&
    ["localhost", "127.0.0.1", "[::1]"].includes(url.hostname));
}

/** 采集任务除新建外的写动作（保留在客户端，供页面类型引用）。 */


// 错误文案：先说事实，再说该做什么，不承诺自动恢复。
export const kNodeNotMemberNotice =
  "本节点已被移出集群成员，不再接受写请求。这是终态：重试不会成功，" +
  "请联系运维把该节点重新加入集群，或下线并从负载均衡摘除。";

// readiness 的 503 正文没有 error 对象：引擎 ready() 的 detail 落在 database_detail。
const kNodeNotMemberDetail = "node_not_member";

/**
 * 能力探测的进程内去重表：键为能力名，值为「身份指纹 + 在途 Promise」。
 *
 * 同一页面的多个组件常同时挂载并各探一次能力，会并发打同一端点；403 时更会
 * 叠加成请求风暴。按 端点|用户|项目 缓存，身份变化自然换键，不会读到别人的结果。
 */
const kCapabilityCache = new Map<string, { strKey: string; pPromise: Promise<unknown> }>();

/**
 * 判定写请求是否因节点被移出集群被拒。
 *
 * @param e 任意异常。
 * @returns true 表示业务码为 node_not_member。
 */
export function isNodeNotMemberError(e: unknown): boolean {
  return e instanceof SpApiError && e.code === kNodeNotMemberCode;
}

/**
 * 判定 readiness 是否因节点被移出集群未就绪。
 *
 * @param e 任意异常。
 * @returns true 表示 503 且 detail 为 node_not_member。
 */
export function isNodeNotMemberReadiness(e: unknown): boolean {
  if (!(e instanceof SpApiError) || e.status !== 503) return false;
  const detail = e.details?.database_detail;
  return typeof detail === "string" && detail === kNodeNotMemberDetail;
}

/**
 * 判定失败是否属于「节点已被移出集群」。
 *
 * 两种可观测形态：写请求的 503 业务码，或 readiness 不就绪的 detail。
 *
 * @param e 任意异常。
 * @returns true 表示终态，重试不会成功。
 */
export function isNodeNotMemberFailure(e: unknown): boolean {
  return isNodeNotMemberError(e) || isNodeNotMemberReadiness(e);
}

/**
 * 判定错误是否可退避重试。
 *
 * - 网络错误（status 0）与 5xx 属瞬时失败，可重试。
 * - 被移除节点是唯一必须排除的 5xx 终态。
 * - 未知异常按瞬时处理，避免改变其它失败的处理方式。
 *
 * 仅测试使用：Web 端没有通用自动重试器（页面按业务决定，传输走自己的退避），
 * src/ 内无生产调用方；保留此导出是为了让 test_client.mjs 钉住「被移除节点不可重试」
 * 这一分类契约。新增生产调用方时删掉本说明并改为普通导出。
 *
 * @param e 任意异常。
 * @returns true 表示可重试。
 */
export function isRetryableApiError(e: unknown): boolean {
  if (isNodeNotMemberError(e)) return false;
  if (!(e instanceof SpApiError)) return true;
  return e.status === 0 || e.status >= 500;
}

/**
 * 把异常转成界面可读的文案。
 *
 * 终态给出可操作提示，其余沿用「状态 码: 消息」。
 *
 * @param e 任意异常。
 * @returns 单行说明，不含堆栈。
 */
export function describeApiError(e: unknown): string {
  if (isNodeNotMemberFailure(e)) return kNodeNotMemberNotice;
  return e instanceof SpApiError ? `${e.status} ${e.code}: ${e.message}` : String(e);
}


export class ApiClient {
  private readonly m_previewIndexCache = new Map<string, { value: number[]; expiresAt: number }>();
  private readonly m_previewIndexInflight = new Map<string, Promise<number[] | null>>();

  constructor(private cfg: ApiConfig) {}

  /**
   * 供按路由加载的扩展模块转发请求（凭据、CSRF、项目绑定与超时仍由本类处理）。
   * 业务路径与校验留在对应页面分包，入口 chunk 不为低频页面承担体积（P1-10）。
   * 公开而非 protected：适配器以结构化类型持有它，不做越权访问的强制转换。
   */
  send<T>(strMethod: string, strPath: string, jsOptions: RequestOptions = {}): Promise<T> {
    return this.request<T>(strMethod, strPath, jsOptions);
  }

  get userId(): string { return this.cfg.user; }
  get isAdmin(): boolean { return this.cfg.admin ?? false; }
  hasPermission(strPermission: string): boolean { return this.isAdmin || (this.cfg.permissions?.includes(strPermission) ?? true); }
  // 能力探测是"读一次就够"的接口，但同一页面常常有多个组件同时挂载（例如入口页
  // 与内嵌的审核队列），会并发打同一个端点。这里做进程内去重：同一端点+用户+项目
  // 在短窗口内共用同一个在途 Promise；被拒绝（403）的结果同样缓存，
  // 因为它对当前身份是终态——重复请求只会制造无意义的 403 风暴。
  qualityCapability(signal?: AbortSignal): Promise<{ enabled: boolean; command_version: number }> {
    const strKey = `${this.cfg.endpoint}|${this.cfg.user}|${this.cfg.project}`;
    const jsCache = kCapabilityCache.get("quality");
    if (jsCache !== undefined && jsCache.strKey === strKey) return jsCache.pPromise as Promise<{ enabled: boolean; command_version: number }>;
    const pPromise = this.request<{ enabled: boolean; command_version: number }>("GET", "/v1/quality/capability", { signal })
      .catch((err) => {
        // 只有 403 值得缓存（身份决定，不会再变）；其他错误下次重试。
        if ((err as { status?: number })?.status !== 403) kCapabilityCache.delete("quality");
        throw err;
      });
    kCapabilityCache.set("quality", { strKey, pPromise });
    return pPromise;
  }
  // 同 qualityCapability：多组件并发探测时共享在途 Promise，403 结果也缓存。
  activeLearningCapability(signal?: AbortSignal): Promise<ActiveLearningCapability> {
    const strKey = `${this.cfg.endpoint}|${this.cfg.user}|${this.cfg.project}`;
    const jsCache = kCapabilityCache.get("active-learning");
    if (jsCache !== undefined && jsCache.strKey === strKey) return jsCache.pPromise as Promise<ActiveLearningCapability>;
    const pPromise = this.request<ActiveLearningCapability>("GET", "/v1/active-learning/capability", { signal })
      .catch((err) => {
        if ((err as { status?: number })?.status !== 403) kCapabilityCache.delete("active-learning");
        throw err;
      });
    kCapabilityCache.set("active-learning", { strKey, pPromise });
    return pPromise;
  }
  activeLearningList<T>(collection: ActiveLearningCollection, cursor?: string, signal?: AbortSignal): Promise<ActiveLearningPageResult<T>> {
    const query = cursor ? `?${new URLSearchParams({ cursor })}` : "";
    return this.request("GET", `/v1/active-learning/${collection}${query}`, { signal });
  }
  activeLearningPlan<T>(planId: string, revision?: number, signal?: AbortSignal): Promise<T> {
    if (!/^[a-f0-9]{32}$/.test(planId)) return Promise.reject(new TypeError("无效的主动学习计划编号"));
    const query = revision === undefined ? "" : `?${new URLSearchParams({ revision: String(revision) })}`;
    return this.request("GET", `/v1/active-learning/plans/${seg(planId)}${query}`, { signal });
  }
  activeLearningExport<T>(planId: string, revision: number, signal?: AbortSignal): Promise<T> {
    if (!/^[a-f0-9]{32}$/.test(planId)) return Promise.reject(new TypeError("无效的主动学习计划编号"));
    const query = new URLSearchParams({ revision: String(revision) });
    return this.request("GET", `/v1/active-learning/plans/${seg(planId)}/export?${query}`, { signal });
  }
  activeLearningWrite<T>(path: string, body: unknown, idempotencyKey: string, signal?: AbortSignal): Promise<T> {
    if (!/^(?:feedback|inventories|plans(?:\/[a-f0-9]{32}\/(?:revisions|confirm|cancel|records))?)$/.test(path)) {
      return Promise.reject(new TypeError("无效的主动学习写入路径"));
    }
    return this.request("POST", `/v1/active-learning/${path}`, { json: body, idempotencyKey, signal });
  }

  listQuality(jsFilters: Record<string, string | number | boolean | undefined> = {}, signal?: AbortSignal, bTraining = false): Promise<QualityPage> {
    const query = new URLSearchParams();
    for (const [strKey, value] of Object.entries(jsFilters)) if (value !== undefined) query.set(strKey, String(value));
    return this.request("GET", `${bTraining ? "/v1/training/episodes" : "/v1/quality/episodes"}?${query}`, { signal });
  }
  getQuality(strPackage: string, nEpisode: number, signal?: AbortSignal): Promise<QualityFlow> {
    return this.request("GET", `/v1/quality/packages/${seg(strPackage)}/episodes/${seg(nEpisode)}`, { signal });
  }
  qualityHistory(strPackage: string, nEpisode: number, signal?: AbortSignal): Promise<QualityHistory> {
    return this.request("GET", `/v1/quality/packages/${seg(strPackage)}/episodes/${seg(nEpisode)}/history`, { signal });
  }
  /**
   * 问题分页：从当前流转绑定的报告/分片按游标读取。
   *
   * - `qcRef` 必须是流转当前的 `qc_ref`；服务端只比对其中出现的字段，缺 `report_sha256`
   *   时全部判 409 `qc_stale`，因此这里直接拒绝，不发一个必然失败的请求。
   * - 只有 `report_sha256` 时发送紧凑摘要；完整对象走 JSON，受请求行上限约束。
   * - `limit` 不超过 200（服务端上限），缺省取 200。
   * - 返回体的 `next_cursor` 由 {@link nextIssuesCursor} 归一：调用方只按非空字符串继续翻页。
   */
  qualityIssues(strPackage: string, nEpisode: number,
                jsOptions: { qcRef: Record<string, unknown>; limit?: number; offset?: number;
                             cursor?: string; rule?: string; mustHandle?: boolean },
                signal?: AbortSignal): Promise<IssuesPage> {
    const strQcRef = issuesQcRefQuery(jsOptions.qcRef);
    if (strQcRef === null) {
      return Promise.reject(new Error("质检报告身份缺失（qc_ref.report_sha256），不能读取问题分页"));
    }
    const query = new URLSearchParams();
    query.set("limit", String(Math.min(200, Math.max(1, Math.trunc(jsOptions.limit ?? 200)))));
    query.set("qc_ref", strQcRef);
    if (jsOptions.cursor) query.set("cursor", jsOptions.cursor);
    else query.set("offset", String(jsOptions.offset ?? 0));
    if (jsOptions.rule) query.set("rule", jsOptions.rule);
    if (jsOptions.mustHandle) query.set("must_handle", "1");
    return this.request<IssuesPage>("GET", `/v1/quality/packages/${seg(strPackage)}/episodes/${seg(nEpisode)}/issues?${query}`, { signal });
  }

  qualityAction(strPackage: string, nEpisode: number, strAction: string, jsInput: Record<string, unknown>, strKey: string = crypto.randomUUID()): Promise<QualityFlow> {
    return this.request("POST", `/v1/quality/packages/${seg(strPackage)}/episodes/${seg(nEpisode)}/actions/${seg(strAction)}`, { json: jsInput, idempotencyKey: strKey });
  }
  listSnapshots(signal?: AbortSignal): Promise<{ items: TrainingSnapshot[] }> { return this.request("GET", "/v1/training/snapshots", { signal }); }
  getSnapshot(strId: string, signal?: AbortSignal): Promise<TrainingSnapshot> { return this.request("GET", `/v1/training/snapshots/${seg(strId)}`, { signal }); }
  exportSnapshot(strId: string): Promise<TrainingSnapshot> { return this.request("GET", `/v1/training/snapshots/${seg(strId)}/export`); }
  createSnapshot(jsInput: Record<string, unknown>, strKey: string = crypto.randomUUID()): Promise<TrainingSnapshot> { return this.request("POST", "/v1/training/snapshots", { json: jsInput, idempotencyKey: strKey }); }
  snapshotAction(strId: string, strAction: string, jsInput: Record<string, unknown>, strKey: string = crypto.randomUUID()): Promise<TrainingSnapshot> {
    return this.request("POST", `/v1/training/snapshots/${seg(strId)}/${seg(strAction)}`, { json: jsInput, idempotencyKey: strKey, timeoutMs: 120_000 });
  }
  listUsers(signal?: AbortSignal, strCursor?: string): Promise<{ items: ManagedUser[]; next_cursor?: string | null }> {
    const query = new URLSearchParams({ limit: "200" });
    if (strCursor) query.set("cursor", strCursor);
    return this.request("GET", `/v1/admin/users?${query}`, { signal });
  }
  listUserProjects(strId: string, signal?: AbortSignal): Promise<{ items: { project_id: string; permissions: string[] }[] }> { return this.request("GET", `/v1/admin/users/${seg(strId)}/projects`, { signal }); }
  manageUser(strId: string | null, jsInput: Record<string, unknown>, strKey: string = crypto.randomUUID()): Promise<unknown> { return this.request(strId === null ? "POST" : "PATCH", `/v1/admin/users${strId ? "/" + seg(strId) : ""}`, { json: jsInput, idempotencyKey: strKey }); }
  setUserPermissions(strId: string, strProject: string, arrPermissions: string[], strKey: string = crypto.randomUUID()): Promise<unknown> { return this.request("PUT", `/v1/admin/users/${seg(strId)}/projects/${seg(strProject)}`, { json: { permissions: arrPermissions }, idempotencyKey: strKey }); }
  revokeUserSessions(strId: string, strKey: string = crypto.randomUUID()): Promise<unknown> { return this.request("POST", `/v1/admin/users/${seg(strId)}/revoke-sessions`, { json: {}, idempotencyKey: strKey }); }
  enableQuality(strKey: string = crypto.randomUUID()): Promise<{ enabled: boolean }> { return this.request("POST", "/v1/admin/features/quality-workflow", { json: {}, idempotencyKey: strKey }); }
  backfillQuality(strKey: string = crypto.randomUUID()): Promise<{ added: number; has_more: boolean }> { return this.request("POST", "/v1/admin/quality/backfill", { json: {}, idempotencyKey: strKey }); }


  // 本客户端的归属标识（端点 + 项目 + 登录用户）。共享缓存（QC 发现）按它分上下文，
  // 切换端点/项目/用户后不复用旧上下文的结果（整批开发设计 §8.2）。
  get scopeId(): string {
    return `${this.cfg.endpoint}|${this.cfg.project}|${this.cfg.user}`;
  }

  // 项目与用户绑定头。
  //
  // - Cookie 会话的当前项目存在服务端会话里；另一个标签页切换项目会让本页请求落到别的
  //   项目（界面显示 P1、数据来自 P2）。因此每个业务请求固定本页项目与登录用户。
  // - 服务端逐次校验授权（未授权 404、无写权限 403）；X-Project-ID 不修改会话当前项目。
  // - 会话管理端点不走本客户端（AuthClient 负责），此处可无条件携带。
  // - 不走 request() 的裸 fetch（预览索引、通用 Blob 读取）也必须带同一组头，否则同一
  //   页面的读取会落到两个不同项目。
  private boundHeaders(): Record<string, string> {
    const headers: Record<string, string> = { Accept: "application/json" };
    if (this.cfg.project) headers["X-Project-ID"] = this.cfg.project;
    if (this.cfg.user) headers["X-User-ID"] = this.cfg.user;
    return headers;
  }

  private async request<T>(
    method: string,
    path: string,
    opts: RequestOptions & { timeoutMs?: number } = {},
  ): Promise<T> {
    if (opts.sensitive && (typeof location === "undefined" ||
        !isProtectedApiUrl(new URL(location.href)) ||
        !isProtectedApiUrl(new URL(this.cfg.endpoint + path, location.href)))) {
      throw new TypeError("密钥查询需要通过 HTTPS 或本机回环地址访问管理端。");
    }
    const headers = this.boundHeaders();
    if (opts.json !== undefined) headers["Content-Type"] = "application/json";
    if (opts.idempotencyKey) headers["Idempotency-Key"] = opts.idempotencyKey;
    // Cookie 会话的所有非安全方法都要求 CSRF（§8.2）；GET/HEAD 不需要。
    const bMutating = method !== "GET" && method !== "HEAD";
    if (bMutating && this.cfg.csrfToken) headers["X-CSRF-Token"] = this.cfg.csrfToken;
    // 默认给所有业务请求一个时限：半开连接/被中间设备吞掉的请求不能永久挂住页面。
    // 调用方自己的 signal 与之组合（任一触发即中止），因此取消语义不受影响。
    const nTimeoutMs = opts.timeoutMs ?? this.cfg.requestTimeoutMs ?? kRequestTimeoutMs;
    const hSignal = composeRequestSignal(opts.signal, nTimeoutMs);

    let res: Response;
    try {
      res = await fetch(this.cfg.endpoint + path, {
        method,
        headers,
        // 会话 Cookie 由浏览器自动携带；HttpOnly 阻止脚本读取（§1.3）。
        credentials: "include",
        body: opts.json !== undefined ? JSON.stringify(opts.json) : undefined,
        ...(opts.sensitive ? { redirect: "error", cache: "no-store" } as const : {}),
        // 释放租约等带预算的请求可中止底层 fetch（超时即中止，不继续占着连接）。
        signal: hSignal,
      });
    } catch (e) {
      // 超时与"调用方主动取消/网络不可达"分开：前者是可重试的瞬时失败，文案要说明
      // 时限，否则用户只看到一句"无法连接"而不知道请求其实发出过。
      const bTimedOut = hSignal !== undefined && hSignal.aborted && !(opts.signal?.aborted ?? false);
      throw new SpApiError({
        status: 0,
        code: bTimedOut ? "request_timeout" : "network_error",
        message: bTimedOut
          ? `请求超时（${nTimeoutMs}ms）：${this.cfg.endpoint || "(同源)"} 未在时限内响应`
          : `无法连接服务端 ${this.cfg.endpoint || "(同源)"}：${String(e)}`,
      });
    }
    if (!res.ok) {
      let code = "http_error";
      let message = `HTTP ${res.status}`;
      let requestId: string | undefined;
      let details: Record<string, unknown> | undefined;
      try {
        const body = (await res.json()) as {
          error?: { code?: string; message?: string; request_id?: string };
        } & Record<string, unknown>;
        if (body.error) {
          code = body.error.code ?? code;
          message = body.error.message ?? message;
          requestId = body.error.request_id;
        }
        // 冲突响应把上下文放在顶层（如 holder/current）；剥离 error 后保留其余字段。
        const { error: _omit, ...rest } = body;
        void _omit;
        if (Object.keys(rest).length > 0) details = rest;
      } catch {
        // 非 JSON 错误体：保留 HTTP 状态信息
      }
      // CSRF 轮换会让旧标签页的写请求失败；刷新 token 但不重放原请求。
      // 传入本客户端身份（endpoint）：上层据此忽略旧客户端的迟到回调。
      if (res.status === 403 && code === "csrf_failed") this.cfg.onCsrfFailed(this.cfg.endpoint);
      // 401：会话失效，通知上层清理状态并回登录页（不在此重放请求，§6.3）。
      if (res.status === 403 && code === "forbidden") this.cfg.onPermissionsChanged?.(this.cfg.endpoint);
      if (res.status === 401) this.cfg.onUnauthorized(this.cfg.endpoint);
      throw new SpApiError({ status: res.status, code, message, requestId, details });
    }
    if (res.status === 204) return undefined as T;
    return (await res.json()) as T;
  }

  listPackages(params: {
    device?: string;
    task?: string;
    from?: string;
    to?: string;
    tags?: Record<string, string>;
    limit?: number;
    cursor?: string;
    include_total?: boolean;
    signal?: AbortSignal;
  }): Promise<PackagePage> {
    const q = new URLSearchParams();
    if (params.device) q.set("device", params.device);
    if (params.task) q.set("task", params.task);
    if (params.from) q.set("from", params.from);
    if (params.to) q.set("to", params.to);
    for (const [k, v] of Object.entries(params.tags ?? {})) {
      if (k) q.set(`tags.${k}`, v);
    }
    if (params.limit) q.set("limit", String(params.limit));
    if (params.cursor) q.set("cursor", params.cursor);
    if (params.include_total) q.set("include_total", "1");
    const qs = q.toString();
    return this.request("GET", `/v1/packages${qs ? `?${qs}` : ""}`, { signal: params.signal });
  }

  // 上传记录（GET /v1/uploads）：服务端状态机里的上传会话，按创建时间倒序、游标分页。
  // 传输页只展示 COMPLETE（历史文件）；进行中的进度是浏览器侧瞬时状态，不写入这里。
  listUploads(params: {
    state?: string;
    limit?: number;
    cursor?: string;
    signal?: AbortSignal;
  } = {}): Promise<UploadPage> {
    const q = new URLSearchParams();
    if (params.state) q.set("state", params.state);
    if (params.limit) q.set("limit", String(params.limit));
    if (params.cursor) q.set("cursor", params.cursor);
    const qs = q.toString();
    return this.request("GET", `/v1/uploads${qs ? `?${qs}` : ""}`, { signal: params.signal });
  }

  // ---- 建包写路径（浏览器「新建数据包」入口）----
  // 四步都按 api.md：建包、建版本、发布要求 Idempotency-Key；清单 PUT 是整份替换。
  // 重试必须复用同一组键，否则会建出多个包或版本（见 packages/create.ts 的流程）。
  createPackage(idempotencyKey: string): Promise<{ package_id: string; latest_version: number; created_at: string }> {
    return this.request("POST", "/v1/packages", { json: {}, idempotencyKey });
  }

  createVersion(packageId: string, expectedParentVersion: number,
                opts: { note?: string } = {}, idempotencyKey: string): Promise<{
    package_id: string; version: number; state: string; expected_parent_version: number;
  }> {
    const json: Record<string, unknown> = { expected_parent_version: expectedParentVersion };
    if (opts.note) json.note = opts.note;
    return this.request("POST", `/v1/packages/${seg(packageId)}/versions`, { json, idempotencyKey });
  }

  setManifest(packageId: string, version: number, manifest: {
    metadata?: Record<string, unknown>; entries: { path: string; role: string; blob_id: string }[];
  }): Promise<{ package_id: string; version: number; state: string; manifest_digest: string; entry_count: number }> {
    return this.request("PUT", `/v1/packages/${seg(packageId)}/versions/${seg(version)}/manifest`, { json: manifest });
  }

  publishVersion(packageId: string, version: number, manifestDigest: string,
                 idempotencyKey: string): Promise<{
    package_id: string; version: number; state: string; latest_version: number; published_at: string;
  }> {
    return this.request("POST", `/v1/packages/${seg(packageId)}/versions/${seg(version)}/publish`,
      { json: { manifest_digest: manifestDigest }, idempotencyKey });
  }

  // 删除上传记录：只允许未并入数据包的文件（已归属返回 409 blob_owned）。
  deleteUpload(uploadId: string): Promise<{ upload_id: string; blob_id: string; deleted: boolean }> {
    return this.request("DELETE", `/v1/uploads/${seg(uploadId)}`);
  }

  // 删除数据包版本（墓碑）：204；后续版本列表立即不再返回它。
  async deleteVersion(packageId: string, version: number): Promise<void> {
    await this.request("DELETE", `/v1/packages/${seg(packageId)}/versions/${seg(version)}`);
  }

  getVersion(packageId: string, version: number, signal?: AbortSignal): Promise<VersionInfo> {
    return this.request("GET", `/v1/packages/${seg(packageId)}/versions/${seg(version)}`, { signal });
  }

  // 版本列表：按版本号倒序、游标分页；已删除版本不返回，草稿需要写令牌。
  // 时间线用它枚举版本：不能依赖「v1 必须可读」（v1 删除后整个详情会 404），
  // 也不能按 latest_version 并发探测 1..latest（版本号有空洞，请求量无上限）。
  listVersions(
    packageId: string,
    params: { limit?: number; cursor?: string; signal?: AbortSignal } = {},
  ): Promise<VersionPage> {
    const q = new URLSearchParams();
    if (params.limit) q.set("limit", String(params.limit));
    if (params.cursor) q.set("cursor", params.cursor);
    const qs = q.toString();
    return this.request(
      "GET",
      `/v1/packages/${seg(packageId)}/versions${qs ? `?${qs}` : ""}`,
      { signal: params.signal },
    );
  }

  projectSummary(): Promise<ProjectSummary> {
    return this.request("GET", "/v1/summary");
  }

  healthReady(): Promise<HealthStatus> {
    return this.request("GET", "/health/ready");
  }

  healthLive(): Promise<{ status: string }> {
    return this.request("GET", "/health/live");
  }

  // ---- 转换任务（设计文档 SP-CLIENT-ARCH-001 §4.2；部署未启用时返回 404/405）----

  // 创建转换任务。
  //
  // - 幂等键由调用方提供并在重试时复用：同一 key 加同一指纹才返回原任务，每次随机生成
  //   等于关闭幂等（双击或重试会重复创建任务）。
  // - 省略 opt_idempotencyKey 时按请求体派生稳定键：同一输入视为同一次意图；输入变化
  //   （换了版本、转换器或参数）自然落到新键。
  createConversion(
    body: {
      source_package_id: string;
      source_version: number;
      converter: string;
      parameters?: unknown;
    },
    opt_idempotencyKey?: string,
  ): Promise<ConversionTask> {
    return this.request("POST", "/v1/conversions", {
      json: body,
      idempotencyKey: opt_idempotencyKey ?? stableConversionKey(body),
    });
  }

  getConversion(id: string): Promise<ConversionTask> {
    return this.request("GET", `/v1/conversions/${seg(id)}`);
  }

  listConversions(params: {
    state?: string;
    package_id?: string;
    limit?: number;
    cursor?: string;
  }): Promise<ConversionPage> {
    const q = new URLSearchParams();
    if (params.state) q.set("state", params.state);
    if (params.package_id) q.set("package_id", params.package_id);
    if (params.limit) q.set("limit", String(params.limit));
    if (params.cursor) q.set("cursor", params.cursor);
    const qs = q.toString();
    return this.request("GET", `/v1/conversions${qs ? `?${qs}` : ""}`);
  }

  cancelConversion(id: string): Promise<void> {
    return this.request("POST", `/v1/conversions/${seg(id)}/cancel`, { json: {} });
  }

  // ---- 时间标注（docs/lerobot-annotation-design.md §5）----

  // 能力与准备状态。enabled 只表示候选数据集格式可标注；编辑前必须 READY。
  // 可选 signal：页面卸载或切换上下文时中止在途请求，退出页面后不再拉数据。
  getAnnotationStatus(packageId: string, version: number,
                      signal?: AbortSignal): Promise<AnnotationStatus> {
    return this.request("GET", `/v1/packages/${seg(packageId)}/versions/${seg(version)}/annotation`,
                        { signal });
  }

  // 准备预览：创建或复用内置 lerobot-v3-preview 转换任务。幂等键按（包, 版本）派生，
  // 重复发起只得到同一任务（§3.1）。
  prepareAnnotation(
    packageId: string,
    version: number,
    optIdempotencyKey?: string,
  ): Promise<AnnotationPreparation> {
    const key = optIdempotencyKey ?? `web-annot-prep-${packageId}-${version}`;
    return this.request("POST", `/v1/packages/${seg(packageId)}/versions/${seg(version)}/annotation/prepare`, {
      json: {},
      idempotencyKey: key,
    });
  }

  // 读取某历史版本某 episode 的已发布事件（旧版本可读，无条目返回空集）。
  getAnnotationEpisode(
    packageId: string,
    version: number,
    episode: number,
  ): Promise<AnnotationEpisodeView> {
    return this.request(
      "GET",
      `/v1/packages/${seg(packageId)}/versions/${seg(version)}/annotation/episodes/${seg(episode)}`,
    );
  }

  listAnnotationLabels(): Promise<AnnotationLabelSet> {
    return this.request("GET", "/v1/annotation-labels");
  }

  putAnnotationLabels(expectedRevision: number, labels: AnnotationLabel[]): Promise<AnnotationLabelSet> {
    return this.request("PUT", "/v1/annotation-labels", {
      json: { expected_revision: expectedRevision, labels },
    });
  }

  // 领取 episode 编辑权（§4.2）。返回的 lease_token 只在此响应出现一次。
  claimAnnotation(packageId: string, episode: number, strPurpose: "annotation" | "review" = "annotation"): Promise<AnnotationClaim> {
    return this.request("POST", `/v1/packages/${seg(packageId)}/annotation/episodes/${seg(episode)}/claim`, {
      json: { purpose: strPurpose },
    });
  }

  renewAnnotationLease(packageId: string, episode: number, leaseToken: string): Promise<AnnotationRenewResult> {
    return this.request(
      "POST",
      `/v1/packages/${seg(packageId)}/annotation/episodes/${seg(episode)}/claim/renew`,
      { json: { lease_token: leaseToken } },
    );
  }

  // 释放领取（令牌放请求体，不放 URL，§5）。可选 signal 用于 5s 释放预算（§8.1）。
  async releaseAnnotation(packageId: string, episode: number, leaseToken: string,
                          signal?: AbortSignal): Promise<void> {
    await this.request(
      "DELETE",
      `/v1/packages/${seg(packageId)}/annotation/episodes/${seg(episode)}/claim`,
      { json: { lease_token: leaseToken }, signal },
    );
  }

  // 保存草稿：原子比较 expected_revision 后递增（§4.2）。v2 可选携带 episode 记录
  // （§11.1）；传 null/undefined 表示保持现有草稿的记录不变。
  saveAnnotationDraft(
    packageId: string,
    episode: number,
    leaseToken: string,
    expectedRevision: number,
    events: AnnotationEvent[],
    optEpisode?: AnnotationEpisodeRecord | null,
    optAiEditReasons?: Readonly<Record<string, string>>,
  ): Promise<AnnotationDraftResult> {
    const json: Record<string, unknown> = {
      lease_token: leaseToken,
      expected_revision: expectedRevision,
      events,
    };
    if (optEpisode !== undefined && optEpisode !== null) json.episode = optEpisode;
    if (optAiEditReasons !== undefined) json.ai_edit_reasons = optAiEditReasons;
    return this.request("PUT", `/v1/packages/${seg(packageId)}/annotation/episodes/${seg(episode)}/draft`, {
      json,
    });
  }

  // 导入的是固定候选 ID，不是浏览器拼出的事件或来源。当前未在工作台开放此操作。
  importAnnotationAiSuggestions(
    packageId: string,
    episode: number,
    leaseToken: string,
    expectedDraftRevision: number,
    taskId: string,
    suggestionIds: readonly string[],
    idempotencyKey: string,
    signal?: AbortSignal,
  ): Promise<AnnotationAiImportResult> {
    return this.request("POST", `/v1/packages/${seg(packageId)}/annotation/episodes/${seg(episode)}/ai-import`, {
      json: {
        lease_token: leaseToken,
        expected_draft_revision: expectedDraftRevision,
        task_id: taskId,
        suggestion_ids: [...suggestionIds],
      },
      idempotencyKey,
      signal,
    });
  }

  // 提交：生成 JSONL Blob 并发布源包新版本（§6）。幂等键按（包, episode, 草稿修订号）
  // 派生，重复提交返回原版本。可选 review 上下文（§5，仅 ADJUST/RELABEL）。
  submitAnnotation(
    packageId: string,
    episode: number,
    leaseToken: string,
    draftRevision: number,
    baseEpisodePublishedVersion: number,
    optIdempotencyKey?: string,
    optReview?: AnnotationReviewContext | null,
  ): Promise<AnnotationSubmitResult> {
    const key = optIdempotencyKey ?? `web-annot-submit-${packageId}-${episode}-${draftRevision}`;
    const json: Record<string, unknown> = {
      lease_token: leaseToken,
      draft_revision: draftRevision,
      base_episode_published_version: baseEpisodePublishedVersion,
    };
    if (optReview !== undefined && optReview !== null) json.review = optReview;
    return this.request("POST", `/v1/packages/${seg(packageId)}/annotation/episodes/${seg(episode)}/submit`, {
      json,
      idempotencyKey: key,
    });
  }

  // 审核记录：不修改事件的决策（§5，ACCEPT/REJECT_DATA/ESCALATE）。
  //
  // - 幂等键由调用方提供，必须沿同一「审核意图」复用；这里不按业务字段拼默认键。
  // - 旧默认键（package+episode+decision+digest）超过服务端 1–128 字符上限，且不含审核人
  //   与一次意图，会把跨审核人、跨意图的调用误判为回放。
  // - 键的生成与复用见 model.ts 的 resolveReviewKey（随机键加指纹复用）。
  recordAnnotationReview(
    packageId: string,
    episode: number,
    leaseToken: string,
    review: AnnotationReviewDecisionRequest,
    strIdempotencyKey: string,
  ): Promise<AnnotationReviewResult> {
    return this.request("POST", `/v1/packages/${seg(packageId)}/annotation/episodes/${seg(episode)}/reviews`, {
      json: { lease_token: leaseToken, ...review },
      idempotencyKey: strIdempotencyKey,
    });
  }

  // 读取某 episode 的审核记录（§5，按 review_seq 升序）。
  listAnnotationReviews(
    packageId: string,
    episode: number,
    optCursor?: string,
  ): Promise<AnnotationReviewPage> {
    const q = optCursor ? `?cursor=${encodeURIComponent(optCursor)}` : "";
    return this.request(
      "GET",
      `/v1/packages/${seg(packageId)}/annotation/episodes/${seg(episode)}/reviews${q}`,
    );
  }

  // 按 episode 列出标注状态（§5，审核队列数据来源，避免逐个 GET episode）。可选 signal：
  // 队列页卸载或切包时中止仍在翻的分页，不再请求后续页。
  listAnnotationEpisodes(
    packageId: string,
    optCursor?: string,
    optLimit?: number,
    signal?: AbortSignal,
  ): Promise<AnnotationEpisodeStatusPage> {
    const q = new URLSearchParams();
    if (optLimit !== undefined) q.set("limit", String(optLimit));
    if (optCursor) q.set("cursor", optCursor);
    const strQuery = q.toString() ? `?${q.toString()}` : "";
    return this.request(
      "GET",
      `/v1/packages/${seg(packageId)}/annotation/episodes${strQuery}`,
      { signal },
    );
  }

  // 轻量索引摘要：只取 episode 元数据，不下载每集帧时间戳。
  // 旧服务端没有该端点时返回 404/405，调用方回退到整包 Blob。
  getAnnotationPreviewSummary(packageId: string, version: number,
                              signal?: AbortSignal): Promise<AnnotationPreviewSummary> {
    return this.request("GET",
      `/v1/packages/${seg(packageId)}/versions/${seg(version)}/annotation/preview`,
      { signal });
  }

  // 单集完整预览元数据（含 frame_timestamps_us）。
  getAnnotationPreviewEpisode(packageId: string, version: number, episode: number,
                              signal?: AbortSignal): Promise<AnnotationPreviewEpisodeResult> {
    return this.request("GET",
      `/v1/packages/${seg(packageId)}/versions/${seg(version)}/annotation/episodes/${seg(episode)}/preview`,
      { signal });
  }

  // 预览索引：浏览器以 Cookie 调用现有 Blob GET 获取（§5），需读权限。
  async getAnnotationPreviewIndex(blobId: string, signal?: AbortSignal): Promise<AnnotationPreviewIndex> {
    const res = await fetch(this.cfg.endpoint + `/v1/blobs/${seg(blobId)}`, {
      method: "GET",
      // 与 request() 同一组绑定头：否则本页读取会跟着会话当前项目跑，出现
      // 「普通接口按 P1 读、裸 fetch 按 P2 读」的错位。
      headers: this.boundHeaders(),
      credentials: "include",
      signal,
    });
    if (!res.ok) {
      if (res.status === 401) this.cfg.onUnauthorized(this.cfg.endpoint);
      throw new SpApiError({
        status: res.status,
        code: "preview_index_error",
        message: `读取预览索引失败（HTTP ${res.status}）`,
      });
    }
    return (await res.json()) as AnnotationPreviewIndex;
  }

  // 预览索引给出的 episode 全集（§3.2）。
  //
  // - 不能用按 episode 状态分页得到的列表：c5 返回的是「预览索引 ∪ 有状态记录」的子集，
  //   索引里有、尚未产生状态记录的 episode 不会出现。
  // - 返回 null 表示索引不可用（准备未 READY、无 index_blob_id、索引里没有 episode）。
  // - 读取失败照常抛出。两种情况调用方都按未确定处理（隐藏证据），不得拿子集顶替。
  async getAnnotationPreviewEpisodeIndexes(
    packageId: string, version: number, signal?: AbortSignal,
  ): Promise<number[] | null> {
    // 状态本身不能缓存：READY→RUNNING 或 index_blob_id 轮换必须立即可见。先读
    // preparation，再按不可变的 index_blob_id 缓存正文，避免把旧索引套到新状态。
    const status = await this.getAnnotationStatus(packageId, version, signal);
    if (status.preparation?.state !== "READY") return null;
    const strBlob = status.preparation.index_blob_id ?? "";
    if (!strBlob) return null;
    // 预览索引属于工作区的来源版本；能力响应给出 source_version 时以它为准，
    // 否则新摘要端点会因路径版本与工作区不一致而 409。
    const nPreviewVersion = status.source_version ?? version;
    const cacheKey = `${this.scopeId}|${packageId}|${version}|${strBlob}`;
    const cached = this.m_previewIndexCache.get(cacheKey);
    if (cached !== undefined && cached.expiresAt > Date.now()) return [...cached.value];
    this.m_previewIndexCache.delete(cacheKey);
    const pending = this.m_previewIndexInflight.get(cacheKey);
    if (pending !== undefined) return pending;
    const pLoad = (async () => {
      let vIndexes: number[] = [];
      try {
        const summary = await this.getAnnotationPreviewSummary(
          packageId, nPreviewVersion, signal);
        vIndexes = mergeEpisodeIndexes([(summary.episodes ?? []).map((e) => e.episode_index)]);
      } catch (errSummary) {
        // 旧服务端没有摘要端点：回退到整包索引 Blob（功能不退化）。
        if (!(errSummary instanceof SpApiError) || ![404, 405].includes(errSummary.status)) {
          throw errSummary;
        }
        const index = await this.getAnnotationPreviewIndex(strBlob, signal);
        vIndexes = mergeEpisodeIndexes([(index.episodes ?? []).map((e) => e.episode_index)]);
      }
      if (vIndexes.length === 0) return null;
      this.m_previewIndexCache.set(cacheKey, { value: vIndexes, expiresAt: Date.now() + 5_000 });
      return [...vIndexes];
    })();
    this.m_previewIndexInflight.set(cacheKey, pLoad);
    try {
      return await pLoad;
    } finally {
      if (this.m_previewIndexInflight.get(cacheKey) === pLoad) {
        this.m_previewIndexInflight.delete(cacheKey);
      }
    }
  }

  // 媒体流地址（<video src>）：Cookie 由浏览器自动附带，URL 不放会话值（§5）。
  // <video src> 的取流无法携带 X-Project-ID 头，因此用 ?project_id= 显式带资源所属项目，
  // 服务端据此做归属与读权限判定，与业务请求同口径。
  annotationMediaUrl(
    previewPackageId: string,
    version: number,
    episode: number,
    cameraKey: string,
    projectId: string,
  ): string {
    return (
      this.cfg.endpoint +
      `/v1/annotation-previews/${seg(previewPackageId)}/versions/${seg(version)}` +
      `/episodes/${seg(episode)}/cameras/${seg(cameraKey)}` +
      `?project_id=${encodeURIComponent(projectId)}`
    );
  }

  // 通用 JSON Blob 读取（QC 索引与报告是普通数据包条目，经 Blob GET 读取，§11.7）。
  async getJsonBlob<T>(blobId: string, signal?: AbortSignal): Promise<T> {
    const res = await fetch(this.cfg.endpoint + `/v1/blobs/${seg(blobId)}`, {
      method: "GET",
      // 同上：Blob 读取也必须绑定本页项目。
      headers: this.boundHeaders(),
      credentials: "include",
      signal,
    });
    if (!res.ok) {
      if (res.status === 401) this.cfg.onUnauthorized(this.cfg.endpoint);
      throw new SpApiError({
        status: res.status,
        code: "blob_read_error",
        message: `读取 Blob 失败（HTTP ${res.status}）`,
      });
    }
    return (await res.json()) as T;
  }

  /**
   * 按字节读取 Blob 原文（审核报告/曲线等需要本地核对 SHA-256/长度的附件）。
   *
   * - 与其它读取同一组绑定头、Cookie 与取消信号：不跟随另一个标签页切换的项目。
   * - `maxBytes` 是**硬上限**：先看 Content-Length，超限直接拒绝、不下载正文；
   *   没有 Content-Length 时按流逐块累积，超限立刻 `cancel()` 断开，
   *   不会先把整段正文收进内存再判断。
   * - 不解析 JSON：摘要必须对原始字节计算，解码再编码会改变字节数。
   *
   * @param blobId 清单里的文件编号。
   * @param opt.maxBytes 允许的最大字节数（必填正安全整数）；不传视为配置错误。
   * @returns 原始字节。
   * @throws SpApiError 非 2xx（401 交给未授权回调）；Error 体积超限或未给上限。
   */
  async getBlobBytes(blobId: string, opt: { signal?: AbortSignal; maxBytes: number }): Promise<ArrayBuffer> {
    const nMax = opt.maxBytes;
    if (!Number.isSafeInteger(nMax) || nMax <= 0) {
      throw new Error("读取文件必须给出正的字节上限");
    }
    // 与 request() 同一条超时/取消链路：半开连接不会把审核页挂住。
    const hSignal = composeRequestSignal(opt.signal, this.cfg.requestTimeoutMs ?? kRequestTimeoutMs);
    const res = await fetch(this.cfg.endpoint + `/v1/blobs/${seg(blobId)}`, {
      method: "GET",
      headers: { ...this.boundHeaders(), Accept: "*/*" },
      credentials: "include",
      signal: hSignal,
    });
    if (!res.ok) {
      if (res.status === 401) this.cfg.onUnauthorized(this.cfg.endpoint);
      throw new SpApiError({
        status: res.status,
        code: res.status === 404 ? "not_found" : "blob_read_error",
        message: `读取文件失败（HTTP ${res.status}）`,
      });
    }
    return readBoundedBody(res, nMax);
  }

  // 找到某源包版本对应的 QC 派生包（整批开发设计 §8.2）。
  // 发现逻辑在 annotation/qcDiscovery.ts：严格三标签加旧无标签回退、按发布时间选最新、
  // 按（端点/项目/用户、源包、版本）缓存与在途合并。这里只翻译结果：
  // - found：返回 { qcPackageId, qcVersion }。
  // - absent：返回 null，表示确定没有 QC 包。
  // - error：抛可重试错误（读取失败或超页预算），调用方保持未确定，不静默当 absent。
  async findQcPackage(sourcePackageId: string, sourceVersion: number,
                      opt: { bRefresh?: boolean; signal?: AbortSignal } = {}): Promise<{
    qcPackageId: string;
    qcVersion: number;
  } | null> {
    const outcome = await discoverQcPackage(this, sourcePackageId, sourceVersion, opt);
    if (outcome.kind === "found") {
      return { qcPackageId: outcome.qcPackageId, qcVersion: outcome.qcVersion };
    }
    if (outcome.kind === "absent") return null;
    throw new SpApiError({ status: 503, code: "qc_discovery_failed", message: outcome.message });
  }

  // 读取 QC 包内的 JSON 条目（index.json / episodes/NNNNNN.json）。
  async readQcEntry<T>(qcPackageId: string, qcVersion: number, strPath: string,
                       signal?: AbortSignal): Promise<T> {
    const info = await this.getVersion(qcPackageId, qcVersion, signal);
    const entry = (info.manifest?.entries ?? []).find((e) => e.path === strPath);
    if (!entry) throw new SpApiError({ status: 404, code: "not_found",
                                       message: `QC 包内缺少 ${strPath}` });
    return this.getJsonBlob<T>(entry.blob_id, signal);
  }

  // 可选条目的读取：包内没有该条目返回 null，其余失败照常抛出。
  //
  // - 条目不存在是「确定没有」，读取失败（网络、5xx、版本不存在、Blob 读不到）是
  //   「不确定」，调用方必须区分。
  // - 不能把任何 404 都当前者：readQcEntry 的 404 也可能来自内部的版本或 Blob 读取失败。
  async readQcEntryOptional<T>(qcPackageId: string, qcVersion: number, strPath: string,
                               signal?: AbortSignal): Promise<T | null> {
    const info = await this.getVersion(qcPackageId, qcVersion, signal);
    const entry = (info.manifest?.entries ?? []).find((e) => e.path === strPath);
    if (!entry) return null;
    return this.getJsonBlob<T>(entry.blob_id, signal);
  }

  // ---- 时间标注：带 Token 的接口在上方；无 Token 时抛出的 SpApiError 由调用方处理 ----
}
