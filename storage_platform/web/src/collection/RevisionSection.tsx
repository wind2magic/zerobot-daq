/**
 * 采集任务不可变修订（Phase 2A）的懒加载 UI。
 *
 * 只在能力 `revisions_enabled === true` 时由页面渲染。包含：
 * - 顶部修订条：当前活动版本、历史版本与草稿；
 * - 只读历史详情：按 `GET ...?revision=N` 精确读取，不把当前计数混入旧版本；
 * - 草稿起草 / 激活 / 丢弃：全部是显式动作，带 CAS 状态版本与幂等键；
 * - 历史结项证据导出：`GET .../closures/{closure_id}/export`，只读下载。
 *
 * 边界：
 * - 修订只改变任务要求；不会自动结项、不会停止设备，也不撤销已登记数据。
 * - 新修订草稿不从当前版本复制任何数量；空字段不提交。
 * - 只有当前活动版本使用页面原有正常详情；历史版本始终只读。
 */

import { useCallback, useEffect, useId, useRef, useState, type ReactNode } from "react";
import { ApiClient, describeApiError, SpApiError } from "../api/client";
import { useConfirmAction } from "../components/ConfirmDialog";
import { CopyableId } from "../components/CopyableId";
import {
  byteLength, countText, dispositionLabel, formatOrderRef, formatTaskRef, formatTime,
  intentKey, kCountRows, kMaxTextBytes, kQualification, num, obj, observationLabel,
  orderStatusLabel, refJson, statusLabel, text,
  type CollectionCounts, type CollectionTaskDetail, type FixedRef,
} from "./model";
import {
  buildRevisionBody, emptyRevisionDraft, isClosureId, readFixedRef, readRevisionList,
  revisionChangeReasonText, revisionStatusLabel, revisionStatusTone, validateRevisionDraft,
  type CollectionRevisionItem, type CollectionRevisionList, type RevisionDraftForm,
} from "./revisions";
import { readTaskSource } from "./planSource";
import { CollectionTaskApi } from "./taskApi";
import styles from "../pages/collectionTask.module.css";

const kCodeHint: Record<string, string> = {
  state_version_conflict: "任务已被他人改动。重新读取后再决定。",
  version_conflict: "任务已被他人改动。重新读取后再决定。",
  revision_conflict: "修订已被他人改动或该修订号已存在。重新读取修订列表。",
  idempotency_conflict: "同一幂等键的请求内容不同。重新读取后重新提交，不要复用旧请求。",
  capacity_exceeded: "修订数量超过上限。不能继续创建，需先处理已有草稿或修订。",
  invalid_state: "当前修订状态不接受这个动作。重新读取修订列表。",
  reference_mismatch: "固定引用或修订归属不匹配。核对后重新读取。",
  invalid_request: "修订内容不完整或超出范围。",
  not_found: "任务或修订不存在，或无权查看。",
  forbidden: "当前项目没有此权限，或登录状态已改变。",
  database_unavailable: "元数据尚未跟上主节点，请稍后重试。",
  cluster_version_too_old: "集群尚未全部支持该能力。",
};

type Failure = { message: string; hint: string; code: string };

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
      {fnRetry !== undefined && <button type="button" onClick={fnRetry}>重新读取</button>}
    </div>
  );
}

function Badge({ children, tone }: { children: ReactNode; tone: "gray" | "blue" | "orange" | "green" | "red" }) {
  return <span className={`${styles.badge} ${styles[`badge_${tone}`]}`}>{children}</span>;
}

function FieldError({ id, strError }: { id: string; strError: string | undefined }) {
  if (strError === undefined) return null;
  return <span id={id} className={styles.fieldError}>{strError}</span>;
}

