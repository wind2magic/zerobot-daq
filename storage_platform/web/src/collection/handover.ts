/**
 * 离线交接与批次回流的纯逻辑（docs/collection-task-management-design.md §6.1/§8）。
 *
 * 只放**不依赖 React/DOM** 的部分，供页面 `HandoverSection.tsx` 与 node 契约测试共用：
 * - 外发交接响应的读取与下载信封；
 * - `transfer_id` / 返回包固定引用的校验（与网关同一形状）；
 * - 逐 episode 回执与执行方报告事实的展示归并（缺失字段按未知处理，不猜）。
 *
 * 边界（与设计一致，页面必须据此措辞）：
 * - 平台下发的是**要求与交接事实**；「已交接 / 已接收」只说明文件到过手，不是机器当前状态，
 *   也不说明已经开采或验收合格。
 * - 返回清单由交接方导入；回执把**逐条结论**与**执行方报告的事实**分开记录，
 *   两者都不由页面本地判定，也不改写平台的合格计数。
 * - 外发/返回文件不包含任何账号令牌、Cookie 或服务端路径。
 * - 下载时原样透传服务端 `{transfer_id, manifest, files}`；**不重新生成**
 *   manifest.json 或 checksums.sha256——它们本身就是 `files` 里的精确文本。
 */

import { type FixedArtifact, byteLength, kMaxTextBytes, num, obj, text } from "./model";
import { isTransferId } from "./transferId";

export { defaultTransferId, isTransferId, reuseOrNewTransferId } from "./transferId";

/** 返回包固定引用：与登记 episode 的五项同形（§6.2），是返回清单的定位与校验依据。 */
export type ReturnArtifact = FixedArtifact;

/**
 * 从一个对象读取返回包固定引用；字段不齐或形状不对返回 null。
 *
 * 只取五项，不读取/改写其它字段。供回执解析与重试复用同一个 pin。
 */
export function readReturnArtifact(v: unknown): ReturnArtifact | null {
  const js = obj(v);
  const strPackage = text(js.package_id);
  const nVersion = num(js.version);
  const strManifest = text(js.manifest_digest);
  const strPath = text(js.path);
  const strSha = text(js.sha256);
  if (!/^[a-f0-9]{32}$/.test(strPackage)) return null;
  if (nVersion === null || !Number.isInteger(nVersion) || nVersion < 1) return null;
  if (!/^[0-9a-f]{64}$/.test(strManifest)) return null;
  if (strPath === "" || byteLength(strPath) > kMaxTextBytes) return null;
  if (!/^[0-9a-f]{64}$/.test(strSha)) return null;
  return { package_id: strPackage, version: nVersion, manifest_digest: strManifest, path: strPath, sha256: strSha };
}

/**
 * 解析「返回包」输入：接受固定引用对象，或外壳 `{artifact: {...}}`。
 *
 * 只取 `{package_id, version, manifest_digest, path, sha256}`；其余字段（episodes、
 * files、报告事实…）全部忽略——服务端只按这五项核对，页面也不在这里宣称任何逐条结论。
 *
 * @param strRaw 文本框原文。
 * @returns `value` 或可读的 `error`，两者恰有一个。
 */
