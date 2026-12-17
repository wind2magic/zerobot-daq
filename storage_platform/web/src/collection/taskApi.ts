/**
 * 采集任务管理的客户端调用（docs/collection-task-management-design.md §7）。
 *
 * 为什么单独成文件：这些端点只被「采集任务」这一个按路由加载的页面使用。放在 ApiClient
 * 里会让首屏入口 chunk 承担它的体积（P1-10 / scripts/check_bundle_budget.py），
 * 而进入频次低的页面没有必要付出这个代价。ApiClient 只保留一个 `send` 转发口，
 * 凭据、CSRF、项目绑定与超时仍由它统一处理。
 *
 * 约定：
 * - 任务身份是平台不透明 ID（可含任意非 `/`、非空白字符），路径段统一编码；
 *   不套 32 位十六进制校验（那是主动学习计划编号的形状）。
 * - 除新建外每个 POST 都要求 `expected_state_version`，并发改动由服务端 409 判定；
 *   页面回读后由人重新决定，不在这里重放。
 * - 交接签发要求 `expected_state_version`；回流登记**故意不带**状态版本，因为回执
 *   可以迟到，平台按清单与逐项证据判定。
 * - 所有 POST 带 Idempotency-Key；键由调用方按意图复用（collection/model.ts 的 intentKey）。
 */

import type { RequestOptions } from "../api/client";
import type { CollectionTaskPageResult } from "../api/collectionTasks";
import type { CollectionTaskCapability } from "./model";
import type { ReturnArtifact } from "./handover";
import {
  isAttributionRecordId, isExactOrderRef, isExactTaskRef,
  type AttributionCorrectionInput, type RecordDifferenceInput,
} from "./attribution";
import type { CancelConfirmInput, CancelRequestInput, OrderReviseInput } from "./orderLifecycle";
import type { PlanFeedbackInput } from "./planFeedback";
import type { RevisionActionInput, RevisionWriteInput } from "./revisions";
import { isTransferId } from "./transferId";

/** 写入动作：新建不指向具体任务，其余对应 `POST /v1/collection-tasks/{id}/<动作>`。 */
export type CollectionTaskAction =
  | "create" | "confirm" | "orders" | "episodes" | "refresh" | "dispositions" | "close" | "reopen"
  | "pending-acceptance" | "resume" | "cancel";

const kTaskActions: readonly CollectionTaskAction[] =
  ["confirm", "orders", "episodes", "refresh", "dispositions", "close", "reopen",
    "pending-acceptance", "resume", "cancel"];

/** 待验收/返回进行中/取消任务的请求体：状态版本 + 人工理由。 */
export interface TaskLifecycleInput {
  expected_state_version: number;
  reason: string;
}

/** 签发外发交接的请求体（`POST /v1/collection-tasks/{id}/handovers`）。 */
export interface IssueHandoverInput {
  expected_state_version: number;
  execution_order_id: string;
  transfer_id: string;
}

/** 登记返回包的请求体（`POST /v1/collection-tasks/{id}/returns`）；故意没有状态版本。 */
export interface ImportReturnInput {
  artifact: ReturnArtifact;
}

export interface TransferPage {
  items: { transfer_id: string; status?: string }[];
  next_cursor: string | null;
}

/**
 * 采集任务身份：32 位小写十六进制。
 *
 * 与后端 `validateId()` / `ctIsTaskId()`（`isHexLower(value, 32)`）一致；服务端从
 * 任务编号算出的也是 32 位十六进制。前端提前挡住其它形状，不发必然 400 的请求。
 *
 * @param v 待校验的身份。
 * @returns true 表示可作为路径段使用。
 */
export function isCollectionTaskId(v: string): boolean {
  return /^[a-f0-9]{32}$/.test(v);
}

/**
 * 本适配器实际用到的客户端能力：只转发请求。
 *
 * 用结构化类型而不是 ApiClient：页面传入真实客户端（其 `send` 已公开），测试可直接传
 * 一个最小假实现；也避免在采集任务分包里引入整个客户端的类型依赖。
 */