/** 下载服务端导出的 JSON；只做序列化，不改变内容。 */
function downloadJson(jsValue: unknown, strFileName: string) {
  const strText = `${JSON.stringify(jsValue, null, 2)}\n`;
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

/** 固定引用的完整 JSON 复制；缺失时只说明原因，不伪造。 */
function RefValue({ ref, strEmpty }: { ref: FixedRef | null; strEmpty: string }) {
  const [bCopied, setBCopied] = useState(false);
  const timerRef = useRef(0);
  useEffect(() => () => window.clearTimeout(timerRef.current), []);
  const strJson = refJson(ref);
  if (strJson === null) {
    return <span className={styles.refMissing}><span>{strEmpty}</span></span>;
  }
  const copy = async () => {
    try {
      await navigator.clipboard.writeText(strJson);
      setBCopied(true);
      window.clearTimeout(timerRef.current);
      timerRef.current = window.setTimeout(() => setBCopied(false), 1600);
    } catch {
      setBCopied(false);
    }
  };
  return (
    <span className={styles.refCopy}>
      <span className={styles.refLabel}>固定引用 JSON</span>
      <code className={styles.refCode} title={strJson}>{strJson.replace(/\s+/g, " ")}</code>
      <button type="button" className={styles.copyBtn} aria-label="复制固定引用 JSON" title={strJson} onClick={() => void copy()}>
        {bCopied ? "已复制" : "复制 JSON"}
      </button>
      <span role="status" aria-live="polite" className={styles.srOnly}>{bCopied ? "固定引用已复制到剪贴板" : ""}</span>
    </span>
  );
}

/** 历史详情的逐 episode 汇总；只用于只读展示，不写回任何表单。 */
function summarizeViewEpisodes(arrEpisodes: readonly unknown[]): {
  total: number; delivered: number; qualified: number; pending: number;
  rejected: number; excluded: number; unknown: number;
} {
  const jsOut = {
    total: 0, delivered: 0, qualified: 0, pending: 0,
    rejected: 0, excluded: 0, unknown: 0,
  };
  for (const rawEpisode of arrEpisodes) {
    const jsEpisode = obj(rawEpisode);
    jsOut.total += 1;
    if (jsEpisode.delivered === true) jsOut.delivered += 1;
    const strQualification = text(jsEpisode.qualification);
    if (strQualification === "qualified") jsOut.qualified += 1;
    else if (strQualification === "pending") jsOut.pending += 1;
    else if (strQualification === "rejected") jsOut.rejected += 1;
    else if (strQualification === "excluded") jsOut.excluded += 1;
    else jsOut.unknown += 1;
  }
  return jsOut;
}

/** 历史结项记录导出；只读，任何有读取权限的会话都可导出。 */
function ClosureEvidence({ api, strTaskId, arrClosures }: {
  api: ApiClient;
  strTaskId: string;
  arrClosures: readonly unknown[];
}) {
  const [strBusyId, setStrBusyId] = useState("");
  const [strError, setStrError] = useState<Failure | null>(null);
  if (arrClosures.length === 0) return null;

  const exportOne = async (strClosureId: string) => {
    if (strBusyId !== "") return;
    setStrBusyId(strClosureId);
    setStrError(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).exportClosure(strTaskId, strClosureId);
      downloadJson(jsRaw, `collection-task-${strTaskId}-closure-${strClosureId}.json`);
    } catch (err) {
      setStrError(describeFailure(err));
    } finally {
      setStrBusyId("");
    }
  };

  return (
    <div className={styles.subBlock}>
      <div className={styles.sectionHead}>
        <h4 className={styles.subHead}>结项记录 · 历史证据</h4>
        <p className={styles.muted}>只读导出；不会改变任务状态，也不表示设备已停止。</p>
      </div>
      <ul className={styles.historyList}>
        {arrClosures.map((rawClosure, nIndex) => {
          const jsClosure = obj(rawClosure);
          const strClosureId = text(jsClosure.closure_id);
          const bValid = isClosureId(strClosureId);
          const jsCounts = obj(jsClosure.counts);
          return (
            <li key={`${strClosureId || "closure"}-${nIndex}`} className={styles.historyItem}>
              <div className={styles.historyRow}>
                <Badge tone="green">结项</Badge>
                {num(jsClosure.closure_seq) !== null && (
                  <span className={styles.muted}>第 {num(jsClosure.closure_seq)} 次</span>
                )}
                {text(jsClosure.at) !== "" && <span className={styles.muted}>{formatTime(text(jsClosure.at))}</span>}
                {bValid && <CopyableId value={strClosureId} label="closure_id" head={16} />}
              </div>
              <p className={styles.historyReason}>{text(jsClosure.reason) || "（未注明）"}</p>
              <p className={styles.historyCounts}>
                结项时：合格 {countText(jsCounts.qualified_count)} / 目标 {countText(jsCounts.target_count)}
              </p>
              {bValid ? (
                <div className={styles.formActions}>
                  <button type="button" disabled={strBusyId !== ""} onClick={() => void exportOne(strClosureId)}>
                    {strBusyId === strClosureId ? "导出中…" : "导出 JSON"}
                  </button>
                </div>
              ) : (
                <p className={styles.muted}>缺少可用的 closure_id，不能导出。</p>
              )}
            </li>
          );
        })}
      </ul>
      <ErrorBlock failure={strError} />
    </div>
  );
}

export interface RevisionSectionProps {
  api: ApiClient;
  strTaskId: string;
  /** 当前活动任务详情（用于标题、状态版本与活动修订号）。 */
  activeDetail: CollectionTaskDetail;
  nActiveRevision: number;
  nStateVersion: number | null;
  /** 是否可写修订（已包含项目写权限与 revisions_enabled）。 */
  bCanWrite: boolean;
  /** 服务器修订能力；父页面只在 true 时渲染。 */
  bEnabled: boolean;
  /** null = 查看当前活动版本（页面正常详情）；数字 = 该精确修订的只读/草稿视图。 */
  nViewRevision: number | null;
  fnSelectRevision: (nRevision: number | null) => void;
  /** 重新读取活动详情（激活/丢弃/起草后由组件调用）。 */
  fnReloadTask: () => void | Promise<void>;
}

/**
 * 修订条 + 历史只读 + 草稿动作。
 *
 * - 选择当前活动修订时交给页面的正常详情；只有非活动修订才在这里只读展示。
 * - 草稿激活/丢弃必须有原因与当前活动状态版本；并发冲突只提示重新读取，不自动重放。
 */
