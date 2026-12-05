/**
 * 执行单生命周期（Phase 2B）的懒加载 UI：
 * - 按精确执行单 pin 读取替换链，旧单真实状态始终保留；
 * - 替换生成新执行单（旧 ref 走 `execution_order_ref`，执行单 id 只在路径）；
 * - 取消请求 / 取消确认分离展示，确认必须引用真实 `cancel_received` 回执；
 * - 缺 `cancel_request_id` 的旧回执不能确认；页面不生成候选、不声称设备停止。
 *
 * 只在服务器 `order_lifecycle_enabled === true` 且父页面渲染时加载。
 */

import { useCallback, useEffect, useId, useRef, useState, type ReactNode } from "react";
import { ApiClient, describeApiError, SpApiError } from "../api/client";
import { useConfirmAction } from "../components/ConfirmDialog";
import { CopyableId } from "../components/CopyableId";
import { readReturnReceipt, type ReturnReceipt } from "./handover";
import {
  buildCancelConfirmBody, buildCancelRequestBody, buildOrderReviseBody,
  cancelConfirmFormFromEvent, cancelReceivedChoices, cancelRequestGate,
  cancelStatusLabel, cancelStatusTone, defaultCancelRequestId,
  emptyCancelConfirmForm, emptyCancelRequestForm, isOrderId, isTransferId,
  kLegacyCancelContinuationNotice,
  orderBaseStatusLabel, orderBaseStatusTone, orderReviseFormFrom,
  readOrderRevisionList, reuseOrNewCancelRequestId, validateCancelConfirmForm,
  validateCancelRequestForm, validateOrderReviseForm,
  type CancelConfirmForm, type CancelReceivedChoice, type CancelRequestForm,
  type OrderReviseForm, type OrderRevisionItem, type OrderRevisionList,
} from "./orderLifecycle";
import { countText, coverageText, formatOrderRef, formatTime, intentKey, obj, refJson, text, type CollectionOrder, type CollectionTaskDetail, type FixedRef } from "./model";
import { CollectionTaskApi } from "./taskApi";
import styles from "../pages/collectionTask.module.css";

const kCodeHint: Record<string, string> = {
  state_version_conflict: "任务已被他人改动。重新读取后再决定。",
  version_conflict: "任务已被他人改动。重新读取后再决定。",
  invalid_state: "当前任务/执行单状态不接受这个动作。重新读取生命周期。",
  reference_mismatch: "执行单固定引用不匹配。按精确 pin 重新读取后再试。",
  order_superseded: "该执行单已被替换；旧单仍按精确 pin 保留，可查看或按允许的动作处置。",
  cancel_requested: "该执行单已有取消请求/确认，不能重复请求或替换。",
  cancel_conflict: "取消请求/回执不匹配。核对 request_id 与真实 cancel_received 事件。",
  idempotency_conflict: "同一幂等键的请求内容不同。重新读取后重新提交。",
  not_found: "任务或执行单不存在，或无权查看。",
  forbidden: "当前项目没有此权限，或登录状态已改变。",
  database_unavailable: "元数据尚未跟上主节点，请稍后重试。",
  cluster_version_too_old: "集群尚未全部支持该能力。",
  capacity_exceeded: "执行单数量或替换链超过上限。",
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

/** 固定引用完整 JSON 复制；缺失时只说明原因。 */
function RefValue({ ref, strEmpty }: { ref: FixedRef | null; strEmpty: string }) {
  const [bCopied, setBCopied] = useState(false);
  const timerRef = useRef(0);
  useEffect(() => () => window.clearTimeout(timerRef.current), []);
  const strJson = refJson(ref);
  if (strJson === null) return <span className={styles.refMissing}><span>{strEmpty}</span></span>;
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
      <span className={styles.refLabel}>执行单固定引用 JSON</span>
      <code className={styles.refCode} title={strJson}>{strJson.replace(/\s+/g, " ")}</code>
      <button type="button" className={styles.copyBtn} aria-label="复制执行单固定引用 JSON" title={strJson} onClick={() => void copy()}>
        {bCopied ? "已复制" : "复制 JSON"}
      </button>
      <span role="status" aria-live="polite" className={styles.srOnly}>{bCopied ? "执行单固定引用已复制到剪贴板" : ""}</span>
    </span>
  );
}

export interface OrderLifecycleSectionProps {
  api: ApiClient;
  strTaskId: string;
  activeDetail: CollectionTaskDetail;
  nStateVersion: number | null;
  /** 当前活动任务详情里的执行单；旧单通过精确 pin 输入读取。 */
  arrOrders: readonly CollectionOrder[];
  /** 已包含项目写权限与 order_lifecycle_enabled。 */
  bCanWrite: boolean;
  /** 服务器能力；父页面只在 true 时渲染。 */
  bEnabled: boolean;
  /** 写入后回读活动详情与任务状态版本。 */
  fnReloadTask: () => void | Promise<void>;
}

/**
 * 执行单替换链与取消生命周期。
 *
 * - 替换/请求取消/确认取消都以当前活动状态版本做 CAS；
 * - 所有写请求用意图级幂等键，网络超时重试沿用同一键；
 * - 取消确认必须来自真实返回回执的 `cancel_received`，或由用户显式填写并由后端核对。
 */