export function parseReturnArtifact(strRaw: string): { value?: ReturnArtifact; error?: string } {
  let parsed: unknown;
  try {
    parsed = JSON.parse(strRaw);
  } catch {
    return { error: "不是合法 JSON。" };
  }
  const jsOuter = obj(parsed);
  const jsWrapped = obj(jsOuter.artifact);
  const jsPick = Object.keys(jsWrapped).length > 0 ? jsWrapped : jsOuter;
  const value = readReturnArtifact(jsPick);
  if (value !== null) return { value };
  // 用逐字段原因保留原有可照做的提示，而不是只回一句「无效」。
  const strPackage = text(jsPick.package_id);
  const nVersion = num(jsPick.version);
  const strManifest = text(jsPick.manifest_digest);
  const strPath = text(jsPick.path);
  const strSha = text(jsPick.sha256);
  if (!/^[a-f0-9]{32}$/.test(strPackage)) return { error: "package_id 必须是 32 位小写十六进制。" };
  if (nVersion === null || !Number.isInteger(nVersion) || nVersion < 1) return { error: "version 必须是正整数。" };
  if (!/^[0-9a-f]{64}$/.test(strManifest)) return { error: "manifest_digest 必须是 64 位小写十六进制。" };
  if (strPath === "" || byteLength(strPath) > kMaxTextBytes) return { error: "path 不能为空且不能超长。" };
  if (!/^[0-9a-f]{64}$/.test(strSha)) return { error: "sha256 必须是 64 位小写十六进制。" };
  return { error: "固定引用不完整。" };
}

// ---- 服务端响应的读取（字段可能缺失，绝不抛错） ----

/** 服务端下发/回读的交接：只有 manifest 与 files 是固定内容，其余是说明。 */
export interface HandoverRecord {
  transfer_id: string;
  manifest: unknown;
  /** 本交付相对路径 → 精确 UTF-8 文本；按路径逐字节写盘后即为清单所列文件。 */
  files: Record<string, string>;
  manifest_sha256?: string;
  execution_order_id?: string;
  status?: string;
  created_at?: string;
  created_by?: string;
}

/** 逐 episode 的回执条目：结论码由服务端给出，页面不自行推断。 */
export interface ReturnReceiptItem {
  episode_id: string;
  /** accepted / already_received / pending_reference / rejected / conflict …（未知码原样显示）。 */
  status: string;
  code: string;
  path: string;
  sha256: string;
  message: string;
  /** 服务端返回的不可变固定引用；缺省 null，页面不自行拼装。 */
  artifact: ReturnArtifact | null;
  /** 待补引用时缺失的依赖码；空串表示服务端未给出。 */
  missingDependency: string;
}

/** 执行方报告的事实：独立于平台结论，只照原文展示。 */
export interface ReturnExecutionEvent {
  episode_id: string;
  /** event_type（received / started / reported_done / cancel_received …）。 */
  kind: string;
  at: string;
  /** 事件本身的接收结论；缺失时为空，不猜成已接收。 */
  status: string;
  code: string;
  recordId: string;
  eventSeq: string;
  operatorId: string;
  robotId: string;
  producer: string;
  /** 上报组件与版本分开保留；取消确认请求体需要这两项，不能用拼接字符串拆。 */
  producerComponent: string;
  producerVersion: string;
  /** 仅 v2 `cancel_received` 事件带；旧回执缺失时不能用于取消确认。 */
  cancelRequestId: string;
  note: string;
}

/** 返回回执：批次判定的稳定身份 + 逐项结果 + 执行方报告事实。 */
export interface ReturnReceipt {
  transfer_id: string;
  /** 批次整体状态（缺失时按未知处理，不用逐项结果推断）。 */
  status: string;
  /** 服务端返回的整包固定引用；重试时原样复用，不按最新版补齐。 */
  artifact: ReturnArtifact | null;
  items: ReturnReceiptItem[];
  executionEvents: ReturnExecutionEvent[];
  receivedAt: string;
  raw: Record<string, unknown>;
}

/**
 * 读交接响应；`files` 只收字符串值，非文本条目直接忽略（服务端已保证是文本）。
 *
 * 这里**不解析、不重写** manifest.json / checksums.sha256；它们若出现在 `files` 里，
 * 就按原样保留，下载信封逐字带回。
 *
 * @param v 服务端 `/handovers` 响应或回读结果。
 * @returns 可展示/下载的记录；transfer_id 非法时 null。
 */