export function RevisionSection({
  api, strTaskId, activeDetail, nActiveRevision, nStateVersion, bCanWrite, bEnabled,
  nViewRevision, fnSelectRevision, fnReloadTask,
}: RevisionSectionProps) {
  const idPrefix = useId();
  const { elConfirm, request: requestConfirm } = useConfirmAction();

  const [optList, setOptList] = useState<CollectionRevisionList | null>(null);
  const [strListError, setStrListError] = useState<Failure | null>(null);
  const [bListLoading, setBListLoading] = useState(false);
  const [optViewDetail, setOptViewDetail] = useState<unknown>(null);
  const [strViewError, setStrViewError] = useState<Failure | null>(null);
  const [bViewLoading, setBViewLoading] = useState(false);

  const [bCreateOpen, setBCreateOpen] = useState(false);
  const [draft, setDraft] = useState<RevisionDraftForm>(emptyRevisionDraft);
  const [jsFieldErrors, setJsFieldErrors] = useState<Record<string, string>>({});
  const [strActionReason, setStrActionReason] = useState("");
  const [bBusy, setBBusy] = useState(false);
  const [strError, setStrError] = useState<Failure | null>(null);
  const [strNote, setStrNote] = useState<string | null>(null);

  const bMountedRef = useRef(false);
  const taskIdRef = useRef(strTaskId);
  taskIdRef.current = strTaskId;
  const apiRef = useRef(api);
  apiRef.current = api;
  const bBusyRef = useRef(false);
  const nListTokenRef = useRef(0);
  const nViewTokenRef = useRef(0);
  const mapIntentKeyRef = useRef(new Map<string, string>());

  useEffect(() => {
    bMountedRef.current = true;
    return () => { bMountedRef.current = false; };
  }, []);

  const loadRevisions = useCallback(async () => {
    const strTask = strTaskId;
    const nToken = ++nListTokenRef.current;
    setBListLoading(true);
    setStrListError(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).listRevisions(strTask);
      if (!bMountedRef.current || taskIdRef.current !== strTask ||
          apiRef.current !== api || nListTokenRef.current !== nToken) return;
      setOptList(readRevisionList(jsRaw));
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nListTokenRef.current === nToken) {
        setStrListError(describeFailure(err));
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) setBListLoading(false);
    }
  }, [api, strTaskId]);

  useEffect(() => {
    setOptList(null);
    setStrListError(null);
    void loadRevisions();
  }, [loadRevisions]);

  const loadView = useCallback(async (nRevision: number) => {
    const strTask = strTaskId;
    const nToken = ++nViewTokenRef.current;
    setOptViewDetail(null);
    setBViewLoading(true);
    setStrViewError(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).get(strTask, nRevision);
      if (!bMountedRef.current || taskIdRef.current !== strTask ||
          apiRef.current !== api || nViewTokenRef.current !== nToken) return;
      const nReturned = num(obj(jsRaw).revision);
      if (nReturned !== null && nReturned !== nRevision) {
        setStrViewError({
          message: `服务端返回 r${nReturned}，与请求的 r${nRevision} 不一致；不展示错误版本。`,
          hint: "重新读取修订列表后再选择。",
          code: "reference_mismatch",
        });
        return;
      }
      setOptViewDetail(jsRaw);
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nViewTokenRef.current === nToken) {
        setStrViewError(describeFailure(err));
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) setBViewLoading(false);
    }
  }, [api, strTaskId]);

  useEffect(() => {
    if (nViewRevision === null) {
      nViewTokenRef.current += 1;
      setOptViewDetail(null);
      setStrViewError(null);
      setBViewLoading(false);
      setStrActionReason("");
      setStrError(null);
      return;
    }
    setStrActionReason("");
    setStrError(null);
    void loadView(nViewRevision);
  }, [loadView, nViewRevision]);

  const nActive = optList?.active_revision ?? nActiveRevision;
  const jsView = obj(optViewDetail);
  const jsViewSource = readTaskSource(jsView.source);
  const strViewRevision = nViewRevision === null ? "" : String(nViewRevision);
  const jsSelectedItem = optList?.items.find((item) => item.revision === nViewRevision);
  const strRevisionStatus = text(jsView.revision_status) || jsSelectedItem?.status || "";
  const bDraftView = strRevisionStatus === "draft";
  const arrViewClosures = Array.isArray(jsView.closures) ? jsView.closures : [];
  const arrViewOrders = Array.isArray(jsView.orders) ? jsView.orders : [];
  const arrViewEpisodes = Array.isArray(jsView.episodes) ? jsView.episodes : [];
  const jsViewCounts = obj(jsView.counts);
  const jsViewRollup = summarizeViewEpisodes(arrViewEpisodes);
  const bTaskRevisionWritable = activeDetail.status === "confirmed" || activeDetail.status === "in_progress";
  // 待验收/已结项/已取消都先返回进行中才能起草或激活修订。
  const bCreateAllowed = bCanWrite && nStateVersion !== null && bTaskRevisionWritable;
  const strCreateBlockedHint =
    nStateVersion === null ? "活动状态版本未知，先重新读取任务。" :
      activeDetail.status === "draft" ? "草稿任务确认后才能建立修订。" :
        activeDetail.status === "pending_acceptance" ? "待验收不能起草修订；需要补采请先返回进行中。" :
          "当前任务状态不能起草修订。"
  const bDraftActionBase = bCanWrite && nStateVersion !== null && bDraftView && nViewRevision !== null;
  const bActivateAllowed = bDraftActionBase && bTaskRevisionWritable &&
    nViewRevision !== null && nViewRevision > nActive;
  const bDiscardAllowed = bDraftActionBase;

  function openCreate() {
    fnSelectRevision(null);
    setDraft(emptyRevisionDraft());
    setJsFieldErrors({});
    setStrError(null);
    setStrNote(null);
    setBCreateOpen(true);
  }

  function closeCreate() {
    setBCreateOpen(false);
    setJsFieldErrors({});
  }

  function setDraftField(patch: Partial<RevisionDraftForm>) {
    setDraft((prev) => ({ ...prev, ...patch }));
  }

  async function createRevision() {
    if (!bCreateAllowed || bBusyRef.current) return;
    const check = validateRevisionDraft(draft);
    setJsFieldErrors(check.fields);
    if (!check.ok) {
      setStrError({
        message: "修订信息还不完整，请按提示补全。",
        hint: check.fields._form ?? "",
        code: "",
      });
      return;
    }
    if (nStateVersion === null) return;
    const strTask = strTaskId;
    const jsBody = buildRevisionBody(draft, nStateVersion);
    const bOk = await requestConfirm({
      strTitle: "创建修订草稿？",
      strMessage: (
        <p>
          只提交本次填写的字段；空字段不会从当前版本复制，尤其是目标数量。
          新修订先保存为草稿，确认后才能激活为当前要求。
        </p>
      ),
      strConfirmLabel: "创建草稿",
      strCancelLabel: "返回检查",
      arrDetails: [
        { strLabel: "原因", strValue: jsBody.reason },
        ...(jsBody.target_count !== undefined
          ? [{ strLabel: "目标合格数", strValue: String(jsBody.target_count) }]
          : []),
      ],
    });
    if (!bOk || !bMountedRef.current || taskIdRef.current !== strTask) return;

    const strPath = `/v1/collection-tasks/${strTask}/revisions`;
    const intent = intentKey(mapIntentKeyRef.current, strPath, jsBody, () => crypto.randomUUID());
    bBusyRef.current = true;
    setBBusy(true);
    setStrError(null);
    setStrNote(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).createRevision(strTask, jsBody, intent.key);
      if (!bMountedRef.current || taskIdRef.current !== strTask || apiRef.current !== api) return;
      mapIntentKeyRef.current.delete(intent.fingerprint);
      const jsResult = obj(jsRaw);
      const nNew = num(jsResult.revision) ?? num(obj(jsResult.item).revision);
      setBCreateOpen(false);
      setDraft(emptyRevisionDraft());
      setJsFieldErrors({});
      await loadRevisions();
      await fnReloadTask();
      if (!bMountedRef.current || taskIdRef.current !== strTask) return;
      if (nNew !== null && Number.isSafeInteger(nNew) && nNew >= 1) {
        fnSelectRevision(nNew);
        setStrNote(`修订草稿 r${nNew} 已创建。核对后显式激活；它不会自动成为当前要求。`);
      } else {
        fnSelectRevision(null);
        setStrNote("修订草稿已创建。请在修订条中选择草稿核对并激活。");
      }
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask) setStrError(describeFailure(err));
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) {
        bBusyRef.current = false;
        setBBusy(false);
      }
    }
  }

  async function draftAction(strAction: "activate" | "discard") {
    const nTargetRevision = nViewRevision;
    const bAllowed = strAction === "activate" ? bActivateAllowed : bDiscardAllowed;
    if (!bAllowed || nStateVersion === null || bBusyRef.current || nTargetRevision === null) return;
    const strReason = strActionReason.trim();
    if (strReason === "") {
      setStrError({ message: "请填写处置原因。", hint: "", code: "" });
      return;
    }
    if (byteLength(strReason) > kMaxTextBytes) {
      setStrError({ message: `处置原因超过 ${kMaxTextBytes} 字节。`, hint: "", code: "" });
      return;
    }
    const bActivate = strAction === "activate";
    const bOk = await requestConfirm({
      strTitle: bActivate ? "激活修订草稿？" : "丢弃修订草稿？",
      strMessage: bActivate ? (
        <p>
          激活只把该修订设为当前任务要求；不会自动结项、不会停止设备，也不撤销已登记数据。
          旧版本保留为历史，执行单需要人工按新要求重新交接。
        </p>
      ) : (
        <p>
          丢弃只作废这份修订草稿；不会结项、不会停止设备，也不影响当前活动版本与已登记数据。
        </p>
      ),
      strConfirmLabel: bActivate ? "激活修订" : "丢弃草稿",
      strCancelLabel: "返回",
      bDanger: !bActivate,
      arrDetails: [
        { strLabel: "修订", strValue: `r${nTargetRevision}（${formatTaskRef(strTaskId, nTargetRevision)}）` },
        { strLabel: "原因", strValue: strReason },
      ],
    });
    if (!bOk || !bMountedRef.current || taskIdRef.current !== strTaskId) return;

    const strPath = `/v1/collection-tasks/${strTaskId}/revisions/${nTargetRevision}/${strAction}`;
    const jsBody = { expected_state_version: nStateVersion, reason: strReason };
    const intent = intentKey(mapIntentKeyRef.current, strPath, jsBody, () => crypto.randomUUID());
    bBusyRef.current = true;
    setBBusy(true);
    setStrError(null);
    setStrNote(null);
    try {
      if (!bMountedRef.current || taskIdRef.current !== strTaskId || apiRef.current !== api) return;
      if (bActivate) {
        await new CollectionTaskApi(api).activateRevision(strTaskId, nTargetRevision, jsBody, intent.key);
      } else {
        await new CollectionTaskApi(api).discardRevision(strTaskId, nTargetRevision, jsBody, intent.key);
      }
      if (!bMountedRef.current || taskIdRef.current !== strTaskId || apiRef.current !== api) return;
      mapIntentKeyRef.current.delete(intent.fingerprint);
      setStrActionReason("");
      fnSelectRevision(null);
      await fnReloadTask();
      await loadRevisions();
      if (!bMountedRef.current || taskIdRef.current !== strTaskId) return;
      setStrNote(bActivate
        ? `修订 r${nTargetRevision} 已设为当前要求；修订仅改变要求，不代表结项或设备停止。`
        : `修订草稿 r${nTargetRevision} 已丢弃；当前活动版本未改变。`);
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTaskId) setStrError(describeFailure(err));
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTaskId) {
        bBusyRef.current = false;
        setBBusy(false);
      }
    }
  }

  if (!bEnabled) return null;

  const strTaskStatus = text(jsView.status);
  const strTaskTitle = text(jsView.task_id) || text(activeDetail.task_id);
  const strSceneTitle = text(jsView.scene_id) || text(activeDetail.scene_id);

  return (
    <section className={`card ${styles.revisionSection}`} aria-labelledby={`${idPrefix}-revisions`}>
      <div className={styles.sectionHead}>
        <h3 id={`${idPrefix}-revisions`} className={styles.subHead}>任务修订</h3>
        <div className={styles.revisionActions}>
          <button type="button" onClick={() => { void loadRevisions(); void fnReloadTask(); }} disabled={bListLoading}>
            {bListLoading ? "刷新中…" : "刷新修订"}
          </button>
          {bCanWrite && (
            <button type="button" onClick={openCreate} disabled={!bCreateAllowed || bBusy}
              title={bCreateAllowed ? undefined : strCreateBlockedHint}>
              起草修订
            </button>
          )}
          {nViewRevision !== null && (
            <button type="button" onClick={() => fnSelectRevision(null)}>返回当前版本</button>
          )}
        </div>
      </div>
      <p className={styles.footnote}>
        修订只改变任务要求；不会自动结项、不会停止设备，也不撤销已登记数据。
        当前活动版本使用下方正常详情；历史版本与草稿只在这里只读查看/显式处置。
      </p>

      {strListError !== null && <ErrorBlock failure={strListError} fnRetry={() => void loadRevisions()} />}

      <div className={styles.revisionStrip} role="group" aria-label="任务修订列表">
        {bListLoading && optList === null && <span className={styles.muted}>正在读取修订…</span>}
        {optList !== null && optList.items.length === 0 && (
          <span className={styles.muted}>还没有修订记录；当前详情是基础版本。</span>
        )}
        {optList?.items.map((item: CollectionRevisionItem) => {
          const bSelected = nViewRevision === null ? item.revision === nActive : item.revision === nViewRevision;
          return (
            <button
              key={item.revision}
              type="button"
              className={`${styles.revisionChip}${bSelected ? ` ${styles.revisionChipActive}` : ""}`}
              aria-pressed={bSelected}
              title={revisionChangeReasonText(item.change_reason) || undefined}
              onClick={() => fnSelectRevision(item.revision === nActive ? null : item.revision)}
            >
              <span className={styles.revisionChipHead}>
                <span className={styles.revisionChipTitle}>r{item.revision}</span>
                <Badge tone={revisionStatusTone(item.status)}>{revisionStatusLabel(item.status)}</Badge>
              </span>
              {item.change_reason !== "" && (
                <span className={styles.revisionChipReason}>{revisionChangeReasonText(item.change_reason)}</span>
              )}
            </button>
          );
        })}
      </div>

      {bCreateOpen && (
        <div className={styles.revisionCreate}>
          <div className={styles.sectionHead}>
            <h4 className={styles.subHead}>起草修订</h4>
            <button type="button" onClick={closeCreate} disabled={bBusy}>收起</button>
          </div>
          <p className={styles.footnote}>
            只填写本次要改的字段；空字段不提交，目标数量不会从当前版本复制。
            创建后先保存为草稿，需显式激活。
          </p>
          <form className={styles.formGrid} onSubmit={(e) => { e.preventDefault(); void createRevision(); }}>
            <div className={styles.field}>
              <label htmlFor={`${idPrefix}-rev-task`}>任务编号（可选）</label>
              <input id={`${idPrefix}-rev-task`} value={draft.task_id}
                onChange={(e) => setDraftField({ task_id: e.target.value })}
                aria-invalid={jsFieldErrors.task_id !== undefined || undefined}
                aria-describedby={`${idPrefix}-rev-task-err`} autoComplete="off" spellCheck={false} />
              <FieldError id={`${idPrefix}-rev-task-err`} strError={jsFieldErrors.task_id} />
            </div>
            <div className={styles.field}>
              <label htmlFor={`${idPrefix}-rev-scene`}>场景编号（可选）</label>
              <input id={`${idPrefix}-rev-scene`} value={draft.scene_id}
                onChange={(e) => setDraftField({ scene_id: e.target.value })}
                aria-invalid={jsFieldErrors.scene_id !== undefined || undefined}
                aria-describedby={`${idPrefix}-rev-scene-err`} autoComplete="off" spellCheck={false} />
              <FieldError id={`${idPrefix}-rev-scene-err`} strError={jsFieldErrors.scene_id} />
            </div>
            <div className={`${styles.field} ${styles.fieldWide}`}>
              <label htmlFor={`${idPrefix}-rev-instr`}>真实指令（可选）</label>
              <textarea id={`${idPrefix}-rev-instr`} rows={2} value={draft.instruction}
                onChange={(e) => setDraftField({ instruction: e.target.value })}
                aria-invalid={jsFieldErrors.instruction !== undefined || undefined}
                aria-describedby={`${idPrefix}-rev-instr-hint ${idPrefix}-rev-instr-err`} />
              <div className={styles.fieldMeta} id={`${idPrefix}-rev-instr-hint`}>
                只填要改的原文；留空表示不提交该字段。
              </div>
              <FieldError id={`${idPrefix}-rev-instr-err`} strError={jsFieldErrors.instruction} />
            </div>
            <div className={styles.field}>
              <label htmlFor={`${idPrefix}-rev-target`}>目标合格数（可选）</label>
              <input id={`${idPrefix}-rev-target`} type="number" min={1} step={1} inputMode="numeric"
                value={draft.target_count}
                onChange={(e) => setDraftField({ target_count: e.target.value === "" ? "" : Number(e.target.value) })}
                aria-invalid={jsFieldErrors.target_count !== undefined || undefined}
                aria-describedby={`${idPrefix}-rev-target-hint ${idPrefix}-rev-target-err`} />
              <div className={styles.fieldMeta} id={`${idPrefix}-rev-target-hint`}>
                留空不提交；不会从当前版本复制数量。
              </div>
              <FieldError id={`${idPrefix}-rev-target-err`} strError={jsFieldErrors.target_count} />
            </div>
            <div className={styles.field}>
              <label htmlFor={`${idPrefix}-rev-owner`}>负责人（可选）</label>
              <input id={`${idPrefix}-rev-owner`} value={draft.owner_id}
                onChange={(e) => setDraftField({ owner_id: e.target.value })}
                aria-invalid={jsFieldErrors.owner_id !== undefined || undefined}
                aria-describedby={`${idPrefix}-rev-owner-err`} autoComplete="off" spellCheck={false} />
              <FieldError id={`${idPrefix}-rev-owner-err`} strError={jsFieldErrors.owner_id} />
            </div>
            <div className={`${styles.field} ${styles.fieldWide}`}>
              <label htmlFor={`${idPrefix}-rev-reason`}>修订原因<span className={styles.req} aria-hidden="true"> *</span></label>
              <textarea id={`${idPrefix}-rev-reason`} rows={2} value={draft.reason}
                onChange={(e) => setDraftField({ reason: e.target.value })}
                aria-invalid={jsFieldErrors.reason !== undefined || undefined}
                aria-describedby={`${idPrefix}-rev-reason-hint ${idPrefix}-rev-reason-err`} />
              <div className={styles.fieldMeta} id={`${idPrefix}-rev-reason-hint`}>
                说明为什么需要新要求。<span>{byteLength(draft.reason)} / {kMaxTextBytes} 字节</span>
              </div>
              <FieldError id={`${idPrefix}-rev-reason-err`} strError={jsFieldErrors.reason} />
            </div>
            {jsFieldErrors._form !== undefined && (
              <div className={`${styles.field} ${styles.fieldWide}`}>
                <p className={styles.fieldError} role="alert">{jsFieldErrors._form}</p>
              </div>
            )}
            <div className={`${styles.field} ${styles.fieldWide}`}>
              <div className={styles.formActions}>
                <button type="submit" className="primary" disabled={!bCreateAllowed || bBusy}>
                  {bBusy ? "创建中…" : "创建修订草稿"}
                </button>
                <span className={styles.muted}>
                  {bCreateAllowed ? "创建后仍是草稿，需显式激活。" : strCreateBlockedHint}
                </span>
              </div>
            </div>
          </form>
        </div>
      )}

      <ErrorBlock
        failure={strError}
        fnRetry={
          strError?.code === "version_conflict" || strError?.code === "state_version_conflict"
            ? () => {
              setStrError(null);
              setStrNote(null);
              void fnReloadTask();
              void loadRevisions();
            }
            : undefined
        }
      />
      {strNote !== null && <p className={styles.note} role="status">{strNote}</p>}

      {nViewRevision !== null && (
        <div className={styles.revisionHistory}>
          {bViewLoading && <p className={styles.muted}>正在读取修订 r{strViewRevision}…</p>}
          {strViewError !== null && <ErrorBlock failure={strViewError} fnRetry={() => void loadView(nViewRevision)} />}
          {optViewDetail !== null && (
            <>
              <div className={styles.detailHead}>
                <div className={styles.detailTitle}>
                  <h4>
                    {strTaskTitle || "（任务缺失）"} <span className={styles.boardSep}>/</span> {strSceneTitle || "（场景缺失）"}
                  </h4>
                  <div className={styles.detailBadges}>
                    <Badge tone={revisionStatusTone(strRevisionStatus)}>{revisionStatusLabel(strRevisionStatus)}</Badge>
                    <span className={styles.muted}>{formatTaskRef(strTaskId, nViewRevision)}</span>
                    {strTaskStatus !== "" && (
                      <span className={styles.muted}>任务状态 {statusLabel(strTaskStatus)}</span>
                    )}
                  </div>
                </div>
                <button type="button" onClick={() => fnSelectRevision(null)}>返回当前版本</button>
              </div>

              <dl className={styles.metaGrid}>
                <div className={styles.metaRow}>
                  <dt>真实指令</dt>
                  <dd><span className={styles.instruction}>{text(jsView.instruction) || "（缺失）"}</span></dd>
                </div>
                <div className={styles.metaRow}>
                  <dt>目标 / 负责人</dt>
                  <dd>{countText(jsView.target_count)} / {text(jsView.owner_id) || "（缺失）"}</dd>
                </div>
                <div className={styles.metaRow}>
                  <dt>来源说明</dt>
                  <dd>{text(jsView.reason) || "（缺失）"}</dd>
                </div>
                {jsViewSource !== null && (
                  <div className={styles.metaRow}>
                    <dt>计划来源</dt>
                    <dd>
                      {jsViewSource.kind === "active_learning" && jsViewSource.plan_ref ? (
                        <span className={styles.planSourceInline}>
                          <CopyableId value={jsViewSource.plan_ref.plan_id} label="计划" head={16} />
                          <span className={styles.muted} title={jsViewSource.plan_ref.sha256}>
                            r{jsViewSource.plan_ref.revision}
                            {" · "}摘要 {jsViewSource.plan_ref.sha256.slice(0, 12)}…
                          </span>
                          {jsViewSource.group && (
                            <span className={styles.muted}>
                              {" · "}分组 {jsViewSource.group.task_id} / {jsViewSource.group.scene_id}
                              {" · "}复采目标 {jsViewSource.group.recollection_target}
                            </span>
                          )}
                          <a href="#active-learning" title="打开主动学习页面；计划/版本仍需在该页手动选择">打开主动学习</a>
                        </span>
                      ) : (
                        <span className={styles.muted}>{jsViewSource.kind}（缺少权威计划引用）</span>
                      )}
                    </dd>
                  </div>
                )}
                <div className={styles.metaRow}>
                  <dt>确认时间</dt>
                  <dd>{text(jsView.confirmed_at) !== "" ? formatTime(text(jsView.confirmed_at)) : "未确认"}</dd>
                </div>
                {jsSelectedItem?.change_reason !== undefined && jsSelectedItem.change_reason !== "" && (
                  <div className={styles.metaRow}>
                    <dt>修订原因</dt>
                    <dd>{revisionChangeReasonText(jsSelectedItem.change_reason)}</dd>
                  </div>
                )}
              </dl>

              <div className={styles.refBar}>
                <RefValue
                  ref={readFixedRef(jsView.ref)}
                  strEmpty="该修订尚未冻结固定引用；草稿不能用于绑定 episode。"
                />
                <CopyableId value={strTaskId} label="任务编号" head={28} />
                <span className={styles.refTime}>修订 r{nViewRevision}</span>
              </div>

              {!bDraftView && (
                <>
                  <div className={styles.countsBlock}>
                    <div className={styles.sectionHead}>
                      <h4 className={styles.subHead}>该修订的核算</h4>
                      <p className={styles.muted}>服务端按该修订范围与当前证据核算，不是旧版本封存时点的快照。</p>
                    </div>
                    <dl className={styles.countGrid}>
                      {kCountRows.map((row) => (
                        <div key={row.key} className={styles.countCell} title={row.hint}>
                          <dt>{row.label}</dt>
                          <dd>{countText(jsViewCounts[row.key as keyof CollectionCounts])}</dd>
                        </div>
                      ))}
                    </dl>
                    <p className={styles.footnote}>
                      该修订登记结果：交付 {jsViewRollup.delivered} / 共 {jsViewRollup.total}
                      {" · "}合格 {jsViewRollup.qualified} · 待处理 {jsViewRollup.pending}
                      {" · "}拒绝 {jsViewRollup.rejected} · 排除 {jsViewRollup.excluded}
                      {jsViewRollup.unknown > 0 ? ` · 未识别 ${jsViewRollup.unknown}` : ""}
                    </p>
                  </div>

                  {arrViewOrders.length > 0 && (
                    <div className={styles.subBlock}>
                      <div className={styles.sectionHead}>
                        <h4 className={styles.subHead}>该修订的执行单 · {arrViewOrders.length}</h4>
                        <p className={styles.muted}>只读平台记录；不代表远端设备当前状态。</p>
                      </div>
                      <div className={styles.tableWrap}>
                        <table className={styles.table}>
                          <thead>
                            <tr>
                              <th scope="col">执行单</th>
                              <th scope="col">操作员 / 机器人</th>
                              <th scope="col" className={styles.num}>分配</th>
                              <th scope="col">状态</th>
                            </tr>
                          </thead>
                          <tbody>
                            {arrViewOrders.map((rawOrder, nIndex) => {
                              const jsOrder = obj(rawOrder);
                              const strOrderId = text(jsOrder.execution_order_id);
                              const strDisposition = dispositionLabel(text(jsOrder.disposition));
                              return (
                                <tr key={`${strOrderId}-${nIndex}`}>
                                  <td>
                                    <code className={styles.mono} title={strOrderId}>
                                      {formatOrderRef(strOrderId, num(obj(jsOrder.ref).revision))}
                                    </code>
                                  </td>
                                  <td>{text(jsOrder.operator_id) || "—"} / {text(jsOrder.robot_id) || "—"}</td>
                                  <td className={styles.num}>{countText(jsOrder.allocated_count)}</td>
                                  <td>
                                    <Badge tone={text(jsOrder.status) === "open" ? "blue" : "gray"}>
                                      {orderStatusLabel(text(jsOrder.status))}
                                    </Badge>
                                    {strDisposition !== "" && <span className={styles.muted}> · {strDisposition}</span>}
                                  </td>
                                </tr>
                              );
                            })}
                          </tbody>
                        </table>
                      </div>
                    </div>
                  )}

                  {arrViewEpisodes.length > 0 && (
                    <div className={styles.subBlock}>
                      <div className={styles.sectionHead}>
                        <h4 className={styles.subHead}>该修订的登记结果 · {arrViewEpisodes.length}</h4>
                        <p className={styles.muted}>只读登记结果；不替代 QC/审核的最终口径。</p>
                      </div>
                      <div className={styles.tableWrap}>
                        <table className={styles.table}>
                          <thead>
                            <tr>
                              <th scope="col">episode</th>
                              <th scope="col">交付</th>
                              <th scope="col">结论</th>
                              <th scope="col">证据</th>
                            </tr>
                          </thead>
                          <tbody>
                            {arrViewEpisodes.map((rawEpisode, nIndex) => {
                              const jsEpisode = obj(rawEpisode);
                              const strQualification = text(jsEpisode.qualification);
                              const jsQualification = kQualification[strQualification] ?? {
                                label: strQualification || "未知",
                                tone: "gray" as const,
                              };
                              return (
                                <tr key={`${text(jsEpisode.episode_id)}-${nIndex}`}>
                                  <td><CopyableId value={text(jsEpisode.episode_id)} head={24} /></td>
                                  <td>{jsEpisode.delivered === true ? "已交付" : "未完整交付"}</td>
                                  <td><Badge tone={jsQualification.tone}>{jsQualification.label}</Badge></td>
                                  <td className={styles.muted}>{observationLabel(text(jsEpisode.observation_status))}</td>
                                </tr>
                              );
                            })}
                          </tbody>
                        </table>
                      </div>
                    </div>
                  )}
                </>
              )}

              {bDraftView && (
                <p className={styles.footnote}>
                  该修订仍是草稿：这里只展示要求与固定引用，不展示核算/执行单/登记结果，也不会从旧版本复制数量。
                </p>
              )}

              {bDraftView ? (
                <div className={styles.revisionDraftActions}>
                  <div className={styles.sectionHead}>
                    <h4 className={styles.subHead}>草稿处置</h4>
                    <p className={styles.muted}>激活/丢弃都是显式动作；不会结项或停止设备。</p>
                  </div>
                  <div className={styles.field}>
                    <label htmlFor={`${idPrefix}-rev-action-reason`}>处置原因<span className={styles.req} aria-hidden="true"> *</span></label>
                    <textarea id={`${idPrefix}-rev-action-reason`} rows={2} value={strActionReason}
                      onChange={(e) => setStrActionReason(e.target.value)} disabled={!bDraftActionBase || bBusy}
                      aria-describedby={`${idPrefix}-rev-action-hint`} />
                    <div className={styles.fieldMeta} id={`${idPrefix}-rev-action-hint`}>
                      激活会切换当前要求；丢弃只作废这份草稿。草稿内容在创建时固定，
                      如需改字段请丢弃后重新起草；两者都不撤销已登记数据。
                    </div>
                  </div>
                  <div className={styles.formActions}>
                    <button type="button" className="primary" disabled={!bActivateAllowed || bBusy}
                      onClick={() => void draftAction("activate")}>
                      {bBusy ? "处理中…" : "激活为当前要求"}
                    </button>
                    <button type="button" className="danger" disabled={!bDiscardAllowed || bBusy}
                      onClick={() => void draftAction("discard")}>
                      丢弃草稿
                    </button>
                    <span className={styles.muted}>
                      {!bCanWrite ? "只读用户不能处置草稿。" :
                        nStateVersion === null ? "状态版本未知，先重新读取任务。" :
                          !bTaskRevisionWritable ? "只有确认或进行中的任务可以激活修订；丢弃草稿不受此限制。" :
                            nViewRevision !== null && nViewRevision <= nActive ? "只能激活比当前版本更新的修订；丢弃旧草稿不受此限制。" :
                              "激活后执行单仍需人工按新要求重新交接。"}
                    </span>
                  </div>
                </div>
              ) : (
                <p className={styles.footnote}>
                  历史修订只读；当前活动版本是 r{nActive}。本视图只展示该修订的要求与固定引用，
                  不从旧版本复制或推断当前验收计数；旧版本不会被改写，也不会自动结项或停止设备。
                </p>
              )}

              <ClosureEvidence api={api} strTaskId={strTaskId} arrClosures={arrViewClosures} />
            </>
          )}
        </div>
      )}

      {elConfirm}
    </section>
  );
}

export default RevisionSection;