export type RequestSender = {
  send<T>(strMethod: string, strPath: string, jsOptions?: RequestOptions): Promise<T>;
};

/**
 * 采集任务端点集合。
 *
 * Props 要点：
 * - `api` 必须已绑定当前项目与用户；换项目即由页面重建（旧实例的迟到响应不得写回）。
 * - 只调用公开的 `send`，凭据、CSRF、项目绑定与超时仍由客户端统一处理。
 */
export class CollectionTaskApi {
  constructor(private readonly api: RequestSender) {}

  capability(signal?: AbortSignal): Promise<CollectionTaskCapability> {
    return this.api.send("GET", "/v1/collection-tasks/capability", { signal });
  }

  list(jsQ: { limit?: number; cursor?: string; signal?: AbortSignal } = {}): Promise<CollectionTaskPageResult<unknown>> {
    const query = new URLSearchParams();
    if (jsQ.limit !== undefined) query.set("limit", String(jsQ.limit));
    if (jsQ.cursor) query.set("cursor", jsQ.cursor);
    const strQs = query.toString();
    return this.api.send("GET", `/v1/collection-tasks${strQs ? `?${strQs}` : ""}`, { signal: jsQ.signal });
  }

  get(strTaskId: string, signal?: AbortSignal): Promise<unknown>;
  get(strTaskId: string, nRevision: number, signal?: AbortSignal): Promise<unknown>;
  get(strTaskId: string, optRevisionOrSignal?: number | AbortSignal, signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    let nRevision: number | undefined;
    let optSignal: AbortSignal | undefined;
    if (typeof optRevisionOrSignal === "number") {
      nRevision = optRevisionOrSignal;
      optSignal = signal;
    } else {
      optSignal = optRevisionOrSignal;
    }
    if (nRevision !== undefined &&
        (!Number.isSafeInteger(nRevision) || nRevision < 1)) {
      return Promise.reject(new TypeError("revision 必须是正整数"));
    }
    const strQuery = nRevision === undefined
      ? ""
      : `?${new URLSearchParams({ revision: String(nRevision) }).toString()}`;
    return this.api.send("GET",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}${strQuery}`, { signal: optSignal });
  }

  /** `GET /v1/collection-tasks/{id}/revisions`：活动版本与全部修订单。 */
  listRevisions(strTaskId: string, signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    return this.api.send("GET",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/revisions`, { signal });
  }

  /**
   * 起草新修订（`POST .../revisions`）。
   *
   * 只发送实际填写的字段子集；`target_count` 等数量不会被客户端从旧版复制。
   */
  createRevision(strTaskId: string, jsBody: RevisionWriteInput, strKey: string,
                 signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (!Number.isSafeInteger(jsBody.expected_state_version) || jsBody.expected_state_version < 1) {
      return Promise.reject(new TypeError("expected_state_version 必须是正整数"));
    }
    if (jsBody.reason.trim() === "") return Promise.reject(new TypeError("修订原因必填"));
    if (jsBody.target_count !== undefined &&
        (!Number.isSafeInteger(jsBody.target_count) || jsBody.target_count < 1)) {
      return Promise.reject(new TypeError("target_count 必须是正整数"));
    }
    return this.api.send("POST",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/revisions`,
      { json: jsBody, idempotencyKey: strKey, signal });
  }

  /** 激活草稿修订（`POST .../revisions/{n}/activate`）。 */
  activateRevision(strTaskId: string, nRevision: number, jsBody: RevisionActionInput,
                   strKey: string, signal?: AbortSignal): Promise<unknown> {
    return this.revisionAction(strTaskId, nRevision, "activate", jsBody, strKey, signal);
  }

  /** 丢弃草稿修订（`POST .../revisions/{n}/discard`）。 */
  discardRevision(strTaskId: string, nRevision: number, jsBody: RevisionActionInput,
                  strKey: string, signal?: AbortSignal): Promise<unknown> {
    return this.revisionAction(strTaskId, nRevision, "discard", jsBody, strKey, signal);
  }

  private revisionAction(strTaskId: string, nRevision: number,
                         strAction: "activate" | "discard", jsBody: RevisionActionInput,
                         strKey: string, signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (!Number.isSafeInteger(nRevision) || nRevision < 1) {
      return Promise.reject(new TypeError("revision 必须是正整数"));
    }
    if (!Number.isSafeInteger(jsBody.expected_state_version) || jsBody.expected_state_version < 1) {
      return Promise.reject(new TypeError("expected_state_version 必须是正整数"));
    }
    if (jsBody.reason.trim() === "") return Promise.reject(new TypeError("处置原因必填"));
    return this.api.send("POST",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/revisions/${nRevision}/${strAction}`,
      { json: jsBody, idempotencyKey: strKey, signal });
  }

  /**
   * 导出历史结项证据（`GET .../closures/{closure_id}/export`）。
   *
   * 只读；返回的 JSON 由调用方原样下载，不改变任务状态，也不表示设备停止。
   */
  exportClosure(strTaskId: string, strClosureId: string, signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (!/^[a-f0-9]{32}$/.test(strClosureId)) return Promise.reject(new TypeError("无效的 closure_id"));
    return this.api.send("GET",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/closures/${encodeURIComponent(strClosureId)}/export`,
      { signal });
  }

  // ---- 执行单替换与取消生命周期（Phase 2B） ----

  private orderPath(strTaskId: string, strOrderId: string): string | null {
    if (!isCollectionTaskId(strTaskId)) return null;
    if (!/^[a-f0-9]{32}$/.test(strOrderId)) return null;
    return `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/orders/${encodeURIComponent(strOrderId)}`;
  }

  /** `GET .../orders/{order_id}/revisions`：替换链与取消状态。 */
  listOrderRevisions(strTaskId: string, strOrderId: string, signal?: AbortSignal): Promise<unknown> {
    const strPath = this.orderPath(strTaskId, strOrderId);
    if (strPath === null) return Promise.reject(new TypeError("无效的采集任务或执行单编号"));
    return this.api.send("GET", `${strPath}/revisions`, { signal });
  }

  /**
   * 替换执行单（`POST .../orders/{order_id}/revisions`）。
   *
   * 旧执行单身份只走路径；正文携带旧固定引用与实际新字段，服务端生成新执行单。
   */
  reviseOrder(strTaskId: string, strOrderId: string, jsBody: OrderReviseInput,
              strKey: string, signal?: AbortSignal): Promise<unknown> {
    const strPath = this.orderPath(strTaskId, strOrderId);
    if (strPath === null) return Promise.reject(new TypeError("无效的采集任务或执行单编号"));
    if (!Number.isSafeInteger(jsBody.expected_state_version) || jsBody.expected_state_version < 1) {
      return Promise.reject(new TypeError("expected_state_version 必须是正整数"));
    }
    if (jsBody.execution_order_ref === null || typeof jsBody.execution_order_ref !== "object") {
      return Promise.reject(new TypeError("缺少旧执行单固定引用"));
    }
    if (jsBody.operator_id.trim() === "" || jsBody.robot_id.trim() === "") {
      return Promise.reject(new TypeError("缺少操作员或机器人"));
    }
    if (!Number.isSafeInteger(jsBody.allocated_count) || jsBody.allocated_count < 1) {
      return Promise.reject(new TypeError("allocated_count 必须是正整数"));
    }
    if (jsBody.reason.trim() === "") return Promise.reject(new TypeError("替换原因必填"));
    return this.api.send("POST", `${strPath}/revisions`,
      { json: jsBody, idempotencyKey: strKey, signal });
  }

  /** 请求取消执行单（`POST .../orders/{order_id}/cancel-request`）。 */
  requestOrderCancel(strTaskId: string, strOrderId: string, jsBody: CancelRequestInput,
                     strKey: string, signal?: AbortSignal): Promise<unknown> {
    const strPath = this.orderPath(strTaskId, strOrderId);
    if (strPath === null) return Promise.reject(new TypeError("无效的采集任务或执行单编号"));
    if (!Number.isSafeInteger(jsBody.expected_state_version) || jsBody.expected_state_version < 1) {
      return Promise.reject(new TypeError("expected_state_version 必须是正整数"));
    }
    if (jsBody.execution_order_ref === null || typeof jsBody.execution_order_ref !== "object") {
      return Promise.reject(new TypeError("缺少执行单固定引用"));
    }
    if (!isTransferId(jsBody.request_id)) return Promise.reject(new TypeError("无效的 request_id"));
    if (jsBody.reason.trim() === "") return Promise.reject(new TypeError("取消原因必填"));
    return this.api.send("POST", `${strPath}/cancel-request`,
      { json: jsBody, idempotencyKey: strKey, signal });
  }

  /**
   * 确认取消（`POST .../orders/{order_id}/cancel-confirm`）。
   *
   * 必须引用同一取消请求的真实 `cancel_received` 回执；服务端会核对事件已持久化。
   */
  confirmOrderCancel(strTaskId: string, strOrderId: string, jsBody: CancelConfirmInput,
                     strKey: string, signal?: AbortSignal): Promise<unknown> {
    const strPath = this.orderPath(strTaskId, strOrderId);
    if (strPath === null) return Promise.reject(new TypeError("无效的采集任务或执行单编号"));
    if (!Number.isSafeInteger(jsBody.expected_state_version) || jsBody.expected_state_version < 1) {
      return Promise.reject(new TypeError("expected_state_version 必须是正整数"));
    }
    if (jsBody.execution_order_ref === null || typeof jsBody.execution_order_ref !== "object") {
      return Promise.reject(new TypeError("缺少执行单固定引用"));
    }
    if (!isTransferId(jsBody.request_id)) return Promise.reject(new TypeError("无效的 request_id"));
    if (jsBody.cancel_record_id.trim() === "") return Promise.reject(new TypeError("取消回执 record_id 必填"));
    if (jsBody.producer.component.trim() === "" || jsBody.producer.version.trim() === "") {
      return Promise.reject(new TypeError("缺少 producer 组件或版本"));
    }
    if (jsBody.occurred_at.trim() === "") return Promise.reject(new TypeError("occurred_at 必填"));
    if (jsBody.reason.trim() === "") return Promise.reject(new TypeError("取消确认原因必填"));
    return this.api.send("POST", `${strPath}/cancel-confirm`,
      { json: jsBody, idempotencyKey: strKey, signal });
  }

  // ---- 结项闭包的计划反馈（Phase 3） ----

  private closurePath(strTaskId: string, strClosureId: string): string | null {
    if (!isCollectionTaskId(strTaskId)) return null;
    if (!/^[a-f0-9]{32}$/.test(strClosureId)) return null;
    return `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/closures/${encodeURIComponent(strClosureId)}`;
  }

  private static validBatchId(strBatchId: string): boolean {
    if (strBatchId.trim() === "" || strBatchId.length > 128) return false;
    for (let i = 0; i < strBatchId.length; i += 1) {
      const nCode = strBatchId.charCodeAt(i);
      if (nCode < 0x20 || nCode === 0x7f) return false;
    }
    return true;
  }

  /** `GET .../plan-feedback/template?batch_id=...`：冻结的 AL JSON 与计划引用。 */
  getPlanFeedbackTemplate(strTaskId: string, strClosureId: string, strBatchId: string,
                          signal?: AbortSignal): Promise<unknown> {
    const strPath = this.closurePath(strTaskId, strClosureId);
    if (strPath === null) return Promise.reject(new TypeError("无效的采集任务或结项编号"));
    if (!CollectionTaskApi.validBatchId(strBatchId)) return Promise.reject(new TypeError("无效的 batch_id"));
    const strQuery = new URLSearchParams({ batch_id: strBatchId }).toString();
    return this.api.send("GET", `${strPath}/plan-feedback/template?${strQuery}`, { signal });
  }

  /** `GET .../plan-feedback?batch_id=...`：已登记反馈回执。 */
  getPlanFeedbackReceipt(strTaskId: string, strClosureId: string, strBatchId: string,
                         signal?: AbortSignal): Promise<unknown> {
    const strPath = this.closurePath(strTaskId, strClosureId);
    if (strPath === null) return Promise.reject(new TypeError("无效的采集任务或结项编号"));
    if (!CollectionTaskApi.validBatchId(strBatchId)) return Promise.reject(new TypeError("无效的 batch_id"));
    const strQuery = new URLSearchParams({ batch_id: strBatchId }).toString();
    return this.api.send("GET", `${strPath}/plan-feedback?${strQuery}`, { signal });
  }

  /**
   * `POST .../plan-feedback`：提交已发布反馈包的固定引用。
   *
   * 结项闭包不可变，故意不发送 expected_state_version；仍使用幂等键防止超时重放。
   */
  submitPlanFeedback(strTaskId: string, strClosureId: string, jsBody: PlanFeedbackInput,
                     strKey: string, signal?: AbortSignal): Promise<unknown> {
    const strPath = this.closurePath(strTaskId, strClosureId);
    if (strPath === null) return Promise.reject(new TypeError("无效的采集任务或结项编号"));
    if (!CollectionTaskApi.validBatchId(jsBody.batch_id)) return Promise.reject(new TypeError("无效的 batch_id"));
    if (jsBody.artifact === null || typeof jsBody.artifact !== "object") {
      return Promise.reject(new TypeError("缺少反馈文件固定引用"));
    }
    if (jsBody.reason.trim() === "") return Promise.reject(new TypeError("反馈原因必填"));
    return this.api.send("POST", `${strPath}/plan-feedback`,
      { json: jsBody, idempotencyKey: strKey, signal });
  }

  // ---- 归属差异审计（Phase 4） ----

  /**
   * `GET /v1/collection-tasks/{id}/assignment-differences`。
   *
   * 分页必须显式携带上一页 authoritative watermark；组件在 stale 时重读第一页。
   */
  listAssignmentDifferences(
    strTaskId: string,
    jsQ: { limit?: number; cursor?: string; expectedWatermark?: string; signal?: AbortSignal } = {},
  ): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (jsQ.limit !== undefined &&
        (!Number.isSafeInteger(jsQ.limit) || jsQ.limit < 1 || jsQ.limit > 200)) {
      return Promise.reject(new TypeError("limit 必须是 1..200"));
    }
    const query = new URLSearchParams();
    if (jsQ.limit !== undefined) query.set("limit", String(jsQ.limit));
    if (jsQ.cursor !== undefined && jsQ.cursor !== "") query.set("cursor", jsQ.cursor);
    if (jsQ.expectedWatermark !== undefined && jsQ.expectedWatermark !== "") {
      query.set("expected_watermark", jsQ.expectedWatermark);
    }
    const strQs = query.toString();
    return this.api.send("GET",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/assignment-differences${strQs ? `?${strQs}` : ""}`,
      { signal: jsQ.signal });
  }

  /**
   * `POST .../assignment-differences`：只记录 hold / no_credit 审计。
   *
   * resolve 以及“撤销既有 resolved 覆盖”的 hold/no_credit 必须走
   * `recordAttributionCorrection`。本方法不发送 resolved/credit 引用。
   */
  recordAssignmentDifference(strTaskId: string, jsBody: RecordDifferenceInput,
                             strKey: string, signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (!Number.isSafeInteger(jsBody.expected_state_version) || jsBody.expected_state_version < 1) {
      return Promise.reject(new TypeError("expected_state_version 必须是正整数"));
    }
    if (!isAttributionRecordId(jsBody.record_id)) {
      return Promise.reject(new TypeError("record_id 形状无效"));
    }
    if (jsBody.supersedes_record_id !== undefined) {
      if (!isAttributionRecordId(jsBody.supersedes_record_id)) {
        return Promise.reject(new TypeError("supersedes_record_id 形状无效"));
      }
      if (jsBody.supersedes_record_id === jsBody.record_id) {
        return Promise.reject(new TypeError("supersedes_record_id 不能等于 record_id"));
      }
    }
    if (jsBody.review.decision !== "hold" && jsBody.review.decision !== "no_credit") {
      return Promise.reject(new TypeError("审计端点只接受 hold / no_credit"));
    }
    if (jsBody.review.reason.trim() === "") return Promise.reject(new TypeError("评审原因必填"));
    return this.api.send("POST",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/assignment-differences`,
      { json: jsBody, idempotencyKey: strKey, signal });
  }

  /**
   * `POST .../attribution-corrections`：resolve 或撤销既有 resolved 覆盖。
   *
   * resolve 三枚固定引用全部必填：resolved 为原始执行任务/执行单，credit 为当前
   * 生效修订；不接受任意 later/same 修订选择。hold/no_credit 必须显式给出
   * `supersedes_record_id`（最新 resolved 覆盖记录），以便服务端撤销投影。
   */
  recordAttributionCorrection(strTaskId: string, jsBody: AttributionCorrectionInput,
                               strKey: string, signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (!Number.isSafeInteger(jsBody.expected_state_version) || jsBody.expected_state_version < 1) {
      return Promise.reject(new TypeError("expected_state_version 必须是正整数"));
    }
    if (!isAttributionRecordId(jsBody.record_id)) {
      return Promise.reject(new TypeError("record_id 形状无效"));
    }
    if (jsBody.supersedes_record_id !== undefined) {
      if (!isAttributionRecordId(jsBody.supersedes_record_id)) {
        return Promise.reject(new TypeError("supersedes_record_id 形状无效"));
      }
      if (jsBody.supersedes_record_id === jsBody.record_id) {
        return Promise.reject(new TypeError("supersedes_record_id 不能等于 record_id"));
      }
    }
    if (jsBody.review.decision === "resolve") {
      if (jsBody.review.reason.trim() === "") return Promise.reject(new TypeError("评审原因必填"));
      if (!isExactTaskRef(jsBody.review.resolved_task_ref)) {
        return Promise.reject(new TypeError("resolve 必须给出原始执行任务固定引用"));
      }
      if (!isExactOrderRef(jsBody.review.resolved_order_ref)) {
        return Promise.reject(new TypeError("resolve 必须给出原始执行单固定引用"));
      }
      if (!isExactTaskRef(jsBody.review.credit_task_ref)) {
        return Promise.reject(new TypeError("resolve 必须给出当前生效修订固定引用"));
      }
      if (jsBody.review.resolved_task_ref.collection_task_id !== strTaskId ||
          jsBody.review.credit_task_ref.collection_task_id !== strTaskId) {
        return Promise.reject(new TypeError("resolve/credit 引用必须属于当前任务"));
      }
    } else if (jsBody.review.decision === "hold" || jsBody.review.decision === "no_credit") {
      if (jsBody.review.reason.trim() === "") return Promise.reject(new TypeError("评审原因必填"));
      if (jsBody.supersedes_record_id === undefined) {
        return Promise.reject(new TypeError("纠正端点撤销 resolved 覆盖时必须给出 supersedes_record_id"));
      }
    } else {
      return Promise.reject(new TypeError("评审决定只支持 resolve / hold / no_credit"));
    }
    return this.api.send("POST",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/attribution-corrections`,
      { json: jsBody, idempotencyKey: strKey, signal });
  }

  /**
   * 签发或重读外发交接。
   *
   * 同一 `transfer_id` 的重试由服务端幂等返回同一响应；调用方仍需复用同一幂等键，
   * 避免网络失败时在服务端留下两个不同的意图。
   *
   * @param strTaskId 采集任务编号。
   * @param jsBody `expected_state_version` + 执行单 + 用户管理的 transfer_id。
   * @param strKey 幂等键。
   * @param signal 取消信号。
   * @returns 服务端 `{transfer_id, manifest, files}` 响应。
   */
  issueHandover(strTaskId: string, jsBody: IssueHandoverInput, strKey: string,
                signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (!Number.isSafeInteger(jsBody.expected_state_version) || jsBody.expected_state_version < 1) {
      return Promise.reject(new TypeError("expected_state_version 必须是正整数"));
    }
    if (jsBody.execution_order_id.trim() === "") return Promise.reject(new TypeError("缺少执行单编号"));
    if (!isTransferId(jsBody.transfer_id)) return Promise.reject(new TypeError("无效的 transfer_id"));
    return this.api.send("POST", `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/handovers`,
      { json: jsBody, idempotencyKey: strKey, signal });
  }

  listTransfers(strTaskId: string, strKind: "handovers" | "returns",
                cursor?: string, signal?: AbortSignal): Promise<TransferPage> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    const strQuery = cursor ? `?${new URLSearchParams({ cursor })}` : "";
    return this.api.send(
      "GET",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/${strKind}${strQuery}`,
      { signal },
    );
  }

  /**
   * 读取已签发的外发交接（只读；只读用户也可按 transfer_id 检索）。
   *
   * @param strTaskId 采集任务编号。
   * @param strTransferId 交接身份。
   * @param signal 取消信号。
   * @returns 服务端 `{transfer_id, manifest, files}` 响应。
   */
  getHandover(strTaskId: string, strTransferId: string, signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (!isTransferId(strTransferId)) return Promise.reject(new TypeError("无效的 transfer_id"));
    return this.api.send("GET",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/handovers/${encodeURIComponent(strTransferId)}`,
      { signal });
  }

  /**
   * 登记返回包（固定引用五项）。
   *
   * 故意不发送 `expected_state_version`：回执允许在任务/执行单处置之后迟到，
   * 平台按清单与逐项证据给出接收结论。
   *
   * @param strTaskId 采集任务编号。
   * @param jsBody 只含 `artifact` 固定引用。
   * @param strKey 幂等键。
   * @param signal 取消信号。
   * @returns 逐项回执。
   */
  importReturn(strTaskId: string, jsBody: ImportReturnInput, strKey: string,
               signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (jsBody.artifact === null || typeof jsBody.artifact !== "object") {
      return Promise.reject(new TypeError("缺少返回包固定引用"));
    }
    return this.api.send("POST", `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/returns`,
      { json: { artifact: jsBody.artifact }, idempotencyKey: strKey, signal });
  }

  /**
   * 读取已登记的返回回执（只读）。
   *
   * @param strTaskId 采集任务编号。
   * @param strTransferId 返回包 transfer_id。
   * @param signal 取消信号。
   * @returns 逐项回执。
   */
  getReturn(strTaskId: string, strTransferId: string, signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (!isTransferId(strTransferId)) return Promise.reject(new TypeError("无效的 transfer_id"));
    return this.api.send("GET",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/returns/${encodeURIComponent(strTransferId)}`,
      { signal });
  }

  // ---- 待验收生命周期（P1） ----

  private lifecycle(strTaskId: string, strAction: "pending-acceptance" | "resume" | "cancel",
                    jsBody: TaskLifecycleInput, strKey: string,
                    signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (!Number.isSafeInteger(jsBody.expected_state_version) || jsBody.expected_state_version < 1) {
      return Promise.reject(new TypeError("expected_state_version 必须是正整数"));
    }
    if (jsBody.reason.trim() === "") return Promise.reject(new TypeError("动作原因必填"));
    return this.api.send("POST",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/${strAction}`,
      { json: jsBody, idempotencyKey: strKey, signal });
  }

  /** 登记本轮现场工作结束（`POST .../pending-acceptance`）。 */
  beginAcceptance(strTaskId: string, jsBody: TaskLifecycleInput, strKey: string,
                  signal?: AbortSignal): Promise<unknown> {
    return this.lifecycle(strTaskId, "pending-acceptance", jsBody, strKey, signal);
  }

  /** 从待验收返回到进行中（`POST .../resume`）。 */
  resumeTask(strTaskId: string, jsBody: TaskLifecycleInput, strKey: string,
             signal?: AbortSignal): Promise<unknown> {
    return this.lifecycle(strTaskId, "resume", jsBody, strKey, signal);
  }

  /** 取消任务，保留历史交付与计数（`POST .../cancel`）。 */
  cancelTask(strTaskId: string, jsBody: TaskLifecycleInput, strKey: string,
             signal?: AbortSignal): Promise<unknown> {
    return this.lifecycle(strTaskId, "cancel", jsBody, strKey, signal);
  }

  /**
   * 导出当前观察证据（`GET .../observation/export?expected_state_version=N`）。
   *
   * 只读，不推进任务状态；服务端返回固定 `schema_version=1`、`kind="observation"`，
   * 页面原样下载，不在客户端拼装或补充统计。
   */
  exportObservation(strTaskId: string, nExpectedStateVersion: number,
                    signal?: AbortSignal): Promise<unknown> {
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (!Number.isSafeInteger(nExpectedStateVersion) || nExpectedStateVersion < 1) {
      return Promise.reject(new TypeError("expected_state_version 必须是正整数"));
    }
    const strQuery = new URLSearchParams({
      expected_state_version: String(nExpectedStateVersion),
    }).toString();
    return this.api.send("GET",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/observation/export?${strQuery}`,
      { signal });
  }

  /**
   * 发送写入。
   *
   * @param strTaskId 任务编号；新建传 null。
   * @param strAction 动作名。
   * @param jsBody 请求体（含 expected_state_version，新建除外）。
   * @param strKey 幂等键（由调用方按意图复用）。
   * @param signal 取消信号。
   * @returns 服务端响应。
   */
  write(strTaskId: string | null, strAction: CollectionTaskAction, jsBody: unknown,
        strKey: string, signal?: AbortSignal): Promise<unknown> {
    if (strTaskId === null) {
      if (strAction !== "create") return Promise.reject(new TypeError("只有新建可以不指向任务"));
      return this.api.send("POST", "/v1/collection-tasks", { json: jsBody, idempotencyKey: strKey, signal });
    }
    if (!isCollectionTaskId(strTaskId)) return Promise.reject(new TypeError("无效的采集任务编号"));
    if (!kTaskActions.includes(strAction)) return Promise.reject(new TypeError("无效的采集任务动作"));
    return this.api.send("POST",
      `/v1/collection-tasks/${encodeURIComponent(strTaskId)}/${strAction}`,
      { json: jsBody, idempotencyKey: strKey, signal });
  }
}

/**
 * 探测采集任务能力（侧栏闸门用）。
 *
 * - 主能力、交接、修订、执行单生命周期、计划来源、计划反馈、归属审计、待验收生命周期、
 *   待补引用重试或观察导出任一显式为 `true` 即可进入页面；后几者独立于 `enabled`，
 *   只开启其一时仍要能检索已有记录。
 * - 读取失败（旧端点 404/405、网络或权限错误）返回 false，不抛错：
 *   侧栏不应为一次探测失败弹出错误，也不应猜测可用性。
 *
 * @param api 已绑定当前项目与用户的客户端。
 * @param signal 取消信号（切项目/卸载时中止）。
 * @returns 是否展示采集任务入口。
 */
export async function probeCapability(api: RequestSender, signal?: AbortSignal): Promise<boolean> {
  try {
    const jsCap = await new CollectionTaskApi(api).capability(signal);
    return jsCap?.enabled === true || jsCap?.handover_enabled === true ||
      jsCap?.revisions_enabled === true || jsCap?.order_lifecycle_enabled === true ||
      jsCap?.plan_source_enabled === true || jsCap?.plan_feedback_enabled === true ||
      jsCap?.attribution_enabled === true || jsCap?.task_lifecycle_enabled === true ||
      jsCap?.pending_returns_enabled === true || jsCap?.observation_export_enabled === true;
  } catch {
    return false;
  }
}