export function readHandover(v: unknown): HandoverRecord | null {
  const js = obj(v);
  const strTransfer = text(js.transfer_id);
  if (!isTransferId(strTransfer)) return null;
  const jsFilesRaw = obj(js.files);
  const files: Record<string, string> = {};
  for (const strPath of Object.keys(jsFilesRaw)) {
    const strText = jsFilesRaw[strPath];
    if (strPath !== "" && typeof strText === "string") files[strPath] = strText;
  }
  return {
    transfer_id: strTransfer,
    manifest: js.manifest,
    files,
    manifest_sha256: text(js.manifest_sha256),
    execution_order_id: text(js.execution_order_id),
    status: text(js.status),
    created_at: text(js.created_at),
    created_by: text(js.created_by),
  };
}

/** 合并嵌套 `{event: {...}}` 与扁平事件，兼容服务端的两种形状。 */
function readExecutionEvent(rawEvent: unknown): ReturnExecutionEvent {
  const jsOuter = obj(rawEvent);
  const jsInner = obj(jsOuter.event);
  const js = Object.keys(jsInner).length > 0 ? { ...jsOuter, ...jsInner } : jsOuter;
  const jsProducer = obj(js.producer);
  const strComponent = text(jsProducer.component);
  const strVersion = text(jsProducer.version);
  const nSeq = num(js.event_seq);
  return {
    episode_id: text(js.episode_id),
    kind: text(js.event_type) || text(js.kind) || text(js.type) || text(js.event),
    at: text(js.occurred_at) || text(js.at) || text(js.timestamp),
    status: text(js.status),
    code: text(js.code),
    recordId: text(js.record_id) || text(js.recordId),
    eventSeq: nSeq !== null ? String(nSeq) : text(js.event_seq),
    operatorId: text(js.operator_id) || text(js.operatorId),
    robotId: text(js.robot_id) || text(js.robotId),
    producer: strComponent !== "" ? (strVersion !== "" ? `${strComponent}@${strVersion}` : strComponent) : text(js.producer),
    producerComponent: strComponent,
    producerVersion: strVersion,
    cancelRequestId: text(js.cancel_request_id) || text(js.cancelRequestId),
    note: text(js.note) || text(js.detail) || text(js.message),
  };
}

/**
 * 读回执：数组字段与对象字段都做成缺失安全；`raw` 保留原响应供导出。
 *
 * 逐项状态与执行事件原样读取，**不**与任务详情里的 QC/交付结论或设备当前状态做关联。
 *
 * @param v 服务端 `/returns` 响应或回读结果。
 * @returns 可展示的回执；transfer_id 非法时 null。
 */
export function readReturnReceipt(v: unknown): ReturnReceipt | null {
  const js = obj(v);
  const strTransfer = text(js.transfer_id);
  if (!isTransferId(strTransfer)) return null;
  const arrItems = Array.isArray(js.items) ? js.items : [];
  const arrEvents = Array.isArray(js.execution_events) ? js.execution_events : [];
  // cv17+ 的稳定逐项结果只带 identity/status/code；逐项 path/SHA 留在已存的
  // 返回清单里。这里按 episode_id 从服务端下发的 manifest.episodes 补齐，仍只
  // 使用服务端已存字节的声明，不在页面拼接或猜测摘要。
  const arrManifestEpisodes = Array.isArray(obj(js.manifest).episodes)
    ? obj(js.manifest).episodes as unknown[] : [];
  const mapManifestIdentity = new Map<string, { path: string; sha256: string }>();
  for (const rawEpisode of arrManifestEpisodes) {
    const jsEpisode = obj(rawEpisode);
    const strEpisodeId = text(jsEpisode.episode_id);
    if (strEpisodeId === "") continue;
    mapManifestIdentity.set(strEpisodeId, {
      path: text(jsEpisode.path),
      sha256: text(jsEpisode.sha256),
    });
  }
  return {
    transfer_id: strTransfer,
    status: text(js.status),
    artifact: readReturnArtifact(js.artifact),
    items: arrItems.map((rawItem) => {
      const jsItem = obj(rawItem);
      const strEpisodeId = text(jsItem.episode_id);
      const identity = mapManifestIdentity.get(strEpisodeId);
      return {
        episode_id: strEpisodeId,
        status: text(jsItem.status),
        code: text(jsItem.code),
        path: text(jsItem.path) || (identity?.path ?? ""),
        sha256: text(jsItem.sha256) || (identity?.sha256 ?? ""),
        message: text(jsItem.message) || text(jsItem.detail) || text(jsItem.reason),
        artifact: readReturnArtifact(jsItem.artifact),
        missingDependency: text(jsItem.missing_dependency) || text(jsItem.missingDependency) ||
          text(jsItem.dependency_code),
      };
    }),
    executionEvents: arrEvents.map(readExecutionEvent),
    receivedAt: text(js.received_at),
    raw: js,
  };
}

