/**
 * 采集任务的离线交接与回流（docs/collection-task-management-design.md §6/§8）。
 *
 * 为什么独立分片：交接只在打开具体任务且服务器 `handover_enabled === true` 时才有意义，
 * 由 `CollectionTask.tsx` 再 `lazy()` 一次，避免把下载信封、回执归并带进页面主逻辑。
 *
 * 边界：
 * - 签发与检索走标准 `CollectionTaskApi` / `ApiClient`（会话、CSRF、项目绑定、超时统一）；
 * - 下载的是服务端 `{transfer_id, manifest, files}` 原样信封，**不重写** manifest.json
 *   或 checksums.sha256；
 * - 回执逐项状态与执行方报告的事件事实分开显示，均不推断 QC、设备或任务当前状态；
 * - 只读用户可检索已有交接/回执；写入需要当前项目的管理权限。
 */

import { useEffect, useId, useRef, useState, type ReactNode } from "react";
import { ApiClient, describeApiError, SpApiError, type PackagePage, type PackageSummary } from "../api/client";
import { useConfirmAction } from "../components/ConfirmDialog";
import { CopyableId } from "../components/CopyableId";
import {
  defaultTransferId, executionEventLabel, handoverEnvelope, handoverFileName, isTransferId,
  parseReturnArtifact, readHandover, readReturnReceipt, returnBatchLabel, returnBatchTone,
  returnItemLabel, returnItemTone, reuseOrNewTransferId, countReturnItems,
  canRetryPendingReturn, retryReturnArtifact, returnRetrySummary,
  type HandoverRecord, type ReturnArtifact, type ReturnReceipt,
} from "./handover";
import {
  byteLength, formatOrderRef, formatTime, intentKey, kMaxTextBytes, obj, text,
  type CollectionOrder,
} from "./model";
import { CollectionTaskApi, type TransferPage } from "./taskApi";
import styles from "../pages/collectionTask.module.css";

/** 常见的服务端业务码 → 人能照做的动作。 */
const kCodeHint: Record<string, string> = {
  state_version_conflict: "任务已被他人改动。重新读取后再签发；已签发的交接仍可用原 transfer_id 检索。",
  version_conflict: "任务已被他人改动。重新读取后再签发；已签发的交接仍可用原 transfer_id 检索。",
  invalid_state: "只有进行中的任务和未处置的执行单可以签发交接。",
  transfer_conflict: "该 transfer_id 已绑定其他执行单或不同清单。换一个新 ID，或核对原记录。",
  checksum_mismatch: "返回包清单 SHA 与固定引用不一致。核对打包产物。",
  manifest_invalid: "返回清单结构不完整或超出上限。",
  reference_mismatch: "清单引用的任务/执行单/签发交接不匹配。",
  not_found: "任务或交接记录不存在，或无权查看。",
  forbidden: "当前项目没有此权限，或登录状态已改变。",
  cluster_version_too_old: "集群尚未全部支持该能力。",
  database_unavailable: "元数据尚未跟上主节点，请稍后重试。",
};

type Failure = { message: string; hint: string; code: string };

/** 错误 → 可读说明；沿用「状态 码：消息」，附上可照做的下一步。 */
function describeFailure(err: unknown): Failure {
  if (err instanceof SpApiError) {
    const strRequest = err.requestId ? `（请求 ${err.requestId.slice(0, 8)}）` : "";
    return {
      message: `${err.status} ${err.code}：${err.message}${strRequest}`,
      hint: kCodeHint[err.code] ?? "",
      code: err.code,
    };
  }
  return { message: describeApiError(err), hint: "", code: "" };
}

function ErrorBlock({ failure, fnRetry }: { failure: Failure | null; fnRetry?: () => void }) {
  if (failure === null) return null;
  return (
    <div className={styles.errorBox} role="alert">
      <p className={styles.errorText}>{failure.message}</p>
      {failure.hint !== "" && <p className={styles.errorHint}>{failure.hint}</p>}
      {fnRetry !== undefined && (
        <button type="button" onClick={fnRetry}>重新读取任务</button>
      )}
    </div>
  );
}

function Badge({ children, tone }: { children: ReactNode; tone: "gray" | "blue" | "orange" | "green" | "red" }) {
  return <span className={`${styles.badge} ${styles[`badge_${tone}`]}`}>{children}</span>;
}

function FieldError({ id, strError }: { id: string; strError: string }) {
  if (strError === "") return null;
  return <span id={id} className={styles.fieldError}>{strError}</span>;
}

/** 给 `a.download` 触发单文件下载；不经过服务端，也不再生成任何文件。 */
function downloadText(strText: string, strFileName: string) {
  const blob = new Blob([strText], { type: "application/json;charset=utf-8" });
  const strUrl = URL.createObjectURL(blob);
  const elLink = document.createElement("a");
  elLink.href = strUrl;
  elLink.download = strFileName;
  document.body.appendChild(elLink);
  elLink.click();
  elLink.remove();
  window.setTimeout(() => URL.revokeObjectURL(strUrl), 0);
}