export function OrderLifecycleSection({
  api, strTaskId, activeDetail, nStateVersion, arrOrders, bCanWrite, bEnabled, fnReloadTask,
}: OrderLifecycleSectionProps) {
  const idPrefix = useId();
  const { elConfirm, request: requestConfirm } = useConfirmAction();

  const strFirstOrder = text(arrOrders[0]?.execution_order_id);
  const [strSelectedOrderId, setStrSelectedOrderId] = useState(strFirstOrder);
  const [strExactOrderId, setStrExactOrderId] = useState(strFirstOrder);
  const [optList, setOptList] = useState<OrderRevisionList | null>(null);
  const [strListError, setStrListError] = useState<Failure | null>(null);
  const [bListLoading, setBListLoading] = useState(false);
  const [strActionOrderId, setStrActionOrderId] = useState("");

  const [bReviseOpen, setBReviseOpen] = useState(false);
  const [reviseForm, setReviseForm] = useState<OrderReviseForm>({
    operator_id: "", robot_id: "", allocated_count: "", planned_start_at: "", planned_end_at: "", reason: "",
  });
  const [jsReviseErrors, setJsReviseErrors] = useState<Record<string, string>>({});

  const [bCancelRequestOpen, setBCancelRequestOpen] = useState(false);
  const [cancelRequestForm, setCancelRequestForm] = useState<CancelRequestForm>({ request_id: "", reason: "" });
  const [jsCancelRequestErrors, setJsCancelRequestErrors] = useState<Record<string, string>>({});

  const [bCancelConfirmOpen, setBCancelConfirmOpen] = useState(false);
  const [cancelConfirmForm, setCancelConfirmForm] = useState<CancelConfirmForm>(emptyCancelConfirmForm);
  const [jsCancelConfirmErrors, setJsCancelConfirmErrors] = useState<Record<string, string>>({});
  const [strReturnTransferId, setStrReturnTransferId] = useState("");
  const [optReceipt, setOptReceipt] = useState<ReturnReceipt | null>(null);
  const [bReceiptLoading, setBReceiptLoading] = useState(false);
  const [strReceiptError, setStrReceiptError] = useState<Failure | null>(null);
  const [strSelectedChoiceKey, setStrSelectedChoiceKey] = useState("");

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
  const nReceiptTokenRef = useRef(0);
  const mapIntentKeyRef = useRef(new Map<string, string>());

  useEffect(() => {
    bMountedRef.current = true;
    return () => { bMountedRef.current = false; };
  }, []);

  const loadOrders = useCallback(async (strOrderId: string) => {
    if (!isOrderId(strOrderId)) {
      setOptList(null);
      setStrListError({ message: "执行单编号必须是 32 位小写十六进制。", hint: "使用列表中的编号或粘贴精确 pin。", code: "" });
      return;
    }
    const strTask = strTaskId;
    const nToken = ++nListTokenRef.current;
    setBListLoading(true);
    setStrListError(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).listOrderRevisions(strTask, strOrderId);
      if (!bMountedRef.current || taskIdRef.current !== strTask ||
          apiRef.current !== api || nListTokenRef.current !== nToken) return;
      const parsed = readOrderRevisionList(jsRaw);
      setOptList(parsed);
      setStrActionOrderId((prev) => {
        if (parsed.items.some((item) => item.execution_order_id === prev)) return prev;
        if (parsed.items.some((item) => item.execution_order_id === strOrderId)) return strOrderId;
        return parsed.items[0]?.execution_order_id ?? "";
      });
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nListTokenRef.current === nToken) {
        setOptList(null);
        setStrListError(describeFailure(err));
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) setBListLoading(false);
    }
  }, [api, strTaskId]);

  // 首次打开或新加入当前执行单时给出一个真实默认选择；旧 pin 选择不被覆盖。
  useEffect(() => {
    if (strSelectedOrderId !== "" || arrOrders.length === 0) return;
    const strFirst = text(arrOrders[0]?.execution_order_id);
    if (strFirst === "") return;
    setStrSelectedOrderId(strFirst);
    setStrExactOrderId(strFirst);
    setStrActionOrderId(strFirst);
  }, [arrOrders, strSelectedOrderId]);

  useEffect(() => {
    nListTokenRef.current += 1;
    nReceiptTokenRef.current += 1;
    setOptList(null);
    setStrListError(null);
    setOptReceipt(null);
    setStrReceiptError(null);
    setStrSelectedChoiceKey("");
    if (strSelectedOrderId === "") return;
    void loadOrders(strSelectedOrderId);
  }, [loadOrders, strSelectedOrderId]);

  useEffect(() => {
    nReceiptTokenRef.current += 1;
    setBReviseOpen(false);
    setBCancelRequestOpen(false);
    setBCancelConfirmOpen(false);
    setOptReceipt(null);
    setStrReceiptError(null);
    setStrSelectedChoiceKey("");
    setStrError(null);
  }, [strActionOrderId]);

  const jsActionItem = optList?.items.find((item) => item.execution_order_id === strActionOrderId) ??
    optList?.items.find((item) => item.execution_order_id === strSelectedOrderId) ??
    optList?.items[0] ??
    null;
  const bTaskInProgress = activeDetail.status === "in_progress";
  const bTaskPendingAcceptance = activeDetail.status === "pending_acceptance";
  // 待验收仍可确认取消回执/补登记取消请求；替换执行单要等返回进行中。
  const bWrite = bCanWrite && (bTaskInProgress || bTaskPendingAcceptance) && nStateVersion !== null;
  const bReviseWrite = bWrite && bTaskInProgress;
  const bActionRefValid = jsActionItem?.ref !== null && jsActionItem?.ref !== undefined;
  const bCanReplace = bReviseWrite && jsActionItem !== null && bActionRefValid &&
    jsActionItem.task_revision === activeDetail.revision &&
    jsActionItem.superseded !== true && jsActionItem.cancel_status === "none";
  const jsCancelRequestGate = cancelRequestGate(jsActionItem, bWrite);
  const bCanRequestCancel = jsCancelRequestGate.allowed;
  const bLegacyUnconfirmedCancellation = jsCancelRequestGate.continuation;
  const bCanConfirmCancel = bWrite && jsActionItem !== null && bActionRefValid &&
    jsActionItem.cancel_status === "requested" && jsActionItem.cancel_request_id !== "";
  const bMissingCancelRequestId = jsActionItem?.cancel_status === "requested" && jsActionItem.cancel_request_id === "";

  function closeForms() {
    setBReviseOpen(false);
    setBCancelRequestOpen(false);
    setBCancelConfirmOpen(false);
  }

  function selectOrder(strOrderId: string) {
    if (bBusyRef.current) return;
    if (!isOrderId(strOrderId)) {
      setStrError({ message: "执行单编号必须是 32 位小写十六进制。", hint: "", code: "" });
      return;
    }
    nListTokenRef.current += 1;
    nReceiptTokenRef.current += 1;
    setStrSelectedOrderId(strOrderId);
    setStrExactOrderId(strOrderId);
    setStrActionOrderId(strOrderId);
    closeForms();
    setStrError(null);
    setStrNote(null);
    setOptReceipt(null);
    setStrReceiptError(null);
    setStrSelectedChoiceKey("");
  }

  function clearSelection() {
    if (bBusyRef.current) return;
    nListTokenRef.current += 1;
    nReceiptTokenRef.current += 1;
    setStrSelectedOrderId("");
    setStrExactOrderId("");
    setStrActionOrderId("");
    setOptList(null);
    setStrListError(null);
    closeForms();
    setStrError(null);
    setStrNote(null);
    setOptReceipt(null);
    setStrReceiptError(null);
    setStrSelectedChoiceKey("");
  }

  function loadExactOrder() {
    selectOrder(strExactOrderId.trim());
  }

  function openRevise() {
    if (!bCanReplace || jsActionItem === null) return;
    closeForms();
    setBReviseOpen(true);
    setReviseForm(orderReviseFormFrom(jsActionItem));
    setJsReviseErrors({});
    setStrError(null);
    setStrNote(null);
  }

  function openCancelRequest() {
    if (!bCanRequestCancel || jsActionItem === null) return;
    closeForms();
    setBCancelRequestOpen(true);
    setCancelRequestForm(emptyCancelRequestForm(reuseOrNewCancelRequestId(null)));
    setJsCancelRequestErrors({});
    setStrError(null);
    setStrNote(null);
  }

  function openCancelConfirm() {
    if (!bCanConfirmCancel || jsActionItem === null) return;
    closeForms();
    nReceiptTokenRef.current += 1;
    setBCancelConfirmOpen(true);
    setCancelConfirmForm(emptyCancelConfirmForm());
    setJsCancelConfirmErrors({});
    setStrReturnTransferId("");
    setOptReceipt(null);
    setStrReceiptError(null);
    setStrSelectedChoiceKey("");
    setStrError(null);
    setStrNote(null);
  }

  async function loadReceipt() {
    const strTransfer = strReturnTransferId.trim();
    if (!isTransferId(strTransfer)) {
      setStrReceiptError({ message: "transfer_id 格式无效。", hint: "使用返回包的 1–64 位字母、数字、- 或 _。", code: "" });
      return;
    }
    const strTask = strTaskId;
    const nToken = ++nReceiptTokenRef.current;
    setBReceiptLoading(true);
    setStrReceiptError(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).getReturn(strTask, strTransfer);
      if (!bMountedRef.current || taskIdRef.current !== strTask ||
          apiRef.current !== api || nReceiptTokenRef.current !== nToken) return;
      const receipt = readReturnReceipt(jsRaw);
      if (receipt === null) {
        setStrReceiptError({ message: "服务端返回的回执无法识别。", hint: "", code: "" });
        return;
      }
      setOptReceipt(receipt);
      setStrSelectedChoiceKey("");
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nReceiptTokenRef.current === nToken) {
        setStrReceiptError(describeFailure(err));
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) setBReceiptLoading(false);
    }
  }

  function useCancelChoice(choice: CancelReceivedChoice) {
    if (!choice.usable || jsActionItem === null || choice.requestId !== jsActionItem.cancel_request_id) return;
    setCancelConfirmForm((prev) => ({
      ...cancelConfirmFormFromEvent(choice.event),
      reason: prev.reason,
    }));
    setJsCancelConfirmErrors({});
    setStrSelectedChoiceKey(`${choice.event.recordId}|${choice.requestId}`);
  }

  function setCancelConfirmField(patch: Partial<CancelConfirmForm>) {
    setCancelConfirmForm((prev) => ({ ...prev, ...patch }));
    setStrSelectedChoiceKey("");
  }

  function setReturnTransferInput(strValue: string) {
    nReceiptTokenRef.current += 1;
    setStrReturnTransferId(strValue);
    setOptReceipt(null);
    setStrReceiptError(null);
    setStrSelectedChoiceKey("");
  }

  async function submitRevise() {
    if (!bCanReplace || jsActionItem === null || jsActionItem.ref === null ||
        nStateVersion === null || bBusyRef.current) return;
    const check = validateOrderReviseForm(reviseForm);
    setJsReviseErrors(check.fields);
    if (!check.ok) {
      setStrError({ message: "替换执行单的信息还不完整。", hint: "", code: "" });
      return;
    }
    const strOrder = jsActionItem.execution_order_id;
    const strTask = strTaskId;
    const jsBody = buildOrderReviseBody(jsActionItem.ref, reviseForm, nStateVersion);
    const bOk = await requestConfirm({
      strTitle: "替换执行单？",
      strMessage: (
        <p>
          会生成一张新执行单并把旧单标记为已被替换；旧单的真实状态与历史仍保留。
          不会自动停止设备，也不会改写已登记数据。
        </p>
      ),
      strConfirmLabel: "替换执行单",
      strCancelLabel: "返回检查",
      bDanger: true,
      arrDetails: [
        { strLabel: "旧执行单", strValue: formatOrderRef(strOrder, jsActionItem.ref.revision) },
        { strLabel: "新操作员 / 机器人", strValue: `${jsBody.operator_id} / ${jsBody.robot_id}` },
        { strLabel: "分配数量", strValue: String(jsBody.allocated_count) },
      ],
    });
    if (!bOk || !bMountedRef.current || taskIdRef.current !== strTask) return;

    const strPath = `/v1/collection-tasks/${strTask}/orders/${strOrder}/revisions`;
    const intent = intentKey(mapIntentKeyRef.current, strPath, jsBody, () => crypto.randomUUID());
    bBusyRef.current = true;
    setBBusy(true);
    setStrError(null);
    setStrNote(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).reviseOrder(strTask, strOrder, jsBody, intent.key);
      if (!bMountedRef.current || taskIdRef.current !== strTask || apiRef.current !== api) return;
      mapIntentKeyRef.current.delete(intent.fingerprint);
      const strNewOrderId = text(obj(jsRaw).execution_order_id);
      closeForms();
      setStrNote(strNewOrderId !== ""
        ? `已替换为 ${formatOrderRef(strNewOrderId)}；旧单仍按精确 pin 保留在替换链中。`
        : "执行单已替换；替换链已刷新，旧单状态保留。");
      if (isOrderId(strNewOrderId)) {
        setStrSelectedOrderId(strNewOrderId);
        setStrExactOrderId(strNewOrderId);
        setStrActionOrderId(strNewOrderId);
      }
      await fnReloadTask();
      await loadOrders(isOrderId(strNewOrderId) ? strNewOrderId : strOrder);
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask) setStrError(describeFailure(err));
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) {
        bBusyRef.current = false;
        setBBusy(false);
      }
    }
  }

  async function submitCancelRequest() {
    if (!bCanRequestCancel || jsActionItem === null || jsActionItem.ref === null ||
        nStateVersion === null || bBusyRef.current) return;
    const check = validateCancelRequestForm(cancelRequestForm);
    setJsCancelRequestErrors(check.fields);
    if (!check.ok) {
      setStrError({ message: "取消请求的信息还不完整。", hint: "", code: "" });
      return;
    }
    const strOrder = jsActionItem.execution_order_id;
    const strTask = strTaskId;
    const jsBody = buildCancelRequestBody(jsActionItem.ref, cancelRequestForm, nStateVersion);
    const bOk = await requestConfirm({
      strTitle: "登记取消请求？",
      strMessage: (
        <p>
          只登记平台侧取消请求，等待执行方回执；不代表机器人已停止或取消已确认。
          旧执行单若仍可处置，也按精确 pin 单独记录。
        </p>
      ),
      strConfirmLabel: "登记请求",
      strCancelLabel: "返回",
      arrDetails: [
        { strLabel: "执行单", strValue: formatOrderRef(strOrder, jsActionItem.ref.revision) },
        { strLabel: "request_id", strValue: jsBody.request_id },
      ],
    });
    if (!bOk || !bMountedRef.current || taskIdRef.current !== strTask) return;

    const strPath = `/v1/collection-tasks/${strTask}/orders/${strOrder}/cancel-request`;
    const intent = intentKey(mapIntentKeyRef.current, strPath, jsBody, () => crypto.randomUUID());
    bBusyRef.current = true;
    setBBusy(true);
    setStrError(null);
    setStrNote(null);
    try {
      await new CollectionTaskApi(api).requestOrderCancel(strTask, strOrder, jsBody, intent.key);
      if (!bMountedRef.current || taskIdRef.current !== strTask || apiRef.current !== api) return;
      mapIntentKeyRef.current.delete(intent.fingerprint);
      closeForms();
      setStrNote(`取消请求 ${jsBody.request_id} 已登记；等待执行方 cancel_received 回执，不是停止证明。`);
      await fnReloadTask();
      await loadOrders(strOrder);
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask) setStrError(describeFailure(err));
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) {
        bBusyRef.current = false;
        setBBusy(false);
      }
    }
  }

  async function submitCancelConfirm() {
    if (!bCanConfirmCancel || jsActionItem === null || jsActionItem.ref === null ||
        nStateVersion === null || bBusyRef.current) return;
    const strRequestId = jsActionItem.cancel_request_id;
    if (strRequestId === "") {
      setStrError({ message: "缺少 cancel_request_id，不能确认取消。", hint: "先核对原始取消请求/回执。", code: "" });
      return;
    }
    const check = validateCancelConfirmForm(cancelConfirmForm);
    setJsCancelConfirmErrors(check.fields);
    if (!check.ok) {
      setStrError({ message: "取消确认的信息还不完整。", hint: "", code: "" });
      return;
    }
    const strOrder = jsActionItem.execution_order_id;
    const strTask = strTaskId;
    const jsBody = buildCancelConfirmBody(jsActionItem.ref, strRequestId, cancelConfirmForm, nStateVersion);
    const bOk = await requestConfirm({
      strTitle: "确认取消回执？",
      strMessage: (
        <p>
          只确认执行方已持久化的 cancel_received 回执事实；不会把平台侧记录当成机器人已停止，
          也不改写已交付/已登记数据。旧执行单仍按精确 pin 保留。
        </p>
      ),
      strConfirmLabel: "确认取消",
      strCancelLabel: "返回核对",
      bDanger: true,
      arrDetails: [
        { strLabel: "执行单", strValue: formatOrderRef(strOrder, jsActionItem.ref.revision) },
        { strLabel: "request_id", strValue: strRequestId },
        { strLabel: "回执 record_id", strValue: jsBody.cancel_record_id },
      ],
    });
    if (!bOk || !bMountedRef.current || taskIdRef.current !== strTask) return;

    const strPath = `/v1/collection-tasks/${strTask}/orders/${strOrder}/cancel-confirm`;
    const intent = intentKey(mapIntentKeyRef.current, strPath, jsBody, () => crypto.randomUUID());
    bBusyRef.current = true;
    setBBusy(true);
    setStrError(null);
    setStrNote(null);
    try {
      await new CollectionTaskApi(api).confirmOrderCancel(strTask, strOrder, jsBody, intent.key);
      if (!bMountedRef.current || taskIdRef.current !== strTask || apiRef.current !== api) return;
      mapIntentKeyRef.current.delete(intent.fingerprint);
      closeForms();
      setStrNote("取消回执已确认；平台记录的是执行方事实，不表示设备已停止。");
      await fnReloadTask();
      await loadOrders(strOrder);
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask) setStrError(describeFailure(err));
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) {
        bBusyRef.current = false;
        setBBusy(false);
      }
    }
  }

  if (!bEnabled) return null;

  const arrCurrentOrders = arrOrders.filter((order) => text(order.execution_order_id) !== "");
  const arrChoices = cancelReceivedChoices(optReceipt);
  const bSelectedPinOld = strSelectedOrderId !== "" &&
    !arrCurrentOrders.some((order) => text(order.execution_order_id) === strSelectedOrderId);

  return (
    <div className={styles.orderLifecycle} aria-labelledby={`${idPrefix}-order-lifecycle`}>
      <div className={styles.sectionHead}>
        <h4 id={`${idPrefix}-order-lifecycle`} className={styles.subHead}>执行单生命周期</h4>
        <p className={styles.muted}>
          替换/取消只记录平台事实；旧执行单状态保留，取消确认不是机器人停止证明。
        </p>
      </div>

      <div className={styles.lookupRow}>
        <div className={styles.field}>
          <label htmlFor={`${idPrefix}-current-order`}>当前执行单</label>
          <select
            id={`${idPrefix}-current-order`}
            value={strSelectedOrderId}
            disabled={bBusy}
            onChange={(e) => {
              if (e.target.value === "") clearSelection();
              else selectOrder(e.target.value);
            }}
          >
            <option value="">选择当前执行单</option>
            {arrCurrentOrders.map((order) => {
              const strId = text(order.execution_order_id);
              return (
                <option key={strId} value={strId}>
                  {formatOrderRef(strId, order.ref?.revision ?? null)} · {text(order.operator_id) || "—"}
                </option>
              );
            })}
            {bSelectedPinOld && (
              <option value={strSelectedOrderId}>{formatOrderRef(strSelectedOrderId)}（精确 pin 旧单）</option>
            )}
          </select>
        </div>
        <div className={styles.field}>
          <label htmlFor={`${idPrefix}-exact-order`}>精确执行单编号</label>
          <input
            id={`${idPrefix}-exact-order`}
            value={strExactOrderId}
            onChange={(e) => setStrExactOrderId(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === "Enter") {
                e.preventDefault();
                loadExactOrder();
              }
            }}
            placeholder="32 位小写十六进制；可粘贴旧单"
            autoComplete="off"
            spellCheck={false}
            disabled={bBusy}
          />
        </div>
        <button type="button" onClick={loadExactOrder} disabled={bBusy || !isOrderId(strExactOrderId.trim())}>
          载入生命周期
        </button>
        <button type="button" onClick={() => void loadOrders(strSelectedOrderId)} disabled={bBusy || bListLoading || strSelectedOrderId === ""}>
          {bListLoading ? "读取中…" : "刷新"}
        </button>
      </div>

      <ErrorBlock failure={strListError} fnRetry={strSelectedOrderId !== "" ? () => void loadOrders(strSelectedOrderId) : undefined} />
      {bListLoading && optList === null && <p className={styles.muted}>正在读取执行单替换链…</p>}
      {!bListLoading && strListError === null && strSelectedOrderId === "" && (
        <p className={styles.muted}>从当前执行单选择，或粘贴旧执行单的精确编号查看替换链。</p>
      )}

      {optList !== null && optList.items.length > 0 && (
        <div className={styles.tableWrap}>
          <table className={styles.table}>
            <thead>
              <tr>
                <th scope="col">执行单 / 固定引用</th>
                <th scope="col">修订</th>
                <th scope="col">状态</th>
                <th scope="col">操作员 / 机器人</th>
                <th scope="col">分配 / 计划</th>
                <th scope="col">变更</th>
              </tr>
            </thead>
            <tbody>
              {optList.items.map((item: OrderRevisionItem) => {
                const bSelected = item.execution_order_id === strActionOrderId;
                return (
                  <tr key={item.execution_order_id} className={bSelected ? styles.rowActive : undefined}>
                    <td>
                      <button
                        type="button"
                        className={styles.linkButton}
                        aria-pressed={bSelected}
                        disabled={bBusy}
                        onClick={() => setStrActionOrderId(item.execution_order_id)}
                      >
                        <code className={styles.mono}>{formatOrderRef(item.execution_order_id, item.ref?.revision ?? null)}</code>
                      </button>
                      {item.superseded && <Badge tone="gray">已被替换</Badge>}
                      {item.supersedes_order_id !== "" && (
                        <span className={styles.muted}>替换 {item.supersedes_order_id.slice(0, 12)}…</span>
                      )}
                    </td>
                    <td>{item.task_revision !== null ? `r${item.task_revision}` : "—"}</td>
                    <td>
                      <Badge tone={orderBaseStatusTone(item)}>{orderBaseStatusLabel(item)}</Badge>
                      {item.cancel_status !== "" && item.cancel_status !== "none" && (
                        <Badge tone={cancelStatusTone(item.cancel_status)}>
                          {cancelStatusLabel(item.cancel_status, item.cancel_request_id)}
                        </Badge>
                      )}
                    </td>
                    <td>{item.operator_id || "—"} / {item.robot_id || "—"}</td>
                    <td>
                      <span>{countText(item.allocated_count)}</span>
                      <span className={styles.muted}>
                        {" · "}
                        {item.planned_start_at !== "" ? formatTime(item.planned_start_at) : "未定"}
                        {" → "}
                        {item.planned_end_at !== "" ? formatTime(item.planned_end_at) : "未定"}
                      </span>
                      <div className={styles.muted}>
                        平台观察 {countText(item.observed_attempt_count)}
                        {" · "}执行方报告尝试 {countText(item.reported_attempt_count)}
                        {" · "}执行方报告保存 {countText(item.reported_saved_count)}
                      </div>
                      <div className={styles.muted}>
                        报告覆盖 {coverageText(item.coverage)}
                        {" · "}报告时间 {item.reported_at !== "" ? formatTime(item.reported_at) : "未知"}
                        {" · "}报告记录 {item.report_record_id !== "" ? item.report_record_id : "未知"}
                        {" · "}剩余分配 {countText(item.remaining_allocated_count)}
                      </div>
                    </td>
                    <td className={styles.muted}>
                      {item.change_reason !== "" ? item.change_reason : item.supersedes_order_id !== "" ? "执行单替换" : "—"}
                    </td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        </div>
      )}

      {jsActionItem !== null && (
        <div className={styles.subBlock}>
          <div className={styles.sectionHead}>
            <h5 className={styles.subHead}>当前选择 · {formatOrderRef(jsActionItem.execution_order_id, jsActionItem.ref?.revision ?? null)}</h5>
            <p className={styles.muted}>
              {jsActionItem.superseded ? "已被替换；旧单仍按精确 pin 可见并按后端允许的动作处置。" : "当前替换链中的真实状态。"}
            </p>
          </div>
          <div className={styles.refBar}>
            <RefValue ref={jsActionItem.ref} strEmpty="该执行单没有可用固定引用；不能执行替换/取消写操作。" />
            <CopyableId value={jsActionItem.execution_order_id} label="执行单编号" head={28} />
            {jsActionItem.cancel_request_id !== "" && (
              <CopyableId value={jsActionItem.cancel_request_id} label="request_id" head={24} />
            )}
            <Badge tone={orderBaseStatusTone(jsActionItem)}>{orderBaseStatusLabel(jsActionItem)}</Badge>
            {jsActionItem.cancel_status !== "" && jsActionItem.cancel_status !== "none" && (
              <Badge tone={cancelStatusTone(jsActionItem.cancel_status)}>
                {cancelStatusLabel(jsActionItem.cancel_status, jsActionItem.cancel_request_id)}
              </Badge>
            )}
            {jsActionItem.superseded && <Badge tone="gray">已被替换</Badge>}
            <span className={styles.refTime}>
              task revision {jsActionItem.task_revision !== null ? `r${jsActionItem.task_revision}` : "—"}
            </span>
          </div>
          {jsActionItem.change_reason !== "" && (
            <p className={styles.footnote}>替换原因：{jsActionItem.change_reason}</p>
          )}
          <div className={styles.formActions}>
            <button type="button" onClick={openRevise} disabled={!bCanReplace || bBusy}>替换执行单</button>
            <button type="button" onClick={openCancelRequest} disabled={!bCanRequestCancel || bBusy}>
              {bLegacyUnconfirmedCancellation ? "继续登记取消请求" : "请求取消"}
            </button>
            <button type="button" onClick={openCancelConfirm} disabled={!bCanConfirmCancel || bBusy}>确认取消回执</button>
            <span className={styles.muted}>
              {!bTaskInProgress && !bTaskPendingAcceptance ? "只有进行中或待验收的任务可以确认取消回执。" :
                nStateVersion === null ? "任务状态版本未知，先重新读取任务。" :
                  bMissingCancelRequestId ? "该单待确认取消，但缺少 cancel_request_id，不能确认。" :
                    bTaskPendingAcceptance ? "待验收可确认取消回执，但不能替换执行单；需要补采请先返回进行中。" :
                      jsActionItem.superseded ? "旧单已被替换；只有后端允许的动作可用。" : ""}
            </span>
          </div>
          <ErrorBlock
            failure={strError}
            fnRetry={
              strError?.code === "version_conflict" || strError?.code === "state_version_conflict"
                ? () => { setStrError(null); void fnReloadTask(); void loadOrders(strSelectedOrderId); }
                : undefined
            }
          />
          {strNote !== null && <p className={styles.note} role="status">{strNote}</p>}

          {bReviseOpen && (
            <div className={styles.orderLifecycleForm}>
              <div className={styles.sectionHead}>
                <h5 className={styles.subHead}>替换为新的执行单</h5>
                <button type="button" onClick={() => setBReviseOpen(false)} disabled={bBusy}>收起</button>
              </div>
              <p className={styles.footnote}>
                旧执行单 id 只走路径；正文携带旧固定引用与实际新字段。旧单状态保留，新单生成后仍可查看替换链。
              </p>
              <form className={styles.formGrid} onSubmit={(e) => { e.preventDefault(); void submitRevise(); }}>
                <div className={styles.field}>
                  <label htmlFor={`${idPrefix}-rev-op`}>操作员<span className={styles.req} aria-hidden="true"> *</span></label>
                  <input id={`${idPrefix}-rev-op`} value={reviseForm.operator_id}
                    onChange={(e) => setReviseForm((p) => ({ ...p, operator_id: e.target.value }))}
                    aria-invalid={jsReviseErrors.operator_id !== undefined || undefined}
                    aria-describedby={`${idPrefix}-rev-op-err`} autoComplete="off" spellCheck={false} />
                  <FieldError id={`${idPrefix}-rev-op-err`} strError={jsReviseErrors.operator_id} />
                </div>
                <div className={styles.field}>
                  <label htmlFor={`${idPrefix}-rev-robot`}>机器人<span className={styles.req} aria-hidden="true"> *</span></label>
                  <input id={`${idPrefix}-rev-robot`} value={reviseForm.robot_id}
                    onChange={(e) => setReviseForm((p) => ({ ...p, robot_id: e.target.value }))}
                    aria-invalid={jsReviseErrors.robot_id !== undefined || undefined}
                    aria-describedby={`${idPrefix}-rev-robot-err`} autoComplete="off" spellCheck={false} />
                  <FieldError id={`${idPrefix}-rev-robot-err`} strError={jsReviseErrors.robot_id} />
                </div>
                <div className={styles.field}>
                  <label htmlFor={`${idPrefix}-rev-alloc`}>分配数量<span className={styles.req} aria-hidden="true"> *</span></label>
                  <input id={`${idPrefix}-rev-alloc`} type="number" min={1} step={1} inputMode="numeric"
                    value={reviseForm.allocated_count}
                    onChange={(e) => setReviseForm((p) => ({ ...p, allocated_count: e.target.value === "" ? "" : Number(e.target.value) }))}
                    aria-invalid={jsReviseErrors.allocated_count !== undefined || undefined}
                    aria-describedby={`${idPrefix}-rev-alloc-err`} />
                  <FieldError id={`${idPrefix}-rev-alloc-err`} strError={jsReviseErrors.allocated_count} />
                </div>
                <div className={styles.field}>
                  <label htmlFor={`${idPrefix}-rev-start`}>计划开始</label>
                  <input id={`${idPrefix}-rev-start`} value={reviseForm.planned_start_at}
                    onChange={(e) => setReviseForm((p) => ({ ...p, planned_start_at: e.target.value }))}
                    placeholder="可留空，表示未定"
                    aria-invalid={jsReviseErrors.planned_start_at !== undefined || undefined}
                    aria-describedby={`${idPrefix}-rev-start-err`} autoComplete="off" spellCheck={false} />
                  <FieldError id={`${idPrefix}-rev-start-err`} strError={jsReviseErrors.planned_start_at} />
                </div>
                <div className={styles.field}>
                  <label htmlFor={`${idPrefix}-rev-end`}>计划结束</label>
                  <input id={`${idPrefix}-rev-end`} value={reviseForm.planned_end_at}
                    onChange={(e) => setReviseForm((p) => ({ ...p, planned_end_at: e.target.value }))}
                    placeholder="可留空，表示未定"
                    aria-invalid={jsReviseErrors.planned_end_at !== undefined || undefined}
                    aria-describedby={`${idPrefix}-rev-end-err`} autoComplete="off" spellCheck={false} />
                  <FieldError id={`${idPrefix}-rev-end-err`} strError={jsReviseErrors.planned_end_at} />
                </div>
                <div className={`${styles.field} ${styles.fieldWide}`}>
                  <label htmlFor={`${idPrefix}-rev-reason`}>替换原因<span className={styles.req} aria-hidden="true"> *</span></label>
                  <textarea id={`${idPrefix}-rev-reason`} rows={2} value={reviseForm.reason}
                    onChange={(e) => setReviseForm((p) => ({ ...p, reason: e.target.value }))}
                    aria-invalid={jsReviseErrors.reason !== undefined || undefined}
                    aria-describedby={`${idPrefix}-rev-reason-err`} />
                  <FieldError id={`${idPrefix}-rev-reason-err`} strError={jsReviseErrors.reason} />
                </div>
                <div className={`${styles.field} ${styles.fieldWide}`}>
                  <div className={styles.formActions}>
                    <button type="submit" className="primary" disabled={bBusy}>{bBusy ? "替换中…" : "确认替换"}</button>
                    <span className={styles.muted}>旧单不删除；新单继承总替换链，但不会自动迁移已登记数据。</span>
                  </div>
                </div>
              </form>
            </div>
          )}

          {bCancelRequestOpen && (
            <div className={styles.orderLifecycleForm}>
              <div className={styles.sectionHead}>
                <h5 className={styles.subHead}>
                  {bLegacyUnconfirmedCancellation ? "继续登记取消请求（旧单未确认取消）" : "登记取消请求"}
                </h5>
                <button type="button" onClick={() => setBCancelRequestOpen(false)} disabled={bBusy}>收起</button>
              </div>
              <p className={styles.footnote}>
                {bLegacyUnconfirmedCancellation
                  ? kLegacyCancelContinuationNotice
                  : "请求只代表平台侧意图；未收到并确认执行方 cancel_received 前，不声称已取消或已停止。"}
              </p>
              <form className={styles.formGrid} onSubmit={(e) => { e.preventDefault(); void submitCancelRequest(); }}>
                <div className={styles.field}>
                  <label htmlFor={`${idPrefix}-cancel-request`}>request_id<span className={styles.req} aria-hidden="true"> *</span></label>
                  <input id={`${idPrefix}-cancel-request`} value={cancelRequestForm.request_id}
                    onChange={(e) => setCancelRequestForm((p) => ({ ...p, request_id: e.target.value }))}
                    aria-invalid={jsCancelRequestErrors.request_id !== undefined || undefined}
                    aria-describedby={`${idPrefix}-cancel-request-err`} autoComplete="off" spellCheck={false} />
                  <div className={styles.fieldMeta}>
                    <span>同一请求重试沿用同一 ID。</span>
                    <button type="button" onClick={() => setCancelRequestForm((p) => ({ ...p, request_id: defaultCancelRequestId() }))} disabled={bBusy}>
                      换一个新的
                    </button>
                  </div>
                  <FieldError id={`${idPrefix}-cancel-request-err`} strError={jsCancelRequestErrors.request_id} />
                </div>
                <div className={`${styles.field} ${styles.fieldWide}`}>
                  <label htmlFor={`${idPrefix}-cancel-reason`}>取消原因<span className={styles.req} aria-hidden="true"> *</span></label>
                  <textarea id={`${idPrefix}-cancel-reason`} rows={2} value={cancelRequestForm.reason}
                    onChange={(e) => setCancelRequestForm((p) => ({ ...p, reason: e.target.value }))}
                    aria-invalid={jsCancelRequestErrors.reason !== undefined || undefined}
                    aria-describedby={`${idPrefix}-cancel-reason-err`} />
                  <FieldError id={`${idPrefix}-cancel-reason-err`} strError={jsCancelRequestErrors.reason} />
                </div>
                <div className={`${styles.field} ${styles.fieldWide}`}>
                  <div className={styles.formActions}>
                    <button type="submit" className="primary" disabled={bBusy}>{bBusy ? "登记中…" : "登记取消请求"}</button>
                  </div>
                </div>
              </form>
            </div>
          )}

          {bCancelConfirmOpen && (
            <div className={styles.orderLifecycleForm}>
              <div className={styles.sectionHead}>
                <h5 className={styles.subHead}>确认取消回执</h5>
                <button type="button" onClick={() => setBCancelConfirmOpen(false)} disabled={bBusy}>收起</button>
              </div>
              <p className={styles.footnote}>
                确认必须引用已持久化的 cancel_received 回执；请求 id 固定为当前执行单的
                {" "}<code>{jsActionItem.cancel_request_id}</code>。旧报告缺 cancel_request_id 时不可确认。
              </p>
              <div className={styles.lookupRow}>
                <div className={styles.field}>
                  <label htmlFor={`${idPrefix}-return-transfer`}>返回包 transfer_id</label>
                  <input id={`${idPrefix}-return-transfer`} value={strReturnTransferId}
                    onChange={(e) => setReturnTransferInput(e.target.value)}
                    placeholder="读取真实回执以选择 cancel_received"
                    autoComplete="off" spellCheck={false} />
                </div>
                <button type="button" onClick={() => void loadReceipt()} disabled={bBusy || bReceiptLoading || strReturnTransferId.trim() === ""}>
                  {bReceiptLoading ? "读取中…" : "读取返回回执"}
                </button>
              </div>
              <ErrorBlock failure={strReceiptError} />
              {optReceipt !== null && (
                <div className={styles.orderLifecycleEvents}>
                  <h6 className={styles.subHead}>真实 cancel_received 事件</h6>
                  {arrChoices.length === 0 ? (
                    <p className={styles.muted}>该回执没有可用于确认的 cancel_received 事件；可在下方显式填写并由后端核对。</p>
                  ) : (
                    <ul className={styles.historyList}>
                      {arrChoices.map((choice, nIndex) => {
                        const strKey = `${choice.event.recordId}|${choice.requestId}`;
                        const bMatching = choice.requestId === jsActionItem.cancel_request_id;
                        const bSelectable = choice.usable && bMatching;
                        return (
                          <li key={`${strKey}-${nIndex}`} className={styles.historyItem}>
                            <div className={styles.historyRow}>
                              <code className={styles.mono}>{choice.event.recordId || "（缺 record_id）"}</code>
                              <Badge tone={choice.usable ? "green" : "red"}>
                                {choice.usable ? "可确认" : "不可确认"}
                              </Badge>
                              {choice.event.status !== "" && <span className={styles.muted}>状态 {choice.event.status}</span>}
                              {!bMatching && <span className={styles.muted}>request_id 与当前执行单不匹配</span>}
                            </div>
                            <p className={styles.historyReason}>
                              request_id {choice.requestId || "（缺失）"} · 上报 {choice.event.producer || "（缺失）"} · 时间 {choice.event.at || "（缺失）"}
                            </p>
                            {choice.reason !== "" && <p className={styles.historyReason}>{choice.reason}</p>}
                            <div className={styles.formActions}>
                              <button type="button" disabled={!bSelectable || bBusy}
                                onClick={() => useCancelChoice(choice)}>
                                {strSelectedChoiceKey === strKey ? "已选用此事件" : "使用此事件"}
                              </button>
                            </div>
                          </li>
                        );
                      })}
                    </ul>
                  )}
                </div>
              )}
              <form className={styles.formGrid} onSubmit={(e) => { e.preventDefault(); void submitCancelConfirm(); }}>
                <div className={styles.field}>
                  <label htmlFor={`${idPrefix}-cancel-record`}>cancel_record_id<span className={styles.req} aria-hidden="true"> *</span></label>
                  <input id={`${idPrefix}-cancel-record`} value={cancelConfirmForm.cancel_record_id}
                    onChange={(e) => setCancelConfirmField({ cancel_record_id: e.target.value })}
                    aria-invalid={jsCancelConfirmErrors.cancel_record_id !== undefined || undefined}
                    aria-describedby={`${idPrefix}-cancel-record-err`} autoComplete="off" spellCheck={false} />
                  <FieldError id={`${idPrefix}-cancel-record-err`} strError={jsCancelConfirmErrors.cancel_record_id} />
                </div>
                <div className={styles.field}>
                  <label htmlFor={`${idPrefix}-cancel-component`}>producer.component<span className={styles.req} aria-hidden="true"> *</span></label>
                  <input id={`${idPrefix}-cancel-component`} value={cancelConfirmForm.producer_component}
                    onChange={(e) => setCancelConfirmField({ producer_component: e.target.value })}
                    aria-invalid={jsCancelConfirmErrors.producer_component !== undefined || undefined}
                    aria-describedby={`${idPrefix}-cancel-component-err`} autoComplete="off" spellCheck={false} />
                  <FieldError id={`${idPrefix}-cancel-component-err`} strError={jsCancelConfirmErrors.producer_component} />
                </div>
                <div className={styles.field}>
                  <label htmlFor={`${idPrefix}-cancel-version`}>producer.version<span className={styles.req} aria-hidden="true"> *</span></label>
                  <input id={`${idPrefix}-cancel-version`} value={cancelConfirmForm.producer_version}
                    onChange={(e) => setCancelConfirmField({ producer_version: e.target.value })}
                    aria-invalid={jsCancelConfirmErrors.producer_version !== undefined || undefined}
                    aria-describedby={`${idPrefix}-cancel-version-err`} autoComplete="off" spellCheck={false} />
                  <FieldError id={`${idPrefix}-cancel-version-err`} strError={jsCancelConfirmErrors.producer_version} />
                </div>
                <div className={styles.field}>
                  <label htmlFor={`${idPrefix}-cancel-at`}>occurred_at<span className={styles.req} aria-hidden="true"> *</span></label>
                  <input id={`${idPrefix}-cancel-at`} value={cancelConfirmForm.occurred_at}
                    onChange={(e) => setCancelConfirmField({ occurred_at: e.target.value })}
                    placeholder="2026-10-16T13:00+08:00"
                    aria-invalid={jsCancelConfirmErrors.occurred_at !== undefined || undefined}
                    aria-describedby={`${idPrefix}-cancel-at-err`} autoComplete="off" spellCheck={false} />
                  <FieldError id={`${idPrefix}-cancel-at-err`} strError={jsCancelConfirmErrors.occurred_at} />
                </div>
                <div className={`${styles.field} ${styles.fieldWide}`}>
                  <label htmlFor={`${idPrefix}-cancel-confirm-reason`}>确认原因<span className={styles.req} aria-hidden="true"> *</span></label>
                  <textarea id={`${idPrefix}-cancel-confirm-reason`} rows={2} value={cancelConfirmForm.reason}
                    onChange={(e) => setCancelConfirmField({ reason: e.target.value })}
                    aria-invalid={jsCancelConfirmErrors.reason !== undefined || undefined}
                    aria-describedby={`${idPrefix}-cancel-confirm-reason-err`} />
                  <FieldError id={`${idPrefix}-cancel-confirm-reason-err`} strError={jsCancelConfirmErrors.reason} />
                </div>
                <div className={`${styles.field} ${styles.fieldWide}`}>
                  <div className={styles.formActions}>
                    <button type="submit" className="primary" disabled={bBusy}>{bBusy ? "确认中…" : "确认取消回执"}</button>
                    <span className={styles.muted}>平台只记录执行方事实；不声称设备已停止。</span>
                  </div>
                </div>
              </form>
            </div>
          )}
        </div>
      )}

      {elConfirm}
    </div>
  );
}

export default OrderLifecycleSection;