// ---- 回执展示 ----

/** 逐项结论 → 文案与徽标色调；未知码原样显示，不猜成已接收。 */
export const kReturnItemStatus: Record<string, { label: string; tone: "gray" | "blue" | "orange" | "green" | "red" }> = {
  accepted: { label: "已接收", tone: "green" },
  already_received: { label: "此前已接收", tone: "blue" },
  pending_reference: { label: "待补齐引用", tone: "orange" },
  rejected: { label: "未接收", tone: "red" },
  invalid: { label: "不可用", tone: "red" },
  conflict: { label: "与已有记录冲突", tone: "red" },
};

export function returnItemLabel(strStatus: string): string {
  if (strStatus === "") return "状态未知";
  return kReturnItemStatus[strStatus]?.label ?? strStatus;
}

export function returnItemTone(strStatus: string): "gray" | "blue" | "orange" | "green" | "red" {
  return kReturnItemStatus[strStatus]?.tone ?? "gray";
}

/** 批次整体状态：未知时写「状态未知」，不按逐项结果推断。 */
export const kReturnBatchStatus: Record<string, string> = {
  accepted: "已接收",
  already_received: "此前已接收",
  received: "已接收",
  partial: "部分接收",
  rejected: "未接收",
  pending: "待补齐",
};

export function returnBatchLabel(strStatus: string): string {
  if (strStatus === "") return "状态未知（以逐项结果为准）";
  return kReturnBatchStatus[strStatus] ?? strStatus;
}

/** 批次状态 → 徽标色调；未知保持灰色，不暗示成功。 */
export function returnBatchTone(strStatus: string): "gray" | "blue" | "orange" | "green" | "red" {
  if (strStatus === "accepted" || strStatus === "received") return "green";
  if (strStatus === "already_received") return "blue";
  if (strStatus === "partial" || strStatus === "pending") return "orange";
  if (strStatus === "rejected") return "red";
  return "gray";
}

/** 执行事件类型 → 文案；措辞只说明「执行方报告」，不声称平台已确认动作完成。 */
export const kExecutionEventText: Record<string, string> = {
  received: "执行方报告已接收交接",
  started: "执行方报告开始执行",
  reported_done: "执行方报告本轮结束",
  cancel_received: "执行方报告收到取消（未确认停止）",
};

export function executionEventLabel(strKind: string): string {
  if (strKind === "") return "事件类型未知";
  return kExecutionEventText[strKind] ?? strKind;
}

/** 逐项计数（按原始结论码，不用本地桶）。 */
export function countReturnItems(items: readonly ReturnReceiptItem[]): { total: number; byStatus: Record<string, number> } {
  const byStatus: Record<string, number> = {};
  for (const item of items) {
    const strKey = item.status === "" ? "unknown" : item.status;
    byStatus[strKey] = (byStatus[strKey] ?? 0) + 1;
  }
  return { total: items.length, byStatus };
}