/** 服务端交接记录：只读展示与下载；manifest/files 都不重写。 */
function HandoverView({ handover }: { handover: HandoverRecord }) {
  const jsManifest = obj(handover.manifest);
  const arrPaths = Object.keys(handover.files).sort();
  return (
    <div className={styles.handoverPanel}>
      <div className={styles.handoverRow}>
        <h4>已签发交接</h4>
        <Badge tone="blue">{text(handover.status) || "记录"}</Badge>
        <span className={styles.handoverGrow} />
        <button type="button" onClick={() => downloadText(handoverEnvelope(handover), handoverFileName(handover.transfer_id))}>
          下载交接 JSON
        </button>
      </div>
      <div className={styles.handoverRow}>
        <CopyableId value={handover.transfer_id} label="transfer_id" />
        {handover.execution_order_id !== undefined && handover.execution_order_id !== "" && (
          <span className={styles.muted}>执行单 {formatOrderRef(handover.execution_order_id)}</span>
        )}
        {handover.created_at !== undefined && handover.created_at !== "" && (
          <span className={styles.muted}>签发 {formatTime(handover.created_at)}</span>
        )}
      </div>
      <dl className={styles.metaGrid}>
        <div className={styles.metaRow}>
          <dt>方向 / 清单</dt>
          <dd>
            {text(jsManifest.direction) || "未知"}
            {handover.manifest_sha256 !== undefined && handover.manifest_sha256 !== "" && (
              <span className={styles.muted}> · manifest SHA {handover.manifest_sha256.slice(0, 16)}…</span>
            )}
          </dd>
        </div>
        <div className={styles.metaRow}>
          <dt>文件</dt>
          <dd>{arrPaths.length} 个（按服务端原样，含 manifest/checksums）</dd>
        </div>
      </dl>
      <ul className={styles.fileList}>
        {arrPaths.map((strPath) => (
          <li key={strPath}>{strPath} · {byteLength(handover.files[strPath])} 字节</li>
        ))}
      </ul>
      <p className={styles.footnote}>
        下载信封原样包含服务端 manifest 与 files；不重写 manifest.json 或 checksums.sha256。
        文件到过手不等于已经开采或验收合格。
      </p>
    </div>
  );
}