/** 回执里的待补引用与未接收汇总；重试提示只按服务端逐项状态生成。 */
export interface ReturnRetrySummary {
  pendingReference: number;
  rejected: number;
  /** 有可复用的整包固定引用时才给重试按钮；否则只提示不可重试。 */
  artifact: ReturnArtifact | null;
  /** 逐项中第一个固定引用；只作诊断，不能冒充整包 pin。 */
  itemArtifact: ReturnArtifact | null;
  hint: string;
}

/**
 * 汇总回执的重试信息。
 *
 * - 只认服务端逐项 `pending_reference` / `rejected`，不按未知码推断；
 * - `artifact` 与 `itemArtifact` 都只来自响应，页面不拼装；
 * - `pending_reference` 明确说明按原固定引用重试，不按最新版补齐。
 */
export function returnRetrySummary(receipt: ReturnReceipt | null): ReturnRetrySummary {
  if (receipt === null) {
    return { pendingReference: 0, rejected: 0, artifact: null, itemArtifact: null, hint: "" };
  }
  const arrPending = receipt.items.filter((item) => item.status === "pending_reference");
  const arrRejected = receipt.items.filter((item) => item.status === "rejected");
  const itemArtifact = arrPending.map((item) => item.artifact).find((a) => a !== null) ??
    receipt.items.map((item) => item.artifact).find((a) => a !== null) ?? null;
  // 重试请求体要的是整包固定引用；逐项 artifact 可能只是依赖文件 pin，不能冒充整包。
  const artifact = receipt.artifact;
  let hint = "";
  if (arrPending.length > 0) {
    hint = "待补引用不按最新版补齐；补齐被引用的固定版本后，用原返回包固定引用重新登记。";
  } else if (arrRejected.length > 0) {
    hint = "未接收原因见逐项 code；核对固定引用后用原返回包重新登记。";
  }
  return {
    pendingReference: arrPending.length,
    rejected: arrRejected.length,
    artifact,
    itemArtifact,
    hint,
  };
}

/** 重试待补引用时优先复用原提交 pin，其次用回执携带的固定引用。 */
export function retryReturnArtifact(
  receipt: ReturnReceipt | null,
  optLastSubmitted: ReturnArtifact | null,
): ReturnArtifact | null {
  return optLastSubmitted ?? returnRetrySummary(receipt).artifact;
}

/**
 * 待补引用重试入口闸门：能力必须显式为 true，表单可写、存在待补条目且有整包 pin。
 * 缺能力、显式 false、没有 pin 时都不出现重试动作。
 */
export function canRetryPendingReturn(
  bEnabled: boolean,
  bFormEnabled: boolean,
  summary: ReturnRetrySummary,
  artifact: ReturnArtifact | null,
): boolean {
  return bEnabled && bFormEnabled && summary.pendingReference > 0 && artifact !== null;
}

// ---- 下载信封 ----

/**
 * 下载用的单文件信封：原样保留服务端 `{transfer_id, manifest, files}`。
 *
 * - `files` 里的 manifest.json / checksums.sha256 已经是精确文本，**不在这里生成或重写**；
 * - 只做 JSON 序列化，接收方逐项写出即可还原同一批字节。
 *
 * @param handover 服务端交接响应。
 * @returns 两空格缩进的 JSON 文本（末尾换行）。
 */
export function handoverEnvelope(handover: HandoverRecord): string {
  const files: Record<string, string> = {};
  for (const [strPath, strText] of Object.entries(handover.files)) {
    if (typeof strText === "string") files[strPath] = strText;
  }
  return `${JSON.stringify({
    transfer_id: handover.transfer_id,
    manifest: handover.manifest ?? null,
    files,
  }, null, 2)}\n`;
}

/** 给 `a.download` 用的文件名：`collection-handover-<transfer_id>.json`。 */
export function handoverFileName(strTransferId: string): string {
  return `collection-handover-${isTransferId(strTransferId) ? strTransferId : "unknown"}.json`;
}