/** 返回回执：逐项状态 + 执行方报告事实，两者都只照服务端原文展示。 */
function ReceiptView({ receipt }: { receipt: ReturnReceipt }) {
  const jsCounts = countReturnItems(receipt.items);
  const jsRetry = returnRetrySummary(receipt);
  return (
    <div className={styles.handoverPanel}>
      <div className={styles.handoverRow}>
        <h4>返回回执</h4>
        <Badge tone={returnBatchTone(receipt.status)}>{returnBatchLabel(receipt.status)}</Badge>
        <CopyableId value={receipt.transfer_id} label="transfer_id" />
        <span className={styles.handoverGrow} />
        {receipt.receivedAt !== "" && <span className={styles.muted}>接收 {formatTime(receipt.receivedAt)}</span>}
      </div>
      <p className={styles.footnote}>
        回执的「已接收」只说明平台收到并核对了这份清单，不代表已质检、已合格，也不代表设备当前状态。
        逐项共 {jsCounts.total} 条。
      </p>

      {receipt.items.length === 0 ? (
        <p className={styles.muted}>回执没有逐项结果。</p>
      ) : (
        <div className={styles.tableWrap}>
          <table className={styles.table}>
            <thead>
              <tr>
                <th scope="col">episode</th>
                <th scope="col">平台接收结论</th>
                <th scope="col">文件</th>
              </tr>
            </thead>
            <tbody>
              {receipt.items.map((item, nIndex) => (
                <tr key={`${item.episode_id}-${nIndex}`}>
                  <td><CopyableId value={item.episode_id} head={24} /></td>
                  <td>
                    <Badge tone={returnItemTone(item.status)}>{returnItemLabel(item.status)}</Badge>
                    {item.code !== "" && <span className={styles.muted} title={item.code}> · {item.code}</span>}
                    {item.missingDependency !== "" && (
                      <span className={styles.muted} title={item.missingDependency}>
                        {" · "}缺少依赖 {item.missingDependency}
                      </span>
                    )}
                    {item.message !== "" && <span className={styles.muted}> · {item.message}</span>}
                  </td>
                  <td className={styles.muted}>
                    {item.path !== "" ? <code className={styles.mono} title={item.path}>{item.path}</code> : "—"}
                    {item.sha256 !== "" && <span> · {item.sha256.slice(0, 12)}…</span>}
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      )}

      {(jsRetry.pendingReference > 0 || jsRetry.rejected > 0) && (
        <p className={styles.footnote} role="status" data-testid="return-retry-hint">
          待补引用 {jsRetry.pendingReference} 条 · 未接收 {jsRetry.rejected} 条。{jsRetry.hint}
          待补引用期间计数不变；补齐依赖后，服务端按固定引用复核，已批准证据只在真正补齐时入账，
          同一回执重放不会重复计数。
        </p>
      )}

      {receipt.executionEvents.length > 0 && (
        <>
          <h5>执行方报告的事件事实</h5>
          <ul className={styles.historyList}>
            {receipt.executionEvents.map((event, nIndex) => {
              const arrFacts = [
                event.recordId !== "" ? `记录 ${event.recordId}` : "",
                event.cancelRequestId !== "" ? `request ${event.cancelRequestId}` : "",
                event.operatorId !== "" ? `操作员 ${event.operatorId}` : "",
                event.robotId !== "" ? `机器人 ${event.robotId}` : "",
                event.producer !== "" ? `上报 ${event.producer}` : "",
                event.code !== "" ? `码 ${event.code}` : "",
              ].filter((str) => str !== "");
              return (
                <li key={`${event.recordId}-${nIndex}`} className={styles.historyItem}>
                  <div className={styles.historyRow}>
                    <span className={styles.mono}>{executionEventLabel(event.kind)}</span>
                    {event.status !== "" && <Badge tone={returnItemTone(event.status)}>{returnItemLabel(event.status)}</Badge>}
                    {event.at !== "" && <span className={styles.muted}>{formatTime(event.at)}</span>}
                    {event.eventSeq !== "" && <span className={styles.muted}>序号 {event.eventSeq}</span>}
                  </div>
                  {event.episode_id !== "" && (
                    <p className={styles.historyReason}>episode {event.episode_id}</p>
                  )}
                  {arrFacts.length > 0 && <p className={styles.historyReason}>{arrFacts.join(" · ")}</p>}
                  {event.note !== "" && <p className={styles.historyReason}>{event.note}</p>}
                </li>
              );
            })}
          </ul>
          <p className={styles.footnote}>
            这些事件由执行方报告，平台只记录事实；「报告本轮结束 / 收到取消」都不是设备已停止的证明，
            也不改变质检或合格计数。
          </p>
        </>
      )}
    </div>
  );
}

function TransferPicker({ api, taskId, kind, onSelect }: {
  api: ApiClient;
  taskId: string;
  kind: "handovers" | "returns";
  onSelect: (id: string) => void;
}) {
  const [page, setPage] = useState<TransferPage | null>(null);
  const [error, setError] = useState("");
  const [busy, setBusy] = useState(false);
  const pending = useRef<AbortController | null>(null);
  useEffect(() => () => pending.current?.abort(), []);

  async function load(cursor?: string) {
    pending.current?.abort();
    const controller = new AbortController();
    pending.current = controller;
    setBusy(true);
    setError("");
    try {
      const result = await new CollectionTaskApi(api).listTransfers(taskId, kind, cursor, controller.signal);
      if (!controller.signal.aborted) setPage(result);
    } catch (err) {
      if (!controller.signal.aborted) setError(describeFailure(err).message);
    } finally {
      if (!controller.signal.aborted) setBusy(false);
    }
  }

  return <div>
    <button type="button" disabled={busy} onClick={() => void load()}>
      {kind === "handovers" ? "浏览已签发交接" : "浏览已登记回执"}
    </button>
    {busy && <p role="status">正在读取记录…</p>}
    {error && <p role="alert">{error}</p>}
    {page?.items.length === 0 && <p>当前页没有记录。</p>}
    {!!page?.items.length && <label>
      {kind === "handovers" ? "选择交接" : "选择回执"}
      <select value="" onChange={(event) => onSelect(event.target.value)}>
        <option value="" disabled>请选择</option>
        {page.items.map((item) => <option key={item.transfer_id} value={item.transfer_id}>
          {item.transfer_id}{item.status ? ` · ${returnBatchLabel(item.status)}` : ""}
        </option>)}
      </select>
    </label>}
    {page?.next_cursor && <button type="button" disabled={busy}
      onClick={() => void load(page.next_cursor ?? undefined)}>下一页</button>}
  </div>;
}

function ReturnPackagePicker({ api, taskId, onSelect }: {
  api: ApiClient;
  taskId: string;
  onSelect: (artifact: ReturnArtifact) => void;
}) {
  const [page, setPage] = useState<PackagePage | null>(null);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  const pending = useRef<AbortController | null>(null);
  useEffect(() => () => pending.current?.abort(), []);

  async function load(pkg?: PackageSummary, cursor?: string) {
    pending.current?.abort();
    const controller = new AbortController();
    pending.current = controller;
    setBusy(true);
    setError("");
    try {
      if (pkg) {
        const info = await api.getVersion(pkg.package_id, pkg.version, controller.signal);
        const entry = info.manifest?.entries.find((file) => file.path === "manifest.json" && file.role === "raw");
        if (info.state !== "PUBLISHED" || info.manifest?.metadata.tags?.kind !== "collection_capture" || !entry) {
          throw new Error("该发布版本缺少采集回流清单");
        }
        const parsed = parseReturnArtifact(JSON.stringify({
          package_id: pkg.package_id, version: pkg.version, path: entry.path,
          sha256: entry.sha256, manifest_digest: info.manifest_digest,
        }));
        if (!parsed.value) throw new Error(`固定引用无效：${parsed.error ?? ""}`);
        const bytes = await api.getBlobBytes(entry.blob_id, {
          signal: controller.signal, maxBytes: 8 * 1024 * 1024,
        });
        const manifest = obj(JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(bytes)));
        if (text(obj(manifest.collection_task_ref).collection_task_id) !== taskId) {
          throw new Error("该返回包属于另一个采集任务");
        }
        if (!controller.signal.aborted) onSelect(parsed.value);
      } else {
        const result = await api.listPackages({
          tags: { kind: "collection_capture" }, limit: 50, cursor, signal: controller.signal,
        });
        if (!controller.signal.aborted) setPage(result);
      }
    } catch (err) {
      if (!controller.signal.aborted) setError(describeFailure(err).message);
    } finally {
      if (!controller.signal.aborted) setBusy(false);
    }
  }

  return <div>
    <button type="button" disabled={busy} onClick={() => void load()}>浏览已发布返回包</button>
    {busy && <p role="status">正在读取返回包…</p>}
    {error && <p role="alert">{error}</p>}
    {page?.items.length === 0 && <p>当前页没有已发布的返回包。</p>}
    {!!page?.items.length && <label>
      返回包版本
      <select value="" disabled={busy} onChange={(event) => {
        const selected = page.items.find((item) => item.package_id === event.target.value);
        if (selected) void load(selected);
      }}>
        <option value="" disabled>请选择</option>
        {page.items.map((item) => <option key={item.package_id} value={item.package_id}>
          {item.tags.transfer_id || item.package_id} · v{item.version}
        </option>)}
      </select>
    </label>}
    {page?.next_cursor && <button type="button" disabled={busy}
      onClick={() => void load(undefined, page.next_cursor ?? undefined)}>下一页</button>}
  </div>;
}

export interface HandoverSectionProps {
  /** 已绑定当前项目与用户的客户端。 */
  api: ApiClient;
  /** 当前任务编号（32 位小写十六进制）。 */
  strTaskId: string;
  /** 当前任务状态版本；签发交接必需。 */
  nStateVersion: number | null;
  /** 当前任务状态；只有进行中可以签发交接。 */
  strStatus: string;
  /** 当前任务的执行单。 */
  arrOrders: readonly CollectionOrder[];
  /** 当前会话在当前项目是否可写（含 data.manage 与项目写权限）。 */
  bCanWrite: boolean;
  /** 服务器交接能力；父页面只在 `handover_enabled === true` 时渲染。 */
  bEnabled: boolean;
  /** `pending_returns_enabled === true` 时才显示待补引用的重试入口。 */
  bPendingReturnsEnabled: boolean;
  /** 状态版本冲突时由父页面重新读取任务。 */
  fnReloadTask?: () => void;
  /** 返回包登记成功后由父页面刷新任务计数（回执可能新增 attempts）。 */
  fnOnReturnImported?: () => void;
}

/**
 * 离线交接与回流区块。
 *
 * - `bEnabled=false` 时直接不渲染：父页面不会加载此分片，这里再兜底一次。
 * - 只读用户仍可检索交接和回执；签发/登记按钮只在可写且有状态版本时出现。
 * - 所有异步读取都带 token/任务作用域检查，迟到响应不会写进另一个任务。
 */
export function HandoverSection({
  api, strTaskId, nStateVersion, strStatus, arrOrders, bCanWrite, bEnabled, bPendingReturnsEnabled,
  fnReloadTask, fnOnReturnImported,
}: HandoverSectionProps) {
  const idPrefix = useId();
  const { elConfirm, request: requestConfirm } = useConfirmAction();

  const [strOrderId, setStrOrderId] = useState("");
  const [strTransferId, setStrTransferId] = useState(() => reuseOrNewTransferId(null));
  const [strLookupId, setStrLookupId] = useState("");
  const [optHandover, setOptHandover] = useState<HandoverRecord | null>(null);
  const [strHandoverError, setStrHandoverError] = useState<Failure | null>(null);
  const [strHandoverNotice, setStrHandoverNotice] = useState<string | null>(null);
  const [bIssueBusy, setBIssueBusy] = useState(false);
  const [bLookupBusy, setBLookupBusy] = useState(false);

  const [strArtifactRaw, setStrArtifactRaw] = useState("");
  const [bArtifactTouched, setBArtifactTouched] = useState(false);
  // 最近一次成功提交的返回包固定引用：重试只复用它，不按最新版补齐。
  const [optLastArtifact, setOptLastArtifact] = useState<ReturnArtifact | null>(null);
  const [strLastArtifactTransfer, setStrLastArtifactTransfer] = useState("");
  const [optReceipt, setOptReceipt] = useState<ReturnReceipt | null>(null);
  const [strReturnError, setStrReturnError] = useState<Failure | null>(null);
  const [strReturnNotice, setStrReturnNotice] = useState<string | null>(null);
  const [bReturnBusy, setBReturnBusy] = useState(false);
  const [bReturnLookupBusy, setBReturnLookupBusy] = useState(false);
  const [strReturnLookupId, setStrReturnLookupId] = useState("");

  const bMountedRef = useRef(false);
  const taskIdRef = useRef(strTaskId);
  taskIdRef.current = strTaskId;
  const apiRef = useRef(api);
  apiRef.current = api;
  const bIssueRef = useRef(false);
  const bReturnRef = useRef(false);
  const nLookupTokenRef = useRef(0);
  const nReturnLookupTokenRef = useRef(0);
  const mapIntentKeyRef = useRef(new Map<string, string>());

  useEffect(() => {
    bMountedRef.current = true;
    return () => { bMountedRef.current = false; };
  }, []);

  const arrIssuableOrders = arrOrders.filter((o) => text(o.status) === "open" && text(o.execution_order_id) !== "");
  const jsSelectedOrder = arrIssuableOrders.find((o) => text(o.execution_order_id) === strOrderId);
  const bTransferValid = isTransferId(strTransferId.trim());

  // 任务回读后执行单可能变化：保留仍可用的选择，否则回到第一张可签发单。
  useEffect(() => {
    const arrIds = arrIssuableOrders.map((o) => text(o.execution_order_id));
    setStrOrderId((prev) => (arrIds.includes(prev) ? prev : (arrIds[0] ?? "")));
  }, [arrOrders]);

  const bCanIssue = bEnabled && bCanWrite && nStateVersion !== null && strStatus === "in_progress" &&
    jsSelectedOrder !== undefined && bTransferValid && !bIssueBusy;

  function issueHint(): string {
    if (!bCanWrite) return "只读用户可检索已有交接。";
    if (nStateVersion === null) return "状态版本未知，请重新读取任务。";
    if (strStatus === "pending_acceptance") return "待验收不能签发新交接；需要补采请先返回进行中。";
    if (strStatus !== "in_progress") return "只有进行中的任务可以签发交接。";
    if (arrOrders.length === 0) return "还没有执行单。";
    if (arrIssuableOrders.length === 0) return "没有未处置的执行单可签发。";
    if (!bTransferValid) return "transfer_id 需为 1–64 位字母、数字、- 或 _，且以字母或数字开头。";
    return "";
  }

  const jsParsedArtifact = parseReturnArtifact(strArtifactRaw);
  const strArtifactError = bArtifactTouched
    ? (jsParsedArtifact.value === undefined ? `固定引用无效：${jsParsedArtifact.error ?? ""}` : "")
    : "";
  const bReturnFormEnabled = bEnabled && bCanWrite && strStatus !== "draft" && !bReturnBusy;
  const jsReturnRetry = returnRetrySummary(optReceipt);
  const jsLastArtifactForReceipt = optLastArtifact !== null && optReceipt !== null &&
    strLastArtifactTransfer === optReceipt.transfer_id ? optLastArtifact : null;
  const jsRetryArtifact = retryReturnArtifact(optReceipt, jsLastArtifactForReceipt);
  const bCanRetryPendingReference = canRetryPendingReturn(
    bPendingReturnsEnabled, bReturnFormEnabled, jsReturnRetry, jsRetryArtifact);

  function returnHint(): string {
    if (!bCanWrite) return "只读用户可检索已有回执。";
    if (strStatus === "draft") return "任务确认并分配执行单后才可登记返回包。";
    return "";
  }

  async function issueHandover() {
    if (!bCanIssue || bIssueRef.current || nStateVersion === null) return;
    const strTask = strTaskId;
    const nVersion = nStateVersion;
    const strOrder = strOrderId;
    const strTransfer = strTransferId.trim();
    const jsBody = {
      expected_state_version: nVersion,
      execution_order_id: strOrder,
      transfer_id: strTransfer,
    };
    const bOk = await requestConfirm({
      strTitle: "签发外发交接？",
      strMessage: (
        <p>
          交接只包含固定任务/执行单要求与校验清单，不含账号令牌；平台不会自动派发或控制设备。
          下载 JSON 信封后交给采集方，重试请沿用同一个 transfer_id。
        </p>
      ),
      strConfirmLabel: "签发交接",
      strCancelLabel: "返回检查",
      arrDetails: [
        { strLabel: "执行单", strValue: formatOrderRef(strOrder) },
        { strLabel: "transfer_id", strValue: strTransfer },
      ],
    });
    if (!bOk || !bMountedRef.current || taskIdRef.current !== strTask) return;

    const intent = intentKey(mapIntentKeyRef.current,
      `/v1/collection-tasks/${strTask}/handovers`, jsBody, () => crypto.randomUUID());
    bIssueRef.current = true;
    setBIssueBusy(true);
    setStrHandoverError(null);
    setStrHandoverNotice(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).issueHandover(strTask, jsBody, intent.key);
      if (!bMountedRef.current || taskIdRef.current !== strTask || apiRef.current !== api) return;
      const record = readHandover(jsRaw);
      if (record === null) {
        setStrHandoverError({ message: "服务端返回的交接记录无法识别。", hint: "", code: "" });
        return;
      }
      mapIntentKeyRef.current.delete(intent.fingerprint);
      setOptHandover(record);
      setStrTransferId(record.transfer_id);
      setStrLookupId(record.transfer_id);
      setStrHandoverNotice(`交接已签发：${record.transfer_id}。下载 JSON 信封交给采集方。`);
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask) setStrHandoverError(describeFailure(err));
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) {
        bIssueRef.current = false;
        setBIssueBusy(false);
      }
    }
  }

  async function loadHandover(strTransfer = strLookupId.trim()) {
    const strTask = strTaskId;
    if (!isTransferId(strTransfer)) {
      setStrHandoverError({ message: "transfer_id 格式无效。", hint: "使用 1–64 位字母、数字、- 或 _。", code: "" });
      return;
    }
    if (bLookupBusy) return;
    const nToken = ++nLookupTokenRef.current;
    setBLookupBusy(true);
    setStrHandoverError(null);
    setStrHandoverNotice(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).getHandover(strTask, strTransfer);
      if (!bMountedRef.current || taskIdRef.current !== strTask ||
          apiRef.current !== api || nLookupTokenRef.current !== nToken) return;
      const record = readHandover(jsRaw);
      if (record === null) {
        setStrHandoverError({ message: "服务端返回的交接记录无法识别。", hint: "", code: "" });
        return;
      }
      setOptHandover(record);
      setStrTransferId(record.transfer_id);
      setStrLookupId(record.transfer_id);
      setStrHandoverNotice(`已读取交接：${record.transfer_id}。`);
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nLookupTokenRef.current === nToken) {
        setStrHandoverError(describeFailure(err));
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) setBLookupBusy(false);
    }
  }

  async function submitReturn(artifact: ReturnArtifact, bRetry: boolean) {
    if (!bReturnFormEnabled || bReturnRef.current) return;
    const strTask = strTaskId;
    const strPreviousTransfer = optReceipt?.transfer_id ?? "";
    const jsBody = { artifact };
    const bOk = await requestConfirm({
      strTitle: bRetry ? "用同一固定引用重试？" : "登记返回包？",
      strMessage: (
        <p>
          {bRetry
            ? "这是对已登记批次的补充重试：复用原固定引用逐项复核，平台不按最新版补齐。补齐依赖后可能登记尝试或计入已批准证据；同一回执重放不会重复计数。"
            : "平台按清单逐项核对文件与证据；页面只展示服务端给出的接收结论，不会因为导入而把条目算作质检通过或合格。返回包文件请先用离线工具发布为固定包。"}
        </p>
      ),
      strConfirmLabel: bRetry ? "重试复核" : "登记回执",
      strCancelLabel: "返回检查",
      arrDetails: [
        { strLabel: "包", strValue: `${artifact.package_id.slice(0, 12)}… v${artifact.version}` },
        { strLabel: "文件", strValue: artifact.path },
        { strLabel: "sha256", strValue: `${artifact.sha256.slice(0, 16)}…` },
        ...(bRetry && strPreviousTransfer !== ""
          ? [{ strLabel: "上次回执", strValue: strPreviousTransfer }]
          : []),
      ],
    });
    if (!bOk || !bMountedRef.current || taskIdRef.current !== strTask) return;

    // 重试是新的复核意图：用独立路径标记生成新键；同一重试失败再点仍复用同一键。
    const strIntentPath = bRetry
      ? `/v1/collection-tasks/${strTask}/returns#retry`
      : `/v1/collection-tasks/${strTask}/returns`;
    const intent = intentKey(mapIntentKeyRef.current, strIntentPath, jsBody, () => crypto.randomUUID());
    bReturnRef.current = true;
    setBReturnBusy(true);
    setStrReturnError(null);
    setStrReturnNotice(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).importReturn(strTask, jsBody, intent.key);
      if (!bMountedRef.current || taskIdRef.current !== strTask || apiRef.current !== api) return;
      const receipt = readReturnReceipt(jsRaw);
      if (receipt === null) {
        setStrReturnError({ message: "服务端返回的回执无法识别。", hint: "", code: "" });
        return;
      }
      mapIntentKeyRef.current.delete(intent.fingerprint);
      setOptLastArtifact(artifact);
      setStrLastArtifactTransfer(receipt.transfer_id);
      setOptReceipt(receipt);
      setStrReturnLookupId(receipt.transfer_id);
      setStrArtifactRaw("");
      setBArtifactTouched(false);
      setStrReturnNotice(bRetry
        ? `已按原固定引用重试：${receipt.transfer_id}。逐项结论见下方回执。`
        : `返回包已登记：${receipt.transfer_id}。逐项结论见下方回执。`);
      fnOnReturnImported?.();
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask) setStrReturnError(describeFailure(err));
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) {
        bReturnRef.current = false;
        setBReturnBusy(false);
      }
    }
  }

  async function importReturn() {
    setBArtifactTouched(true);
    const parsed = parseReturnArtifact(strArtifactRaw);
    if (parsed.value === undefined) {
      setStrReturnError({ message: `固定引用无效：${parsed.error ?? ""}`, hint: "", code: "" });
      return;
    }
    await submitReturn(parsed.value, false);
  }

  async function retryPendingReference() {
    const artifact = retryReturnArtifact(optReceipt, jsLastArtifactForReceipt);
    if (artifact === null) {
      setStrReturnError({
        message: "回执没有可复用的整包固定引用，不能从回执重试。",
        hint: "重新读取返回包回执，或按原返回包固定引用再次登记。",
        code: "",
      });
      return;
    }
    await submitReturn(artifact, true);
  }

  async function loadReturn(strTransfer = strReturnLookupId.trim()) {
    const strTask = strTaskId;
    if (!isTransferId(strTransfer)) {
      setStrReturnError({ message: "transfer_id 格式无效。", hint: "使用 1–64 位字母、数字、- 或 _。", code: "" });
      return;
    }
    if (bReturnLookupBusy) return;
    const nToken = ++nReturnLookupTokenRef.current;
    setBReturnLookupBusy(true);
    setStrReturnError(null);
    setStrReturnNotice(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).getReturn(strTask, strTransfer);
      if (!bMountedRef.current || taskIdRef.current !== strTask ||
          apiRef.current !== api || nReturnLookupTokenRef.current !== nToken) return;
      const receipt = readReturnReceipt(jsRaw);
      if (receipt === null) {
        setStrReturnError({ message: "服务端返回的回执无法识别。", hint: "", code: "" });
        return;
      }
      setOptReceipt(receipt);
      setStrReturnLookupId(receipt.transfer_id);
      setStrReturnNotice(`已读取回执：${receipt.transfer_id}。`);
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nReturnLookupTokenRef.current === nToken) {
        setStrReturnError(describeFailure(err));
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) setBReturnLookupBusy(false);
    }
  }

  if (!bEnabled) return null;

  return (
    <section className={styles.subBlock} aria-labelledby={`${idPrefix}-handover`}>
      <div className={styles.sectionHead}>
        <h3 id={`${idPrefix}-handover`} className={styles.subHead}>离线交接与回流</h3>
        <p className={styles.muted}>
          平台只记录交接与回执事实；下载的是服务端原样文件，不在此上传原始数据。
        </p>
      </div>

      <div className={styles.handoverGrid}>
        {/* ---- 签发外发交接 ---- */}
        <div className={styles.handoverPanel}>
          <h4>签发外发交接</h4>
          <p className={styles.footnote}>
            固定任务/执行单要求与校验清单；不含账号令牌。平台不会自动派发或控制设备。
          </p>
          <div className={styles.field}>
            <label htmlFor={`${idPrefix}-order`}>执行单</label>
            <select
              id={`${idPrefix}-order`}
              value={strOrderId}
              onChange={(e) => setStrOrderId(e.target.value)}
              disabled={!bCanWrite || bIssueBusy || arrIssuableOrders.length === 0}
            >
              {arrIssuableOrders.length === 0 && (
                <option value="">{arrOrders.length === 0 ? "还没有执行单" : "没有未处置的执行单"}</option>
              )}
              {arrIssuableOrders.map((o) => (
                <option key={text(o.execution_order_id)} value={text(o.execution_order_id)}>
                  {formatOrderRef(text(o.execution_order_id), o.ref?.revision ?? null)}
                  {" · "}{text(o.operator_id) || "—"} / {text(o.robot_id) || "—"}
                </option>
              ))}
            </select>
          </div>
          <div className={styles.field}>
            <label htmlFor={`${idPrefix}-transfer`}>transfer_id</label>
            <input
              id={`${idPrefix}-transfer`}
              value={strTransferId}
              onChange={(e) => setStrTransferId(e.target.value)}
              aria-invalid={!bTransferValid || undefined}
              aria-describedby={`${idPrefix}-transfer-hint`}
              autoComplete="off"
              spellCheck={false}
              disabled={bIssueBusy}
            />
            <div className={styles.fieldMeta} id={`${idPrefix}-transfer-hint`}>
              <span>同一交接重试沿用同一 ID；换新 ID 才会创建新交接。</span>
              <span>{bTransferValid ? "格式有效" : "格式无效"}</span>
            </div>
            <button type="button" onClick={() => setStrTransferId(defaultTransferId())} disabled={bIssueBusy}>
              换一个新的
            </button>
          </div>
          <div className={styles.formActions}>
            <button type="button" className="primary" disabled={!bCanIssue} onClick={() => void issueHandover()}>
              {bIssueBusy ? "签发中…" : "签发交接"}
            </button>
            <span className={styles.muted}>{issueHint()}</span>
          </div>
        </div>

        {/* ---- 检索已有交接 ---- */}
        <div className={styles.handoverPanel}>
          <h4>检索已有交接</h4>
          <p className={styles.footnote}>
            只读用户也可按 transfer_id 读取；读取不会改变任务状态。
          </p>
          <TransferPicker key={`${api.scopeId}|${strTaskId}|${optHandover?.transfer_id ?? ""}`}
            api={api} taskId={strTaskId} kind="handovers" onSelect={(id) => void loadHandover(id)} />
          <div className={styles.lookupRow}>
            <div className={styles.field}>
              <label htmlFor={`${idPrefix}-lookup`}>transfer_id</label>
              <input
                id={`${idPrefix}-lookup`}
                value={strLookupId}
                onChange={(e) => setStrLookupId(e.target.value)}
                autoComplete="off"
                spellCheck={false}
              />
            </div>
            <button type="button" onClick={() => void loadHandover()} disabled={bLookupBusy || !isTransferId(strLookupId.trim())}>
              {bLookupBusy ? "读取中…" : "读取交接"}
            </button>
          </div>
          <p className={styles.footnote}>签发成功后会把 transfer_id 填到这里，便于刷新后重新下载。</p>
        </div>
      </div>

      <ErrorBlock
        failure={strHandoverError}
        fnRetry={
          fnReloadTask !== undefined &&
          (strHandoverError?.code === "version_conflict" || strHandoverError?.code === "state_version_conflict")
            ? fnReloadTask
            : undefined
        }
      />
      {strHandoverNotice !== null && <p className={styles.note} role="status">{strHandoverNotice}</p>}
      {optHandover !== null && <HandoverView handover={optHandover} />}

      <div className={styles.handoverGrid}>
        {/* ---- 登记返回包 ---- */}
        <div className={styles.handoverPanel}>
          <h4>登记返回包</h4>
          <p className={styles.footnote}>
            先用离线工具发布返回包，再选择版本或填写固定引用。
            登记不会把条目算作质检通过或合格。
          </p>
          {bReturnFormEnabled && <ReturnPackagePicker key={`${api.scopeId}|${strTaskId}`}
            api={api} taskId={strTaskId} onSelect={(artifact) => setStrArtifactRaw(JSON.stringify(artifact, null, 2))} />}
          {bPendingReturnsEnabled && jsReturnRetry.pendingReference > 0 && optReceipt !== null && (
            <div className={styles.note} role="status" data-testid="pending-return-retry">
              <p>
                上次回执（transfer_id <code className={styles.mono}>{optReceipt.transfer_id}</code>）
                有 {jsReturnRetry.pendingReference} 条待补引用。
                {jsRetryArtifact !== null
                  ? "补齐后按同一固定引用重试；待补引用期间计数不变，复核由服务端按固定引用判定。"
                  : "回执未带完整固定引用，不能从回执重试。"}
              </p>
              <div className={styles.formActions}>
                {jsRetryArtifact !== null && (
                  <button type="button" disabled={!bCanRetryPendingReference} onClick={() => void retryPendingReference()}>
                    {bReturnBusy ? "重试中…" : "重试待补引用"}
                  </button>
                )}
                <span className={styles.muted}>只复用原固定引用，不按最新版补齐。</span>
              </div>
            </div>
          )}
          <div className={styles.field}>
            <label htmlFor={`${idPrefix}-artifact`}>固定引用（JSON）</label>
            <textarea
              id={`${idPrefix}-artifact`}
              rows={5}
              spellCheck={false}
              placeholder='{"package_id":"…","version":1,"manifest_digest":"…","path":"…","sha256":"…"}'
              value={strArtifactRaw}
              onChange={(e) => setStrArtifactRaw(e.target.value)}
              aria-invalid={strArtifactError !== "" || undefined}
              aria-describedby={`${idPrefix}-artifact-hint ${idPrefix}-artifact-err`}
              disabled={!bCanWrite || bReturnBusy}
            />
            <div className={styles.fieldMeta} id={`${idPrefix}-artifact-hint`}>
              <span>五项齐全；多余字段忽略。</span>
              <span>{byteLength(strArtifactRaw)} / {kMaxTextBytes} 字节</span>
            </div>
            <FieldError id={`${idPrefix}-artifact-err`} strError={strArtifactError} />
          </div>
          <div className={styles.formActions}>
            <button type="button" disabled={!bReturnFormEnabled} onClick={() => void importReturn()}>
              {bReturnBusy ? "登记中…" : "登记回执"}
            </button>
            <span className={styles.muted}>{returnHint()}</span>
          </div>
        </div>

        {/* ---- 检索回执 ---- */}
        <div className={styles.handoverPanel}>
          <h4>检索回执</h4>
          <p className={styles.footnote}>
            回执可以迟到；按返回包 transfer_id 读取，显示平台接收结论与执行方报告事实。
          </p>
          <TransferPicker key={`${api.scopeId}|${strTaskId}|${optReceipt?.transfer_id ?? ""}`}
            api={api} taskId={strTaskId} kind="returns" onSelect={(id) => void loadReturn(id)} />
          <div className={styles.lookupRow}>
            <div className={styles.field}>
              <label htmlFor={`${idPrefix}-return-lookup`}>transfer_id</label>
              <input
                id={`${idPrefix}-return-lookup`}
                value={strReturnLookupId}
                onChange={(e) => setStrReturnLookupId(e.target.value)}
                autoComplete="off"
                spellCheck={false}
              />
            </div>
            <button type="button" onClick={() => void loadReturn()}
              disabled={bReturnLookupBusy || !isTransferId(strReturnLookupId.trim())}>
              {bReturnLookupBusy ? "读取中…" : "读取回执"}
            </button>
          </div>
          <p className={styles.footnote}>登记成功后会把回执的 transfer_id 填到这里。</p>
        </div>
      </div>

      <ErrorBlock failure={strReturnError} />
      {strReturnNotice !== null && <p className={styles.note} role="status">{strReturnNotice}</p>}
      {optReceipt !== null && <ReceiptView receipt={optReceipt} />}

      {elConfirm}
    </section>
  );
}

export default HandoverSection;
