/**
 * 采集任务管理：谁来采、用哪台机器人、按什么要求采、交付后多少条合格（人工首版）。
 *
 * 流程（docs/collection-task-management-design.md §3/§8）：
 *   新建草稿 → 人工确认冻结 → 分配执行单（一名操作员 + 一台机器人）→ 线下交接与执行
 *   → 登记交付的 episode（固定包版本）→ 显式刷新计数 → 处置执行单（人工记录）
 *   → 人工结项；证据变化时人工重新开启。
 *
 * 边界：
 * - 只管理平台侧任务与执行单，不排班、不预约设备、不控制机器人、不自动补采，也不联动
 *   主动学习或自动训练/部署；执行单的处置只是人工记录，不是远端机器人当前状态。
 * - 计数一律取服务端最近一次观察（`observed_at`），页面显示「最近观察」而不是实时值；
 *   服务端 `target_met` 只作提示，达标不自动结项。
 * - `enabled=false` 时所有写入口都不出现；只读（`data.read`）可查看，表单需要
 *   `data.manage` 与可写会话（与主动学习页同一判据）。
 * - 切换项目/端点/用户时清空任务、表单与在途动作，避免旧项目的状态版本被写回。
 */

import { lazy, Suspense, useCallback, useEffect, useId, useRef, useState, type ReactNode } from "react";
import { ApiClient, describeApiError, SpApiError } from "../api/client";
import { CollectionTaskApi, type CollectionTaskAction } from "../collection/taskApi";
import { useConfirmAction } from "../components/ConfirmDialog";
import { CopyableId } from "../components/CopyableId";
import { useAuth } from "../auth/AuthProvider";
import {
  actionGate, buildAssignOrderBody, buildCreateTaskBody, bucketOf, byteLength, countsBasisText, countText,
  coverageText, dispositionLabel, formatOrderRef, formatTaskRef, formatTime, groupEpisodesByOrder, intentKey, isCode,
  kCountRows, kDispositions, kMaxTextBytes, kQualification, kReportedCountRows, num, obj, observationLabel, observationText,
  orderStatusLabel, refJson, rollupOrder, stateVersionOf, statusLabel, targetMetText, text,
  validateAssignOrder, validateCreateTask, validateRegisterEpisode,
  type AssignOrderForm, type CollectionClosure, type CollectionCounts,
  type CollectionOrder, type CollectionTaskCapability, type CollectionTaskDetail,
  type CollectionTaskListItem, type CreateTaskForm,
  type FixedArtifact, type RegisterEpisodeForm,
} from "../collection/model";
import {
  readTaskSource, taskSourceFromSelection, validatePlanSourceSelection,
  type PlanSourceSelection,
} from "../collection/planSource";
import {
  canExportObservation, isCurrentObservationResponse, isObservationExport,
  isObservationStaleCode, kObservationStaleHint, observationExportFileName,
} from "../collection/observation";
import styles from "./collectionTask.module.css";

/**
 * 交接区块再懒加载一次：它只在打开具体任务且服务器 `handover_enabled === true` 时出现，
 * 下载信封、回执归并不应进入任务看板主逻辑。
 */
const HandoverSection = lazy(() => import("../collection/HandoverSection"));

/**
 * 修订条/历史只读/草稿动作再懒加载一次：只在 `revisions_enabled === true` 时出现，
 * 不把历史视图和草稿表单带进当前任务详情的主逻辑。
 */
const RevisionSection = lazy(() => import("../collection/RevisionSection"));

/** 结项证据导出按钮单独懒加载：只在用户查看结项记录时下载。 */
const ClosureExportButton = lazy(() => import("../collection/ClosureExportButton"));

/** 执行单替换/取消生命周期懒加载：只在 order_lifecycle_enabled === true 时出现。 */
const OrderLifecycleSection = lazy(() => import("../collection/OrderLifecycleSection"));

/** 计划来源选择懒加载：只在 plan_source_enabled === true 时出现在新建表单。 */
const PlanSourcePicker = lazy(() => import("../collection/PlanSourcePicker"));

/** 结项计划反馈 mini section 懒加载：只在 plan_feedback_enabled === true 时出现。 */
const PlanFeedbackSection = lazy(() => import("../collection/PlanFeedbackSection"));

/** 归属差异审计 lazy section：只在 attribution_enabled === true 时出现。 */
const AttributionDifferencesSection = lazy(() => import("../collection/AttributionDifferencesSection"));

/** 常见的服务端业务码 → 人能照做的动作。 */
const kCodeHint: Record<string, string> = {
  state_version_conflict: "任务已被他人改动。重新读取后再决定。",
  version_conflict: "任务已被他人改动。重新读取后再决定。",
  invalid_state: "当前状态不接受这个动作。重新读取任务状态。",
  invalid_request: "请求内容不完整或超出范围。",
  task_conflict: "任务编号已存在。换个编号或先打开既有任务。",
  execution_order_conflict: "执行单编号已存在。",
  forbidden: "当前项目没有此权限，或登录状态已改变。",
  not_found: "任务不存在或无权查看。",
  cluster_version_too_old: "集群尚未全部支持该能力。",
  database_unavailable: "元数据尚未跟上主节点，请稍后重试。",
  observation_stale: "观察已过期：重新读取任务后再导出。",
};

type Failure = { message: string; hint: string };

/** 错误 → 可读说明；沿用「状态 码：消息」，附上可照做的下一步。 */
function describeFailure(err: unknown): Failure {
  if (err instanceof SpApiError) {
    return {
      message: `${err.status} ${err.code}：${err.message}${err.requestId ? `（请求 ${err.requestId.slice(0, 8)}）` : ""}`,
      hint: kCodeHint[err.code] ?? "",
    };
  }
  return { message: describeApiError(err), hint: "" };
}

/** 从写入路径取动作名（`/v1/collection-tasks/<id>/<action>`）。 */
function pathAction(strPath: string): CollectionTaskAction {
  const arrParts = strPath.split("/");
  return (arrParts[arrParts.length - 1] ?? "") as CollectionTaskAction;
}

function ErrorBlock({ strError }: { strError: Failure | null }) {
  if (strError === null) return null;
  return (
    <div className={styles.errorBox} role="alert">
      <p className={styles.errorText}>{strError.message}</p>
      {strError.hint !== "" && <p className={styles.errorHint}>{strError.hint}</p>}
    </div>
  );
}

function Badge({ children, tone }: { children: ReactNode; tone: "gray" | "blue" | "orange" | "green" | "red" }) {
  return <span className={`${styles.badge} ${styles[`badge_${tone}`]}`}>{children}</span>;
}

/** 任务状态徽标：结项绿、进行中蓝、已确认橙、草稿/取消灰。 */
function statusTone(status: string): "gray" | "blue" | "orange" | "green" {
  if (status === "completed") return "green";
  if (status === "in_progress") return "blue";
  if (status === "confirmed" || status === "pending_acceptance") return "orange";
  return "gray";
}

/** 字段错误文案：有错误才出现，并与输入的 aria-describedby 对应。 */
function FieldError({ id, strError }: { id: string; strError: string | undefined }) {
  if (strError === undefined) return null;
  return <span id={id} className={styles.fieldError}>{strError}</span>;
}

/** 只读键值行：任务正文、固定引用与快照时间。 */
function MetaRow({ strLabel, children }: { strLabel: string; children: ReactNode }) {
  return (
    <div className={styles.metaRow}>
      <dt>{strLabel}</dt>
      <dd>{children}</dd>
    </div>
  );
}

/**
 * 固定引用的完整 JSON 复制组。
 *
 * - 复制的是 `{id, revision, sha256}` 全文：episode 绑定与离线证据要引用整个对象，
 *   `id@rN` 只是给人看的标签。
 * - `strJson` 为 null 表示平台还没生成固定引用（如草稿任务）：明确说明原因，不给复制按钮，
 *   也不假装可以绑定。
 * - 复制结果只经 `role="status"` 播报，按钮文案临时改为「已复制」。
 */
function RefCopy({ strLabel, strJson, strEmpty }: { strLabel: string; strJson: string | null; strEmpty: string }) {
  const [bCopied, setBCopied] = useState(false);
  const timerRef = useRef(0);
  useEffect(() => () => window.clearTimeout(timerRef.current), []);
  if (strJson === null) {
    return (
      <span className={styles.refMissing}>
        <span className={styles.refLabel}>{strLabel}</span>
        <span>{strEmpty}</span>
      </span>
    );
  }
  const copy = async () => {
    try {
      await navigator.clipboard.writeText(strJson);
      setBCopied(true);
      window.clearTimeout(timerRef.current);
      timerRef.current = window.setTimeout(() => setBCopied(false), 1600);
    } catch {
      // 剪贴板被拒（非安全上下文）：不提示成功，正文仍以 title 与可见代码块提供。
      setBCopied(false);
    }
  };
  return (
    <span className={styles.refCopy}>
      <span className={styles.refLabel}>{strLabel}</span>
      <code className={styles.refCode} title={strJson}>{strJson.replace(/\s+/g, " ")}</code>
      <button type="button" className={styles.copyBtn} aria-label={`复制${strLabel} JSON`} title={strJson} onClick={() => void copy()}>
        {bCopied ? "已复制" : "复制 JSON"}
      </button>
      <span role="status" aria-live="polite" className={styles.srOnly}>{bCopied ? `${strLabel}已复制到剪贴板` : ""}</span>
    </span>
  );
}

/** 理由字段的字节计数提示。 */
function byteHint(strValue: string): string {
  return `${byteLength(strValue)} / ${kMaxTextBytes} 字节`;
}

/** 无表单的待验收/返回动作使用固定、可追溯的人工理由。 */
const kBeginAcceptanceReason = "现场工作已结束，转入待验收";
const kResumeReason = "返回进行中安排补采";

/** 下载服务端观察导出；只序列化，不改写服务端给出的字段与计数。 */
function downloadObservationJson(jsValue: unknown, strFileName: string) {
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

interface DraftState {
  create: CreateTaskForm;
  assign: AssignOrderForm;
  episode: RegisterEpisodeForm;
  strDispositionOrder: string;
  strDisposition: "reported_done" | "cancel_unconfirmed";
  strDispositionReason: string;
  strCloseReason: string;
  strReopenReason: string;
  strCancelReason: string;
}

const kEmptyCreate: CreateTaskForm = {
  task_id: "", scene_id: "", instruction: "", target_count: "", owner_id: "", reason: "",
};
const kEmptyAssign: AssignOrderForm = {
  operator_id: "", robot_id: "", allocated_count: "", planned_start_at: "", planned_end_at: "",
};

function initialDrafts(): DraftState {
  return {
    create: { ...kEmptyCreate },
    assign: { ...kEmptyAssign },
    episode: { execution_order_id: "", artifact_raw: "", reason: "" },
    strDispositionOrder: "",
    strDisposition: "reported_done",
    strDispositionReason: "",
    strCloseReason: "",
    strReopenReason: "",
    strCancelReason: "",
  };
}

/** 看板分组：未结项优先，已结项/取消折叠在后。 */
const kBoardGroups: { key: string; label: string; match: (s: string) => boolean }[] = [
  { key: "active", label: "进行中", match: (s) => s !== "completed" && s !== "cancelled" },
  { key: "closed", label: "已结项 / 已取消", match: (s) => s === "completed" || s === "cancelled" },
];

/**
 * 采集任务管理页。
 *
 * Props：
 * - `api` 已绑定当前项目与用户；实例变化（切换项目/端点/用户）即清空页面状态，
 *   并让在途响应作废。
 */
export function CollectionTaskPage({ api }: { api: ApiClient }) {
  const { session } = useAuth();
  const strProject = session?.current_project_id ?? "";
  const idPrefix = useId();

  // 能力
  const [optCap, setOptCap] = useState<CollectionTaskCapability | null>(null);
  const [strCapError, setStrCapError] = useState<string | null>(null);
  const [bCapLoading, setBCapLoading] = useState(true);

  // 看板列表
  const [arrTasks, setArrTasks] = useState<CollectionTaskListItem[]>([]);
  const [strListError, setStrListError] = useState<string | null>(null);
  const [bListLoading, setBListLoading] = useState(false);
  const [strNextCursor, setStrNextCursor] = useState<string | null>(null);
  const [nListEpoch, setNListEpoch] = useState(0);

  // 详情（当前打开的任务）
  const [optDetail, setOptDetail] = useState<CollectionTaskDetail | null>(null);
  const [strDetailError, setStrDetailError] = useState<string | null>(null);
  const [bDetailLoading, setBDetailLoading] = useState(false);
  // 修订视图：null = 当前活动版本（页面原有正常详情）；数字 = 该精确修订的只读/草稿视图。
  const [nViewRevision, setNViewRevision] = useState<number | null>(null);
  // 详情响应只在仍指向同一目标且未被后续读取取代时生效。
  const detailTokenRef = useRef(0);

  // 表单与操作状态
  const [drafts, setDrafts] = useState<DraftState>(initialDrafts);
  // 新建任务的主动学习来源选择；只在 plan_source_enabled 时可选，未选则不发 source。
  const [optPlanSource, setOptPlanSource] = useState<PlanSourceSelection | null>(null);
  const [jsFieldErrors, setJsFieldErrors] = useState<Record<string, string>>({});
  const [strError, setStrError] = useState<Failure | null>(null);
  const [strNote, setStrNote] = useState<string | null>(null);
  const [bBusy, setBBusy] = useState(false);
  const [strObservationError, setStrObservationError] = useState<string | null>(null);
  const [bObservationBusy, setBObservationBusy] = useState(false);
  // 逐 episode 视图按执行单筛选："" = 全部；执行单编号 = 只看这一单；null = 未绑定执行单。
  const [strEpisodeFilter, setStrEpisodeFilter] = useState<string | "">("");

  const apiRef = useRef(api);
  apiRef.current = api;
  // 最近一次渲染的活动详情：异步响应回来时用它判断是否仍在同一任务/版本。
  const detailRef = useRef<CollectionTaskDetail | null>(optDetail);
  detailRef.current = optDetail;
  const nViewRevisionRef = useRef<number | null>(nViewRevision);
  nViewRevisionRef.current = nViewRevision;
  const bBusyRef = useRef(false);
  const bObservationBusyRef = useRef(false);
  const mapIntentKeyRef = useRef(new Map<string, string>());
  const { elConfirm, request: requestConfirm } = useConfirmAction();

  const projectCanWrite = session?.projects.find((p) => p.project_id === strProject)?.can_write ?? false;
  const bCapEnabled = optCap?.enabled === true;
  const bHandoverEnabled = optCap?.handover_enabled === true;
  const bRevisionsEnabled = optCap?.revisions_enabled === true;
  const bOrderLifecycleEnabled = optCap?.order_lifecycle_enabled === true;
  const bPlanSourceEnabled = optCap?.plan_source_enabled === true;
  const bPlanFeedbackEnabled = optCap?.plan_feedback_enabled === true;
  const bAttributionEnabled = optCap?.attribution_enabled === true;
  const bAttributionResolveEnabled = bAttributionEnabled &&
    optCap?.attribution_resolve_enabled === true;
  const bAttributionReceiptResolveEnabled = bAttributionEnabled &&
    optCap?.attribution_receipt_resolve_enabled === true;
  const bTaskLifecycleEnabled = optCap?.task_lifecycle_enabled === true;
  const bPendingReturnsEnabled = optCap?.pending_returns_enabled === true;
  const bObservationExportEnabled = optCap?.observation_export_enabled === true;
  // 交接、修订、执行单生命周期、计划来源/反馈、归属审计与 P1 能力独立于采集任务主能力。
  const bShowPage = bCapEnabled || bHandoverEnabled || bRevisionsEnabled ||
    bOrderLifecycleEnabled || bPlanSourceEnabled || bPlanFeedbackEnabled || bAttributionEnabled ||
    bTaskLifecycleEnabled || bPendingReturnsEnabled || bObservationExportEnabled;
  const bWriteAllowed = projectCanWrite && (api.isAdmin || api.hasPermission("data.manage"));
  const bCanWrite = bWriteAllowed && bCapEnabled;
  const bRevisionsCanWrite = bWriteAllowed && bRevisionsEnabled;
  const bOrderLifecycleCanWrite = bWriteAllowed && bOrderLifecycleEnabled;
  const bPlanFeedbackCanWrite = bWriteAllowed && bPlanFeedbackEnabled;
  const bAttributionCanWrite = bWriteAllowed && bAttributionEnabled;
  const bTaskLifecycleCanWrite = bCanWrite && bTaskLifecycleEnabled;
  const nStateVersion = stateVersionOf(optDetail);
  const bCanExportObservation = canExportObservation(
    bObservationExportEnabled, bWriteAllowed, nStateVersion);
  const strStatus = optDetail?.status ?? "";
  const gates = actionGate(bCapEnabled, bCanWrite, nStateVersion, strStatus);
  const bFrozen = optDetail !== null && optDetail.status !== "draft";
  const arrOrders = optDetail?.orders ?? [];
  const jsTaskSource = readTaskSource(optDetail?.source);

  // ---- 读取能力 ----

  const loadCapability = useCallback(async (signal?: AbortSignal) => {
    setBCapLoading(true);
    setStrCapError(null);
    try {
      const jsCap = await new CollectionTaskApi(api).capability(signal);
      if (!signal?.aborted && apiRef.current === api) {
        setOptCap({
          enabled: jsCap?.enabled === true,
          handover_enabled: jsCap?.handover_enabled === true,
          revisions_enabled: jsCap?.revisions_enabled === true,
          order_lifecycle_enabled: jsCap?.order_lifecycle_enabled === true,
          plan_source_enabled: jsCap?.plan_source_enabled === true,
          plan_feedback_enabled: jsCap?.plan_feedback_enabled === true,
          attribution_enabled: jsCap?.attribution_enabled === true,
          attribution_resolve_enabled: jsCap?.attribution_resolve_enabled === true,
          attribution_receipt_resolve_enabled:
            jsCap?.attribution_receipt_resolve_enabled === true,
          task_lifecycle_enabled: jsCap?.task_lifecycle_enabled === true,
          pending_returns_enabled: jsCap?.pending_returns_enabled === true,
          observation_export_enabled: jsCap?.observation_export_enabled === true,
        });
      }
    } catch (err) {
      if (!signal?.aborted && apiRef.current === api) {
        setOptCap(null);
        setStrCapError(describeApiError(err));
      }
    } finally {
      if (!signal?.aborted && apiRef.current === api) setBCapLoading(false);
    }
  }, [api]);

  useEffect(() => {
    const hAbort = new AbortController();
    void loadCapability(hAbort.signal);
    return () => hAbort.abort();
  }, [loadCapability]);

  // ---- 看板列表（能力开启后才读） ----

  const loadList = useCallback(async (strCursor: string | undefined, signal?: AbortSignal) => {
    setBListLoading(true);
    setStrListError(null);
    try {
      const jsPage = await new CollectionTaskApi(api).list({ limit: 50, cursor: strCursor, signal });
      if (signal?.aborted || apiRef.current !== api) return;
      const arrItems = Array.isArray(jsPage?.items) ? (jsPage.items as CollectionTaskListItem[]) : [];
      setArrTasks((prev) => (strCursor ? [...prev, ...arrItems] : arrItems));
      setStrNextCursor(typeof jsPage?.next_cursor === "string" && jsPage.next_cursor !== "" ? jsPage.next_cursor : null);
    } catch (err) {
      if (!signal?.aborted && apiRef.current === api) setStrListError(describeApiError(err));
    } finally {
      if (!signal?.aborted && apiRef.current === api) setBListLoading(false);
    }
  }, [api]);

  useEffect(() => {
    setArrTasks([]);
    setStrNextCursor(null);
    setStrListError(null);
    if (!bShowPage) return;
    const hAbort = new AbortController();
    void loadList(undefined, hAbort.signal);
    return () => hAbort.abort();
  }, [api, bShowPage, loadList, nListEpoch]);

  // 换项目/端点/用户：清空一切；旧响应随 apiRef 变化而作废。
  useEffect(() => {
    detailTokenRef.current += 1;
    bBusyRef.current = false;
    bObservationBusyRef.current = false;
    setBBusy(false);
    mapIntentKeyRef.current.clear();
    setOptDetail(null);
    setStrDetailError(null);
    setNViewRevision(null);
    setOptPlanSource(null);
    setDrafts(initialDrafts());
    setJsFieldErrors({});
    setStrError(null);
    setStrNote(null);
    setStrObservationError(null);
    setBObservationBusy(false);
    setStrEpisodeFilter("");
  }, [api]);

  // ---- 详情读取 ----

  /** 重新读取任务；若已不是最新一次读取则丢弃响应。 */
  const reloadDetail = useCallback(async (strTaskId: string): Promise<CollectionTaskDetail | null> => {
    const nToken = ++detailTokenRef.current;
    setBDetailLoading(true);
    try {
      const jsTask = (await new CollectionTaskApi(api).get(strTaskId)) as CollectionTaskDetail;
      if (apiRef.current !== api || nToken !== detailTokenRef.current) return null;
      setOptDetail(jsTask);
      setStrDetailError(null);
      return jsTask;
    } catch (err) {
      if (apiRef.current !== api || nToken !== detailTokenRef.current) return null;
      setStrDetailError(describeApiError(err));
      return null;
    } finally {
      if (apiRef.current === api && nToken === detailTokenRef.current) setBDetailLoading(false);
    }
  }, [api]);

  async function openTask(strTaskId: string) {
    setStrError(null);
    setStrNote(null);
    setStrObservationError(null);
    setJsFieldErrors({});
    setStrEpisodeFilter("");
    setNViewRevision(null);
    setOptPlanSource(null);
    await reloadDetail(strTaskId);
  }

  /** 关闭详情（回到只读看板），同时作废在途读取。 */
  function clearDetail() {
    detailTokenRef.current += 1;
    setOptDetail(null);
    setStrDetailError(null);
    setNViewRevision(null);
    setOptPlanSource(null);
    setStrError(null);
    setStrNote(null);
    setStrObservationError(null);
    setJsFieldErrors({});
  }

  /**
   * 选择修订视图：当前活动版本回到页面原有正常详情，非活动版本交给懒加载修订区只读/草稿。
   */
  function selectRevision(nRevision: number | null) {
    if (nRevision === null || (optDetail !== null && nRevision === optDetail.revision)) {
      setNViewRevision(null);
      return;
    }
    setNViewRevision(nRevision);
  }

  // 活动版本变化后，原选择如果已变成当前活动版本，就回到正常详情。
  useEffect(() => {
    if (nViewRevision !== null && optDetail !== null && optDetail.revision === nViewRevision) {
      setNViewRevision(null);
    }
  }, [nViewRevision, optDetail]);

  // ---- 写请求：意图级幂等键 + 单一在途 ----

  /**
   * 发送一个写请求。
   *
   * - 同一意图（路径 + 正文）在网络失败重试时复用同一幂等键；成功后释放。
   * - 失败只提示，不猜测结果；成功由调用方决定回读。
   *
   * @param strPath 写入路径（新建为 `/v1/collection-tasks`）。
   * @param body 请求体。
   * @param optTaskId 任务动作的目标编号；新建时传 null。
   * @returns 服务端响应；失败或不可写时 null。
   */
  async function send(
    strPath: string,
    body: Record<string, unknown>,
    optTaskId: string | null,
  ): Promise<unknown | null> {
    if (!bCanWrite || bBusyRef.current) return null;
    const { key, fingerprint } = intentKey(mapIntentKeyRef.current, strPath, body, () => crypto.randomUUID());
    bBusyRef.current = true;
    setBBusy(true);
    setStrError(null);
    setStrNote(null);
    try {
      const jsResult = await new CollectionTaskApi(api).write(
        optTaskId, optTaskId === null ? "create" : pathAction(strPath), body, key);
      mapIntentKeyRef.current.delete(fingerprint);
      return jsResult;
    } catch (err) {
      if (apiRef.current === api) setStrError(describeFailure(err));
      return null;
    } finally {
      if (apiRef.current === api) {
        bBusyRef.current = false;
        setBBusy(false);
      }
    }
  }

  /** 提交成功后统一的回读：读任务详情 + 刷新看板。 */
  async function afterAction(strTaskId: string) {
    await reloadDetail(strTaskId);
    setNListEpoch((n) => n + 1);
  }

  function setAssign(patch: Partial<AssignOrderForm>) {
    setDrafts((prev) => ({ ...prev, assign: { ...prev.assign, ...patch } }));
  }
  function setEpisode(patch: Partial<RegisterEpisodeForm>) {
    setDrafts((prev) => ({ ...prev, episode: { ...prev.episode, ...patch } }));
  }

  /**
   * 逐 episode 视图：按执行单分组并可按单筛选。
   *
   * - 分组汇总来自 {@link groupEpisodesByOrder}，只统计该单已登记的 episode；
   *   与平台全量核算的 `counts` 口径不同，标题里写明「登记结果」。
   * - 未绑定执行单的 episode 单列成组，不并入任何一单，避免错误归属。
   */
  function renderEpisodeSection(): ReactNode {
    const arrAll = optDetail?.episodes ?? [];
    if (arrAll.length === 0) return <p className={styles.muted}>还没有登记的 episode。</p>;
    const arrOrderIds = arrOrders.map((o) => text(o.execution_order_id)).filter((s) => s !== "");
    const arrGroups = groupEpisodesByOrder(arrAll, arrOrderIds);
    const bHasOrphans = arrGroups.some((g) => g.executionOrderId === null);
    const strFilter = strEpisodeFilter;
    const arrVisible = arrGroups.filter((g) => {
      if (strFilter === "") return true;
      return g.executionOrderId === strFilter;
    });
    const nFiltered = arrVisible.reduce((n, g) => n + g.items.length, 0);
    const strCurrentOrder = strFilter === "" ? "" : formatOrderRef(strFilter, num(arrOrders.find((o) => text(o.execution_order_id) === strFilter)?.ref?.revision));
    return (
      <>
        <div className={styles.filterBar} role="group" aria-label="按执行单筛选 episode">
          <button type="button" aria-pressed={strFilter === ""} className={strFilter === "" ? styles.linkButtonOn : styles.linkButton}
            onClick={() => setStrEpisodeFilter("")}>
            全部 <span className={styles.filterCount}>{arrAll.length}</span>
          </button>
          {arrGroups.filter((g) => g.executionOrderId !== null).map((g) => {
            const strId = g.executionOrderId as string;
            const bOn = strFilter === strId;
            return (
              <button key={strId} type="button" aria-pressed={bOn} className={bOn ? styles.linkButtonOn : styles.linkButton}
                onClick={() => setStrEpisodeFilter(bOn ? "" : strId)}>
                {formatOrderRef(strId, num(arrOrders.find((o) => text(o.execution_order_id) === strId)?.ref?.revision))}
                <span className={styles.filterCount}>{g.items.length}</span>
              </button>
            );
          })}
          {bHasOrphans && (
            <span className={styles.filterUnbound}>另有 {arrGroups.find((g) => g.executionOrderId === null)?.items.length ?? 0} 条未绑定执行单</span>
          )}
        </div>

        {strFilter !== "" && (
          <p className={styles.filterNote} role="status">
            正在查看执行单 {strCurrentOrder}：共 {nFiltered} 条登记 episode。
          </p>
        )}

        {arrVisible.length === 0 || nFiltered === 0 ? (
          <p className={styles.muted}>该执行单还没有登记的 episode。</p>
        ) : (
          arrVisible.map((g) => (
            <div key={g.executionOrderId ?? "__unbound"} className={styles.orderGroup}>
              <div className={styles.orderGroupHead}>
                <span className={styles.orderGroupTitle}>
                  {g.executionOrderId === null ? "未绑定执行单" : formatOrderRef(g.executionOrderId, num(arrOrders.find((o) => text(o.execution_order_id) === g.executionOrderId)?.ref?.revision))}
                </span>
                <span className={styles.orderGroupRoll}>
                  登记结果：合格 {g.rollup.qualified} · 待处理 {g.rollup.pending} · 拒绝 {g.rollup.rejected} · 排除 {g.rollup.excluded} · 已交付 {g.rollup.delivered} / 共 {g.rollup.total}
                </span>
              </div>
              <div className={styles.tableWrap}>
                <table className={styles.table}>
                  <thead>
                    <tr>
                      <th scope="col">episode</th>
                      <th scope="col">结论</th>
                      <th scope="col">原因</th>
                    </tr>
                  </thead>
                  <tbody>
                    {g.items.map((ep) => {
                      const strQual = text(ep.qualification);
                      const jsQ = kQualification[strQual] ?? { label: strQual || "未知", tone: "gray" as const };
                      const strObs = text(ep.observation_status);
                      const bUnavailable = strObs === "unavailable";
                      const arrReasons = Array.isArray(ep.reason_codes) ? ep.reason_codes : [];
                      const arrEffectiveReasons = Array.isArray(ep.attribution_effective?.reason_codes)
                        ? ep.attribution_effective.reason_codes : [];
                      const bAttributionOverlay =
                        ep.attribution_current?.status === "resolved" ||
                        ep.attribution_effective?.credited === true ||
                        arrEffectiveReasons.includes("attribution_correction") ||
                        ep.attribution_overlay === true ||
                        arrReasons.includes("attribution_correction");
                      const strOverlayRecordId =
                        text(ep.attribution_current?.record_id) || text(ep.credit_record_id);
                      return (
                        <tr key={text(ep.episode_id)}>
                          <td><CopyableId value={text(ep.episode_id)} head={24} /></td>
                          <td>
                            <Badge tone={jsQ.tone}>{jsQ.label}</Badge>
                            {bucketOf(strQual) === "unknown" && <span className={styles.muted}>（未识别结论）</span>}
                            {ep.delivered === false && <span className={styles.muted}> 未完整交付</span>}
                            {bAttributionOverlay && <Badge tone="blue"><span data-testid="episode-attribution-overlay">归属覆盖</span></Badge>}
                            <span className={bUnavailable ? styles.obsBad : styles.obsOk}>{observationLabel(ep.observation_status)}</span>
                            {text(ep.observation_error) !== "" && (
                              <span className={styles.muted} title={text(ep.observation_error)}> · 原因见提示</span>
                            )}
                          </td>
                          <td className={styles.muted}>
                            {arrReasons.length > 0 ? arrReasons.join("、") : "—"}
                            {strOverlayRecordId !== "" && (
                              <span> · <CopyableId value={strOverlayRecordId} label="覆盖记录" head={16} /></span>
                            )}
                          </td>
                        </tr>
                      );
                    })}
                  </tbody>
                </table>
              </div>
            </div>
          ))
        )}
        <p className={styles.footnote}>
          本区只统计已登记的 episode，反映逐条登记结果；上方「合格数与缺口」是全量核算。两者都不能替代平台验收的最终口径。
        </p>
      </>
    );
  }

  // ---- 动作 ----

  async function createTask() {
    const check = validateCreateTask(drafts.create);
    setJsFieldErrors(check.fields);
    if (!check.ok) {
      setStrError({ message: "新建任务的信息还不完整，请按提示补全。", hint: "" });
      return;
    }
    if (bPlanSourceEnabled && optPlanSource !== null) {
      const sourceCheck = validatePlanSourceSelection(
        optPlanSource, drafts.create.task_id, drafts.create.scene_id);
      if (!sourceCheck.ok) {
        setStrError({ message: "主动学习计划来源与当前任务不匹配。", hint: sourceCheck.error });
        return;
      }
    }
    const jsBody = buildCreateTaskBody(drafts.create);
    if (bPlanSourceEnabled && optPlanSource !== null) {
      const jsSource = taskSourceFromSelection(optPlanSource);
      if (jsSource === null) {
        setStrError({ message: "计划固定引用不完整，请重新读取已确认计划。", hint: "" });
        return;
      }
      jsBody.source = jsSource;
    }
    const bOk = await requestConfirm({
      strTitle: "新建采集任务草稿？",
      strMessage: (
        <p>
          任务以草稿创建，确认后正文冻结；确认不会派发采集、不会占用设备，分配执行单仍需人工进行。
        </p>
      ),
      strConfirmLabel: "创建草稿",
      strCancelLabel: "返回检查",
      arrDetails: [
        { strLabel: "任务 / 场景", strValue: `${drafts.create.task_id.trim()} / ${drafts.create.scene_id.trim()}` },
        { strLabel: "目标合格数", strValue: String(drafts.create.target_count) },
        { strLabel: "负责人", strValue: drafts.create.owner_id.trim() },
        ...(bPlanSourceEnabled && optPlanSource !== null
          ? [{
            strLabel: "主动学习来源",
            strValue: `${optPlanSource.plan_ref.plan_id.slice(0, 12)}… r${optPlanSource.plan_ref.revision} · ${optPlanSource.group.task_id}/${optPlanSource.group.scene_id} · 复采目标 ${optPlanSource.group.recollection_target}`,
          }]
          : []),
      ],
    });
    if (!bOk) return;
    const jsResult = await send("/v1/collection-tasks", jsBody, null);
    if (jsResult === null || apiRef.current !== api) return;
    const strId = text(obj(jsResult).collection_task_id);
    setDrafts((prev) => ({ ...prev, create: { ...kEmptyCreate } }));
    setOptPlanSource(null);
    setNListEpoch((n) => n + 1);
    if (isCode(strId)) {
      await reloadDetail(strId);
      setStrNote("任务草稿已创建。核对正文后确认冻结，再分配执行单。");
    } else {
      setStrNote("任务草稿已创建。请在看板里打开它继续。");
    }
  }

  async function confirmTask() {
    if (!gates.confirm || nStateVersion === null || optDetail === null) return;
    const strId = optDetail.collection_task_id;
    const bOk = await requestConfirm({
      strTitle: "确认并冻结任务？",
      strMessage: <p>任务正文与目标将冻结为本版本；之后的改动需另立修订，本页不支持改写已确认版本。</p>,
      strConfirmLabel: "确认任务",
      strCancelLabel: "返回核对",
      bDanger: true,
      arrDetails: [
        { strLabel: "任务", strValue: formatTaskRef(strId, optDetail.revision) },
        { strLabel: "目标合格数", strValue: String(optDetail.target_count) },
      ],
    });
    if (!bOk) return;
    const jsResult = await send(`/v1/collection-tasks/${strId}/confirm`, { expected_state_version: nStateVersion }, strId);
    if (jsResult === null) return;
    await afterAction(strId);
    setStrNote("任务已确认冻结。现在可以分配执行单。");
  }

  async function assignOrder() {
    if (!gates.assign || nStateVersion === null || optDetail === null) return;
    const strId = optDetail.collection_task_id;
    const check = validateAssignOrder(drafts.assign);
    setJsFieldErrors(check.fields);
    if (!check.ok) {
      setStrError({ message: "执行单信息还不完整，请按提示补全。", hint: "" });
      return;
    }
    const bOk = await requestConfirm({
      strTitle: "分配执行单？",
      strMessage: (
        <p>
          为一名操作员与一台机器人建立固定执行单；计划时间只是安排，不锁定设备。
          交接仍需线下进行，平台不会自动下发。
        </p>
      ),
      strConfirmLabel: "分配执行单",
      strCancelLabel: "返回检查",
      arrDetails: [
        { strLabel: "操作员", strValue: drafts.assign.operator_id.trim() },
        { strLabel: "机器人", strValue: drafts.assign.robot_id.trim() },
        { strLabel: "分配数量", strValue: String(drafts.assign.allocated_count) },
      ],
    });
    if (!bOk) return;
    const jsResult = await send(`/v1/collection-tasks/${strId}/orders`,
      { expected_state_version: nStateVersion, ...buildAssignOrderBody(drafts.assign) }, strId);
    if (jsResult === null) return;
    setDrafts((prev) => ({ ...prev, assign: { ...kEmptyAssign } }));
    await afterAction(strId);
    setStrNote("执行单已建立。请线下交接固定要求；平台不会自动派发或占用设备。");
  }

  async function registerEpisode() {
    if (!gates.register || nStateVersion === null || optDetail === null) return;
    const strId = optDetail.collection_task_id;
    const arrOrderIds = arrOrders.map((o) => text(o.execution_order_id)).filter((s) => s !== "");
    const check = validateRegisterEpisode(drafts.episode, arrOrderIds);
    setJsFieldErrors(check.fields);
    if (!check.ok || check.artifact === undefined) {
      setStrError({ message: "episode 登记信息还不完整，请按提示补全。", hint: "" });
      return;
    }
    const artifact: FixedArtifact = check.artifact;
    const bOk = await requestConfirm({
      strTitle: "登记这条 episode？",
      strMessage: (
        <p>
          登记只记录交付的固定包版本；是否为合格示范仍由平台质检与审核核定，
          没有合格证据时不会被计作合格。
        </p>
      ),
      strConfirmLabel: "登记 episode",
      strCancelLabel: "返回检查",
      arrDetails: [
        { strLabel: "执行单", strValue: drafts.episode.execution_order_id },
        { strLabel: "固定包", strValue: `${artifact.package_id.slice(0, 12)}… v${artifact.version}` },
        { strLabel: "文件", strValue: artifact.path },
      ],
    });
    if (!bOk) return;
    const jsResult = await send(`/v1/collection-tasks/${strId}/episodes`, {
      expected_state_version: nStateVersion,
      execution_order_id: drafts.episode.execution_order_id,
      artifact,
    }, strId);
    if (jsResult === null) return;
    setDrafts((prev) => ({ ...prev, episode: { execution_order_id: "", artifact_raw: "", reason: "" } }));
    await afterAction(strId);
    setStrNote("episode 已登记：下方记录的是逐条登记结果；在「刷新计数」前不视为已全量重算。");
  }

  async function refreshCounts() {
    if (!gates.refresh || nStateVersion === null || optDetail === null) return;
    const strId = optDetail.collection_task_id;
    const bOk = await requestConfirm({
      strTitle: optDetail.observed_at ? "重新全量核算？" : "刷新计数？",
      strMessage: (
        <p>
          服务端按当前已登记的证据重新核算合格数与缺口，并记录新的观察时间；
          这是对账，不会改变任务状态，也不会自动结项。
        </p>
      ),
      strConfirmLabel: optDetail.observed_at ? "重新全量核算" : "刷新计数",
      strCancelLabel: "返回",
      arrDetails: [{ strLabel: "任务", strValue: formatTaskRef(strId, optDetail.revision) }],
    });
    if (!bOk) return;
    const jsResult = await send(`/v1/collection-tasks/${strId}/refresh`, { expected_state_version: nStateVersion }, strId);
    if (jsResult === null) return;
    const jsAfter = await reloadDetail(strId);
    setNListEpoch((n) => n + 1);
    setStrNote(jsAfter !== null
      ? `计数已刷新。${observationText(jsAfter.observed_at)}`
      : "计数已刷新，请重新打开任务查看最新观察。");
  }

  async function disposeOrder() {
    if (!gates.dispose || nStateVersion === null || optDetail === null) return;
    const strId = optDetail.collection_task_id;
    const strOrder = drafts.strDispositionOrder;
    if (strOrder === "") {
      setStrError({ message: "请先选择要处置的执行单。", hint: "" });
      return;
    }
    if (drafts.strDispositionReason.trim() === "") {
      setStrError({ message: "请填写处置说明。", hint: "" });
      return;
    }
    if (byteLength(drafts.strDispositionReason) > kMaxTextBytes) {
      setStrError({ message: `处置说明超过 ${kMaxTextBytes} 字节。`, hint: "" });
      return;
    }
    const jsKind = kDispositions.find((d) => d.value === drafts.strDisposition);
    const bOk = await requestConfirm({
      strTitle: "记录执行单处置？",
      strMessage: (
        <p>
          处置只记录人工判断，不代表远端机器人当前状态，也不改变平台验收计数；
          「取消（未确认）」明确表示现场是否已停止尚未确认。
        </p>
      ),
      strConfirmLabel: "记录处置",
      strCancelLabel: "返回",
      arrDetails: [
        { strLabel: "执行单", strValue: strOrder },
        { strLabel: "处置", strValue: jsKind?.label ?? drafts.strDisposition },
      ],
    });
    if (!bOk) return;
    const jsResult = await send(`/v1/collection-tasks/${strId}/dispositions`, {
      expected_state_version: nStateVersion,
      execution_order_id: strOrder,
      disposition: drafts.strDisposition,
      reason: drafts.strDispositionReason.trim(),
    }, strId);
    if (jsResult === null) return;
    setDrafts((prev) => ({ ...prev, strDispositionOrder: "", strDispositionReason: "" }));
    await afterAction(strId);
    setStrNote("执行单处置已记录。该记录不改变合格计数，也不代表远端设备状态。");
  }

  async function closeTask() {
    if (!gates.close || nStateVersion === null || optDetail === null) return;
    const strId = optDetail.collection_task_id;
    const strReason = drafts.strCloseReason.trim();
    if (strReason === "") {
      setStrError({ message: "请填写结项说明。", hint: "" });
      return;
    }
    if (byteLength(strReason) > kMaxTextBytes) {
      setStrError({ message: `结项说明超过 ${kMaxTextBytes} 字节。`, hint: "" });
      return;
    }
    const jsCounts = optDetail.counts ?? {};
    const bOk = await requestConfirm({
      strTitle: "确认人工结项？",
      strMessage: (
        <p>
          结项保存当时的合格数与观察时间，不改写已交付的数据；达标只是提示，结项由你确认。
          之后若证据变化，可重新开启并另记差异。
        </p>
      ),
      strConfirmLabel: "确认结项",
      strCancelLabel: "返回核对",
      bDanger: true,
      arrDetails: [
        { strLabel: "任务", strValue: formatTaskRef(strId, optDetail.revision) },
        { strLabel: "合格 / 目标", strValue: `${countText(jsCounts.qualified_count)} / ${countText(jsCounts.target_count)}` },
        { strLabel: "核验状态", strValue: countsBasisText(optDetail) },
      ],
    });
    if (!bOk) return;
    const jsResult = await send(`/v1/collection-tasks/${strId}/close`,
      { expected_state_version: nStateVersion, reason: strReason }, strId);
    if (jsResult === null) return;
    setDrafts((prev) => ({ ...prev, strCloseReason: "" }));
    await afterAction(strId);
    setStrNote("任务已结项。历史依据保留；证据变化时可重新开启。");
  }

  async function reopenTask() {
    if (!gates.reopen || nStateVersion === null || optDetail === null) return;
    const strId = optDetail.collection_task_id;
    const strReason = drafts.strReopenReason.trim();
    if (strReason === "") {
      setStrError({ message: "请填写重新开启的原因。", hint: "" });
      return;
    }
    if (byteLength(strReason) > kMaxTextBytes) {
      setStrError({ message: `原因超过 ${kMaxTextBytes} 字节。`, hint: "" });
      return;
    }
    const bOk = await requestConfirm({
      strTitle: "重新开启任务？",
      strMessage: (
        <p>
          重新开启后任务回到进行中，可继续补采或处置；原结项记录不会被改写，将作为历史保留。
        </p>
      ),
      strConfirmLabel: "重新开启",
      strCancelLabel: "返回",
      bDanger: true,
      arrDetails: [
        { strLabel: "任务", strValue: formatTaskRef(strId, optDetail.revision) },
        { strLabel: "原因", strValue: strReason },
      ],
    });
    if (!bOk) return;
    const jsResult = await send(`/v1/collection-tasks/${strId}/reopen`,
      { expected_state_version: nStateVersion, reason: strReason }, strId);
    if (jsResult === null) return;
    setDrafts((prev) => ({ ...prev, strReopenReason: "" }));
    await afterAction(strId);
    setStrNote("任务已重新开启。补采使用新的真实批次，不改写原数据。");
  }

  async function beginAcceptance() {
    if (!gates.beginAcceptance || !bTaskLifecycleEnabled || nStateVersion === null || optDetail === null) return;
    const strId = optDetail.collection_task_id;
    const jsCounts = optDetail.counts ?? {};
    const bOk = await requestConfirm({
      strTitle: "登记本轮现场工作已结束？",
      strMessage: (
        <p>
          任务进入待验收：平台继续处理交付、转换与审核。这只记录你的人工判断，
          不代表机器人已停采，也不改变合格计数。
        </p>
      ),
      strConfirmLabel: "登记为待验收",
      strCancelLabel: "返回核对",
      arrDetails: [
        { strLabel: "任务", strValue: formatTaskRef(strId, optDetail.revision) },
        { strLabel: "合格 / 目标", strValue: `${countText(jsCounts.qualified_count)} / ${countText(jsCounts.target_count)}` },
        { strLabel: "核验时点", strValue: countsBasisText(optDetail) },
      ],
    });
    if (!bOk) return;
    const jsResult = await send(`/v1/collection-tasks/${strId}/pending-acceptance`,
      { expected_state_version: nStateVersion, reason: kBeginAcceptanceReason }, strId);
    if (jsResult === null || detailRef.current?.collection_task_id !== strId) return;
    await afterAction(strId);
    setStrNote("任务已进入待验收。补采请先返回进行中。");
  }

  async function resumeFromAcceptance() {
    if (!gates.resume || !bTaskLifecycleEnabled || nStateVersion === null || optDetail === null) return;
    const strId = optDetail.collection_task_id;
    const bOk = await requestConfirm({
      strTitle: "返回到进行中？",
      strMessage: (
        <p>
          任务回到进行中，可继续分配执行单和补采。已交付、已登记与计数不变，不改写历史。
        </p>
      ),
      strConfirmLabel: "返回到进行中",
      strCancelLabel: "返回核对",
      arrDetails: [{ strLabel: "任务", strValue: formatTaskRef(strId, optDetail.revision) }],
    });
    if (!bOk) return;
    const jsResult = await send(`/v1/collection-tasks/${strId}/resume`,
      { expected_state_version: nStateVersion, reason: kResumeReason }, strId);
    if (jsResult === null || detailRef.current?.collection_task_id !== strId) return;
    await afterAction(strId);
    setStrNote("任务已返回进行中；已交付与已登记记录保持不变。");
  }

  async function cancelTask() {
    if (!gates.cancel || !bTaskLifecycleEnabled || nStateVersion === null || optDetail === null) return;
    const strId = optDetail.collection_task_id;
    const strReason = drafts.strCancelReason.trim();
    if (strReason === "") {
      setStrError({ message: "请填写取消原因。", hint: "写明已做工作、未确认事项与剩余执行单。" });
      return;
    }
    if (byteLength(strReason) > kMaxTextBytes) {
      setStrError({ message: `取消原因超过 ${kMaxTextBytes} 字节。`, hint: "" });
      return;
    }
    const jsCounts = optDetail.counts ?? {};
    const arrOpen = arrOrders.filter((o) => text(o.status) === "open");
    const bOk = await requestConfirm({
      strTitle: "取消这个任务？",
      strMessage: (
        <p>
          取消记录当时的合格数与已做工作，历史交付保留。未确认的现场事项会如实列出，
          平台不声称远端机器人已停止。
        </p>
      ),
      strConfirmLabel: "取消任务",
      strCancelLabel: "返回核对",
      bDanger: true,
      arrDetails: [
        { strLabel: "任务", strValue: formatTaskRef(strId, optDetail.revision) },
        { strLabel: "合格 / 目标", strValue: `${countText(jsCounts.qualified_count)} / ${countText(jsCounts.target_count)}` },
        { strLabel: "核验时点", strValue: countsBasisText(optDetail) },
        ...(arrOpen.length > 0
          ? [{
            strLabel: "未处理执行单",
            strValue: `${arrOpen.length} 张：${arrOpen.map((o) => text(o.execution_order_id).slice(0, 8)).join("、")}；取消后保留原状态，平台不声称设备已停止。`,
          }]
          : []),
      ],
    });
    if (!bOk) return;
    const jsResult = await send(`/v1/collection-tasks/${strId}/cancel`,
      { expected_state_version: nStateVersion, reason: strReason }, strId);
    if (jsResult === null) return;
    if (detailRef.current?.collection_task_id !== strId) return;
    setDrafts((prev) => ({ ...prev, strCancelReason: "" }));
    await afterAction(strId);
    setStrNote("任务已取消。历史交付与计数保留；补采需新建任务。");
  }

  /** 导出服务端当前观察证据；只读，不改写任务或本地拼装快照。 */
  async function exportObservation() {
    if (!bCanExportObservation || optDetail === null || nStateVersion === null ||
        bObservationBusyRef.current) return;
    const strId = optDetail.collection_task_id;
    const nVersion = nStateVersion;
    const nRevision = optDetail.revision;
    bObservationBusyRef.current = true;
    setBObservationBusy(true);
    setStrObservationError(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).exportObservation(strId, nVersion);
      if (apiRef.current !== api || nViewRevisionRef.current !== null) return;
      const jsCurrent = detailRef.current;
      if (jsCurrent === null || jsCurrent.collection_task_id !== strId) return;
      if (!isCurrentObservationResponse(jsCurrent, strId, nRevision, nVersion)) {
        setStrObservationError(`${kObservationStaleHint}（响应对应 v${nVersion}，当前 v${stateVersionOf(jsCurrent) ?? "未知"}）`);
        return;
      }
      if (!isObservationExport(jsRaw)) {
        setStrObservationError("服务端返回的不是观察导出（kind/schema_version 不匹配），未下载。");
        return;
      }
      downloadObservationJson(jsRaw, observationExportFileName(strId, nRevision, nVersion));
      setStrNote("已下载当前观察导出；内容由服务端生成，不是页面拼装的快照。");
    } catch (err) {
      if (apiRef.current !== api) return;
      if (err instanceof SpApiError && isObservationStaleCode(err.code)) {
        setStrObservationError(`${err.status} ${err.code}：${kObservationStaleHint}`);
      } else {
        const failure = describeFailure(err);
        setStrObservationError(failure.hint !== ""
          ? `${failure.message} ${failure.hint}`
          : failure.message);
      }
    } finally {
      if (apiRef.current === api) {
        bObservationBusyRef.current = false;
        setBObservationBusy(false);
      }
    }
  }

  // ---- 渲染（能力闸门先于任何表单） ----

  if (bCapLoading && optCap === null && strCapError === null) {
    return (
      <div className={styles.page}>
        <header className={styles.head}><div><h1>采集任务</h1><p className={styles.lede}>正在检查能力…</p></div></header>
        <p className={styles.muted}>正在读取能力与项目权限。</p>
      </div>
    );
  }

  const arrActive = arrTasks.filter((t) => kBoardGroups[0].match(t.status));
  const arrClosed = arrTasks.filter((t) => kBoardGroups[1].match(t.status));
  const strSelectedId = optDetail?.collection_task_id ?? "";
  const nTarget = num(optDetail?.target_count);
  const nQualified = num(optDetail?.counts?.qualified_count);
  const nShortfall = num(optDetail?.counts?.shortfall);
  const bProgressKnown = nTarget !== null && nTarget > 0 && nQualified !== null;
  // 进度条只作氛感：宽度取最近观察的合格/目标，未知时不画。
  const nProgress = bProgressKnown ? Math.min(100, Math.round((nQualified / nTarget) * 100)) : null;

  const strReadonlyViews = [
    bHandoverEnabled ? "，并按 transfer_id 检索已有交接与回执" : "",
    bRevisionsEnabled ? "，以及历史修订与结项证据" : "",
    bOrderLifecycleEnabled ? "，以及执行单替换链与取消状态" : "",
    bPlanFeedbackEnabled ? "，以及结项计划反馈模板/回执" : "",
    bAttributionEnabled ? "，以及归属差异审计列表" : "",
  ].join("");
  const strReadonlyActions = [
    bCapEnabled ? "新建、分配、登记、处置与结项" : "",
    bHandoverEnabled ? "签发/登记交接" : "",
    bRevisionsEnabled ? "起草/激活修订" : "",
    bOrderLifecycleEnabled ? "替换/取消执行单" : "",
    bPlanSourceEnabled ? "选择主动学习计划来源" : "",
    bPlanFeedbackEnabled ? "提交计划反馈" : "",
    bAttributionEnabled
      ? (bAttributionResolveEnabled
        ? "记录归属差异（hold/no_credit/resolve）"
        : bAttributionReceiptResolveEnabled
          ? "记录归属差异（hold/no_credit；回执 item 可 resolve）"
          : "记录归属差异（hold/no_credit）")
      : "",
    bTaskLifecycleEnabled ? "登记现场结束/返回进行中/取消任务" : "",
    bObservationExportEnabled ? "导出当前观察 JSON" : "",
  ].filter((str) => str !== "").join("、");

  const renderBoardRow = (t: CollectionTaskListItem) => {
    const strId = text(t.collection_task_id);
    const bActive = strId === strSelectedId;
    const nCountsQualified = num(obj(t.counts).qualified_count);
    const nTaskTarget = num(t.target_count);
    return (
      <li key={strId} className={styles.boardItem}>
        <button
          type="button"
          className={`${styles.boardRow}${bActive ? ` ${styles.boardRowActive}` : ""}`}
          aria-pressed={bActive}
          onClick={() => void openTask(strId)}
        >
          <span className={styles.boardLead}>
            <span className={styles.boardTask}>{text(t.task_id) || "（任务缺失）"}<span className={styles.boardSep}>/</span>{text(t.scene_id) || "（场景缺失）"}</span>
            <span className={styles.boardRef}>{formatTaskRef(strId, num(t.revision) ?? 0)}</span>
          </span>
          <span className={styles.boardMeta}>
            <Badge tone={statusTone(text(t.status))}>{statusLabel(text(t.status))}</Badge>
            <span className={styles.boardCounts}>
              合格 {countText(nCountsQualified)} / 目标 {countText(nTaskTarget)}
            </span>
            {t.target_met === true && <span className={styles.boardMet}>达标</span>}
          </span>
        </button>
      </li>
    );
  };

  return (
    <div className={styles.page}>
      <header className={styles.head}>
        <div>
          <h1>采集任务</h1>
          <p className={styles.lede}>人工分配执行单、登记交付、核对合格数，由负责人结项。</p>
        </div>
        <button type="button" disabled={!bShowPage || bListLoading} onClick={() => setNListEpoch((n) => n + 1)}>
          {bListLoading ? "刷新中…" : "刷新看板"}
        </button>
      </header>

      {strCapError !== null && (
        <div className={styles.errorBox} role="alert">
          <p className={styles.errorText}>能力读取失败：{strCapError}</p>
          <p className={styles.errorHint}>没有能力响应时本页不提供任何写入入口。</p>
          <button type="button" onClick={() => void loadCapability()}>重试</button>
        </div>
      )}

      {!bShowPage && strCapError === null && !bCapLoading && (
        <section className={`card ${styles.gate}`} aria-labelledby={`${idPrefix}-gate`}>
          <h2 id={`${idPrefix}-gate`}>采集任务管理尚未开启</h2>
          <p className={styles.muted}>
            当前后端或集群尚未报告能力开启。为避免在半可用状态下产生不一致的分配，本页不展示可执行按钮。
          </p>
          <p className={styles.muted}>需要时请联系项目管理员确认能力与集群版本。</p>
        </section>
      )}

      {bHandoverEnabled && !bCapEnabled && !bRevisionsEnabled && !bOrderLifecycleEnabled && (
        <section className={`card ${styles.gate}`} aria-labelledby={`${idPrefix}-handover-only`}>
          <h2 id={`${idPrefix}-handover-only`}>交接工具可用</h2>
          <p className={styles.muted}>
            采集任务主能力未开启；本页只提供已有任务的交接检索与返回包登记，不提供任务/执行单写入口。
          </p>
        </section>
      )}

      {bRevisionsEnabled && !bCapEnabled && (
        <section className={`card ${styles.gate}`} aria-labelledby={`${idPrefix}-revisions-only`}>
          <h2 id={`${idPrefix}-revisions-only`}>修订工具可用</h2>
          <p className={styles.muted}>
            采集任务主能力未开启；本页只提供已有记录的查看
            {bHandoverEnabled ? "、交接检索/登记" : ""}
            、修订历史与草稿处置
            {bOrderLifecycleEnabled ? "、执行单替换与取消生命周期" : ""}
            ，不提供任务/执行单写入口。
          </p>
        </section>
      )}

      {bOrderLifecycleEnabled && !bCapEnabled && !bRevisionsEnabled && (
        <section className={`card ${styles.gate}`} aria-labelledby={`${idPrefix}-order-lifecycle-only`}>
          <h2 id={`${idPrefix}-order-lifecycle-only`}>执行单生命周期可用</h2>
          <p className={styles.muted}>
            采集任务主能力未开启；本页只提供已有记录的查看
            {bHandoverEnabled ? "、交接检索/登记" : ""}
            、执行单替换与取消生命周期，不提供任务/执行单写入口。
          </p>
        </section>
      )}

      {bShowPage && !bWriteAllowed && (
        <section className={`card ${styles.gate}`} aria-labelledby={`${idPrefix}-readonly`}>
          <h2 id={`${idPrefix}-readonly`}>只读查看</h2>
          <p className={styles.muted}>
            你可以查看任务、执行单、交付证据与合格数{strReadonlyViews}；
            {strReadonlyActions}需要当前的「管理」写权限。
          </p>
        </section>
      )}

      {bShowPage && (
        <div className={styles.workbench}>
          {/* ---- 左：看板 ---- */}
          <section className={`card ${styles.board}`} aria-labelledby={`${idPrefix}-board`}>
            <div className={styles.sectionHead}>
              <h2 id={`${idPrefix}-board`}>任务看板</h2>
              <span className={styles.boardSub}>{arrTasks.length} 个任务</span>
            </div>

            {strListError !== null && (
              <div className={styles.errorBox} role="alert">
                <p className={styles.errorText}>列表读取失败：{strListError}</p>
                <button type="button" onClick={() => setNListEpoch((n) => n + 1)}>重试</button>
              </div>
            )}

            {!bListLoading && arrTasks.length === 0 && strListError === null && (
              <p className={styles.muted}>还没有采集任务。{bCanWrite ? "在右侧新建第一个任务。" : "暂无可见任务。"}</p>
            )}

            {arrActive.length > 0 && (
              <div className={styles.boardGroup}>
                <p className={styles.boardGroupLabel}>进行中 · {arrActive.length}</p>
                <ul className={styles.boardList}>{arrActive.map(renderBoardRow)}</ul>
              </div>
            )}
            {arrClosed.length > 0 && (
              <div className={styles.boardGroup}>
                <p className={styles.boardGroupLabel}>已结项 / 已取消 · {arrClosed.length}</p>
                <ul className={styles.boardList}>{arrClosed.map(renderBoardRow)}</ul>
              </div>
            )}

            {strNextCursor !== null && (
              <button type="button" className={styles.moreBtn} disabled={bListLoading} onClick={() => void loadList(strNextCursor)}>
                {bListLoading ? "加载中…" : "加载更多"}
              </button>
            )}
          </section>

          {/* ---- 右：详情 / 新建 ---- */}
          <div className={styles.detail}>
            {bCanWrite && optDetail === null && (
              <section className="card" aria-labelledby={`${idPrefix}-create`}>
                <div className={styles.sectionHead}>
                  <h2 id={`${idPrefix}-create`}>新建采集任务</h2>
                  <p className={styles.muted}>一个任务固定一组任务×场景和一份指令；多组需求分别建任务。</p>
                </div>
                <form
                  className={styles.formGrid}
                  onSubmit={(e) => { e.preventDefault(); void createTask(); }}
                >
                  <div className={styles.field}>
                    <label htmlFor={`${idPrefix}-task`}>任务编号<span className={styles.req} aria-hidden="true"> *</span></label>
                    <input
                      id={`${idPrefix}-task`}
                      value={drafts.create.task_id}
                      onChange={(e) => setDrafts((p) => ({ ...p, create: { ...p.create, task_id: e.target.value } }))}
                      aria-invalid={jsFieldErrors.task_id !== undefined || undefined}
                      aria-describedby={`${idPrefix}-task-err`}
                      autoComplete="off"
                      spellCheck={false}
                    />
                    <FieldError id={`${idPrefix}-task-err`} strError={jsFieldErrors.task_id} />
                  </div>
                  <div className={styles.field}>
                    <label htmlFor={`${idPrefix}-scene`}>场景编号<span className={styles.req} aria-hidden="true"> *</span></label>
                    <input
                      id={`${idPrefix}-scene`}
                      value={drafts.create.scene_id}
                      onChange={(e) => setDrafts((p) => ({ ...p, create: { ...p.create, scene_id: e.target.value } }))}
                      aria-invalid={jsFieldErrors.scene_id !== undefined || undefined}
                      aria-describedby={`${idPrefix}-scene-err`}
                      autoComplete="off"
                      spellCheck={false}
                    />
                    <FieldError id={`${idPrefix}-scene-err`} strError={jsFieldErrors.scene_id} />
                  </div>
                  <div className={`${styles.field} ${styles.fieldWide}`}>
                    <label htmlFor={`${idPrefix}-instr`}>真实指令<span className={styles.req} aria-hidden="true"> *</span></label>
                    <textarea
                      id={`${idPrefix}-instr`}
                      rows={2}
                      value={drafts.create.instruction}
                      onChange={(e) => setDrafts((p) => ({ ...p, create: { ...p.create, instruction: e.target.value } }))}
                      aria-invalid={jsFieldErrors.instruction !== undefined || undefined}
                      aria-describedby={`${idPrefix}-instr-hint ${idPrefix}-instr-err`}
                    />
                    <div className={styles.fieldMeta} id={`${idPrefix}-instr-hint`}>采集方要照着执行的原话，不用示例文本补位。</div>
                    <FieldError id={`${idPrefix}-instr-err`} strError={jsFieldErrors.instruction} />
                  </div>
                  <div className={styles.field}>
                    <label htmlFor={`${idPrefix}-target`}>目标合格数<span className={styles.req} aria-hidden="true"> *</span></label>
                    <input
                      id={`${idPrefix}-target`}
                      type="number"
                      min={1}
                      step={1}
                      inputMode="numeric"
                      value={drafts.create.target_count}
                      onChange={(e) => setDrafts((p) => ({ ...p, create: { ...p.create, target_count: e.target.value === "" ? "" : Number(e.target.value) } }))}
                      aria-invalid={jsFieldErrors.target_count !== undefined || undefined}
                      aria-describedby={`${idPrefix}-target-err`}
                    />
                    <FieldError id={`${idPrefix}-target-err`} strError={jsFieldErrors.target_count} />
                  </div>
                  <div className={styles.field}>
                    <label htmlFor={`${idPrefix}-owner`}>负责人<span className={styles.req} aria-hidden="true"> *</span></label>
                    <input
                      id={`${idPrefix}-owner`}
                      value={drafts.create.owner_id}
                      onChange={(e) => setDrafts((p) => ({ ...p, create: { ...p.create, owner_id: e.target.value } }))}
                      aria-invalid={jsFieldErrors.owner_id !== undefined || undefined}
                      aria-describedby={`${idPrefix}-owner-err`}
                      autoComplete="off"
                      spellCheck={false}
                    />
                    <FieldError id={`${idPrefix}-owner-err`} strError={jsFieldErrors.owner_id} />
                  </div>
                  <div className={`${styles.field} ${styles.fieldWide}`}>
                    <label htmlFor={`${idPrefix}-reason`}>来源说明<span className={styles.req} aria-hidden="true"> *</span></label>
                    <textarea
                      id={`${idPrefix}-reason`}
                      rows={2}
                      value={drafts.create.reason}
                      onChange={(e) => setDrafts((p) => ({ ...p, create: { ...p.create, reason: e.target.value } }))}
                      aria-invalid={jsFieldErrors.reason !== undefined || undefined}
                      aria-describedby={`${idPrefix}-reason-hint ${idPrefix}-reason-err`}
                    />
                    <div className={styles.fieldMeta} id={`${idPrefix}-reason-hint`}>
                      写明需求来源（如已确认的主动学习分组或人工提出）与提出人。
                      <span>{byteHint(drafts.create.reason)}</span>
                    </div>
                    <FieldError id={`${idPrefix}-reason-err`} strError={jsFieldErrors.reason} />
                  </div>
                  {bPlanSourceEnabled && (
                    <div className={`${styles.field} ${styles.fieldWide}`}>
                      <Suspense fallback={<p className={styles.muted}>正在加载计划来源选择…</p>}>
                        <PlanSourcePicker
                          api={api}
                          strTaskId={drafts.create.task_id}
                          strSceneId={drafts.create.scene_id}
                          selection={optPlanSource}
                          bEnabled={bPlanSourceEnabled}
                          onChange={setOptPlanSource}
                        />
                      </Suspense>
                    </div>
                  )}
                  <div className={styles.formActions}>
                    <button type="submit" className="primary" disabled={bBusy}>创建草稿</button>
                    <span className={styles.muted}>创建不会派发采集，也不会占用设备。</span>
                  </div>
                </form>
                <ErrorBlock strError={strError} />
                {strNote !== null && <p className={styles.note} role="status">{strNote}</p>}
              </section>
            )}

            {optDetail === null && !(bCanWrite) && (
              <section className="card">
                <p className={styles.muted}>从左侧选择一个任务查看详情。</p>
              </section>
            )}

            {bRevisionsEnabled && optDetail !== null && (
              <Suspense fallback={<p className={styles.muted}>正在加载修订工具…</p>}>
                <RevisionSection
                  key={optDetail.collection_task_id}
                  api={api}
                  strTaskId={optDetail.collection_task_id}
                  activeDetail={optDetail}
                  nActiveRevision={optDetail.revision}
                  nStateVersion={nStateVersion}
                  bCanWrite={bRevisionsCanWrite}
                  bEnabled={bRevisionsEnabled}
                  nViewRevision={nViewRevision}
                  fnSelectRevision={selectRevision}
                  fnReloadTask={() => afterAction(optDetail.collection_task_id)}
                />
              </Suspense>
            )}

            {optDetail !== null && nViewRevision === null && (
              <section className="card" aria-labelledby={`${idPrefix}-detail`}>
                {/* ---- 详情头 ---- */}
                <div className={styles.detailHead}>
                  <div className={styles.detailTitle}>
                    <h2 id={`${idPrefix}-detail`}>
                      {text(optDetail.task_id) || "（任务缺失）"} <span className={styles.boardSep}>/</span> {text(optDetail.scene_id) || "（场景缺失）"}
                    </h2>
                    <div className={styles.detailBadges}>
                      <Badge tone={statusTone(strStatus)}>{statusLabel(strStatus)}</Badge>
                      {optDetail.target_met === true && <Badge tone="green">达标</Badge>}
                      {bDetailLoading && <span className={styles.muted}>读取中…</span>}
                    </div>
                  </div>
                  <button type="button" onClick={() => clearDetail()}>关闭</button>
                </div>

                {strDetailError !== null && (
                  <div className={styles.errorBox} role="alert">
                    <p className={styles.errorText}>任务读取失败：{strDetailError}</p>
                    <button type="button" onClick={() => void reloadDetail(optDetail.collection_task_id)}>重试</button>
                  </div>
                )}

                {/* ---- 固定引用（可复制、不含凭据） ---- */}
                <div className={styles.refBar}>
                  <RefCopy
                    strLabel="任务固定引用"
                    strJson={refJson(optDetail.ref)}
                    strEmpty="任务确认后才有固定引用；草稿不能用于绑定 episode。"
                  />
                  <CopyableId value={optDetail.collection_task_id} label="任务编号" head={28} />
                  <span className={styles.refTime}>状态版本 v{nStateVersion ?? "未知"}</span>
                </div>

                {/* ---- 任务正文 ---- */}
                <dl className={styles.metaGrid}>
                  <MetaRow strLabel="真实指令"><span className={styles.instruction}>{text(optDetail.instruction) || "（缺失）"}</span></MetaRow>
                  <MetaRow strLabel="目标 / 负责人">{countText(optDetail.target_count)} / {text(optDetail.owner_id) || "（缺失）"}</MetaRow>
                  <MetaRow strLabel="来源说明">{text(optDetail.reason) || "（缺失）"}</MetaRow>
                  {jsTaskSource !== null && (
                    <MetaRow strLabel="计划来源">
                      {jsTaskSource.kind === "active_learning" && jsTaskSource.plan_ref ? (
                        <span className={styles.planSourceInline}>
                          <CopyableId value={jsTaskSource.plan_ref.plan_id} label="计划" head={16} />
                          <span className={styles.muted} title={jsTaskSource.plan_ref.sha256}>
                            r{jsTaskSource.plan_ref.revision}
                            {" · "}摘要 {jsTaskSource.plan_ref.sha256.slice(0, 12)}…
                          </span>
                          {jsTaskSource.group && (
                            <span className={styles.muted}>
                              {" · "}分组 {jsTaskSource.group.task_id} / {jsTaskSource.group.scene_id}
                              {" · "}复采目标 {jsTaskSource.group.recollection_target}
                            </span>
                          )}
                          <a href="#active-learning" title="打开主动学习页面；计划/版本仍需在该页手动选择">打开主动学习</a>
                        </span>
                      ) : (
                        <span className={styles.muted}>{jsTaskSource.kind}（缺少权威计划引用）</span>
                      )}
                    </MetaRow>
                  )}
                  <MetaRow strLabel="确认时间">{text(optDetail.confirmed_at) !== "" ? text(optDetail.confirmed_at) : "未确认"}</MetaRow>
                  <MetaRow strLabel="核验时点">{countsBasisText(optDetail)}</MetaRow>
                </dl>

                {targetMetText(optDetail) !== null && (
                  <p className={styles.metNote} role="status">{targetMetText(optDetail)}</p>
                )}

                {/* ---- 待验收：登记现场结束 / 返回进行中 ---- */}
                {bTaskLifecycleEnabled && (strStatus === "in_progress" || strStatus === "pending_acceptance") && (
                  <div className={styles.actionBar} data-testid="task-lifecycle-bar">
                    <div className={styles.actionText}>
                      <strong>{strStatus === "in_progress" ? "现场工作已结束" : "返回到进行中"}</strong>
                      <span className={styles.muted}>
                        {strStatus === "in_progress"
                          ? "登记本轮现场工作结束；平台继续处理交付、转换与审核，不表示远端机器人已停止。"
                          : "安排补采或新执行单前需要先返回进行中；已交付与已登记记录不变。"}
                      </span>
                    </div>
                    <div className={styles.actionBtns}>
                      {strStatus === "in_progress" ? (
                        gates.beginAcceptance
                          ? <button type="button" className="primary" disabled={bBusy} onClick={() => void beginAcceptance()}>现场工作已结束</button>
                          : <span className={styles.muted}>{bTaskLifecycleCanWrite ? "状态版本未知，请重新读取。" : "只读，不能登记现场结束。"}</span>
                      ) : (
                        gates.resume
                          ? <button type="button" disabled={bBusy} onClick={() => void resumeFromAcceptance()}>返回进行中</button>
                          : <span className={styles.muted}>{bTaskLifecycleCanWrite ? "状态版本未知，请重新读取。" : "只读，不能返回进行中。"}</span>
                      )}
                    </div>
                  </div>
                )}

                <ErrorBlock strError={strError} />
                {strNote !== null && <p className={styles.note} role="status">{strNote}</p>}

                {/* ---- 草稿：确认 ---- */}
                {optDetail.status === "draft" && (
                  <div className={styles.actionBar}>
                    <div className={styles.actionText}>
                      <strong>确认任务</strong>
                      <span className={styles.muted}>核对以上正文与目标后冻结本版本；确认后才能分配执行单。</span>
                    </div>
                    <div className={styles.actionBtns}>
                      {gates.confirm
                        ? <button type="button" className="primary" disabled={bBusy} onClick={() => void confirmTask()}>确认任务</button>
                        : <span className={styles.muted}>{bCanWrite ? "状态版本未知，请重新读取。" : "只读，不能确认。"}</span>}
                    </div>
                  </div>
                )}

                {/* ---- 计数快照（只读，非实时） ---- */}
                {bFrozen && (
                  <div className={styles.countsBlock}>
                    <div className={styles.sectionHead}>
                      <h3 className={styles.subHead}>合格数与缺口</h3>
                      {gates.refresh && (
                        <button type="button" disabled={bBusy} onClick={() => void refreshCounts()}>
                          {optDetail.observed_at ? "重新全量核算" : "刷新计数"}
                        </button>
                      )}
                      {bCanExportObservation && (
                        <button
                          type="button"
                          data-testid="export-observation"
                          disabled={bObservationBusy || nStateVersion === null}
                          title="导出服务端当前观察证据；只读，不改变任务状态。"
                          onClick={() => void exportObservation()}
                        >
                          {bObservationBusy ? "导出中…" : "导出观察 JSON"}
                        </button>
                      )}
                    </div>
                    {strObservationError !== null && (
                      <div className={styles.errorBox} role="alert">
                        <p className={styles.errorText}>观察导出失败：{strObservationError}</p>
                        {nStateVersion !== null && (
                          <button type="button" onClick={() => void reloadDetail(optDetail.collection_task_id)}>重新读取任务</button>
                        )}
                      </div>
                    )}
                    <p className={styles.basisNote} role="status">
                      {countsBasisText(optDetail)}
                    </p>
                    {nProgress !== null && (
                      <div className={styles.progressWrap} aria-hidden="true">
                        <div className={styles.progressBar} style={{ width: `${nProgress}%` }} />
                      </div>
                    )}
                    {nProgress !== null && (
                      <p className={styles.progressText}>
                        合格 {countText(nQualified)} / 目标 {countText(nTarget)}
                        {nShortfall !== null && nShortfall > 0 ? ` · 缺口 ${nShortfall}` : ""}
                      </p>
                    )}
                    <dl className={styles.countGrid}>
                      {kCountRows.map((row) => (
                        <div key={row.key} className={styles.countCell} title={row.hint}>
                          <dt>{row.label}</dt>
                          <dd>{countText((optDetail.counts ?? {})[row.key as keyof CollectionCounts])}</dd>
                        </div>
                      ))}
                    </dl>
                    <div className={styles.subBlock} data-testid="reported-counts">
                      <h4 className={styles.subHead}>执行方报告（外部汇总）</h4>
                      <dl className={styles.countGrid}>
                        {kReportedCountRows.map((row) => (
                          <div key={row.key} className={styles.countCell} title={row.hint}>
                            <dt>{row.label}</dt>
                            <dd>{countText((optDetail.counts ?? {})[row.key as keyof CollectionCounts])}</dd>
                          </div>
                        ))}
                        <div className={styles.countCell} title="执行方声明的覆盖范围；缺失显示未知。">
                          <dt>报告覆盖</dt>
                          <dd>{coverageText(optDetail.counts?.coverage)}</dd>
                        </div>
                      </dl>
                      <p className={styles.footnote}>
                        与平台观察分列；只有所有当前适用执行单都有签名报告时才汇总，缺报告显示未知，不按 0 或已登记尝试推算。
                      </p>
                    </div>
                    <p className={styles.footnote}>
                      计数是平台按已登记证据核算的结果；保存、交付、合格是不同事实，达标也不等于已结项。
                    </p>
                    {bCanExportObservation && (
                      <p className={styles.footnote}>
                        「导出观察 JSON」由服务端按当前状态版本生成，是当前观察证据；不是结项记录，也不在页面拼装快照。
                      </p>
                    )}
                  </div>
                )}

                {/* ---- 执行单（含逐单进度：按其已登记 episode 汇总） ---- */}
                {bFrozen && (
                  <div className={styles.subBlock}>
                    <div className={styles.sectionHead}>
                      <h3 className={styles.subHead}>执行单 · {arrOrders.length}</h3>
                      <p className={styles.muted}>「登记结果」列只统计该单已登记 episode，与上方全量核算分开。</p>
                    </div>
                    {arrOrders.length === 0 ? (
                      <p className={styles.muted}>还没有执行单。</p>
                    ) : (
                      <div className={styles.tableWrap}>
                        <table className={styles.table}>
                          <thead>
                            <tr>
                              <th scope="col">执行单</th>
                              <th scope="col">操作员 / 机器人</th>
                              <th scope="col" className={styles.num}>分配</th>
                              <th scope="col">登记结果</th>
                              <th scope="col">尝试 / 覆盖</th>
                              <th scope="col">状态</th>
                            </tr>
                          </thead>
                          <tbody>
                            {arrOrders.map((o: CollectionOrder) => {
                              const strOrderId = text(o.execution_order_id);
                              const strOrderLabel = formatOrderRef(strOrderId, num(o.ref?.revision));
                              const roll = rollupOrder(optDetail.episodes, strOrderId);
                              const bFiltered = strEpisodeFilter === strOrderId;
                              const strDisposition = dispositionLabel(o.disposition);
                              const bCancelConfirmed = text(o.disposition) === "cancel_confirmed";
                              const strOrderStatusLabel = bCancelConfirmed ? "已取消" : orderStatusLabel(text(o.status));
                              const strOrderStatusTone = bCancelConfirmed ? "gray" :
                                text(o.status) === "open" ? "blue" : text(o.status) === "cancelled" ? "orange" : "gray";
                              return (
                                <tr key={strOrderId} className={bFiltered ? styles.rowActive : undefined}>
                                  <td>
                                    <span className={styles.orderCell}>
                                      <code className={styles.mono} title={strOrderId}>{strOrderLabel}</code>
                                      <RefCopy
                                        strLabel="执行单固定引用"
                                        strJson={refJson(o.ref)}
                                        strEmpty="该执行单还没有固定引用，不能用于绑定 episode。"
                                      />
                                    </span>
                                  </td>
                                  <td>{text(o.operator_id) || "—"} / {text(o.robot_id) || "—"}</td>
                                  <td className={styles.num}>{countText(o.allocated_count)}</td>
                                  <td>
                                    <button
                                      type="button"
                                      className={styles.linkButton}
                                      aria-pressed={bFiltered}
                                      aria-label={`只看执行单 ${strOrderLabel} 的登记结果`}
                                      onClick={() => setStrEpisodeFilter(bFiltered ? "" : strOrderId)}
                                    >
                                      <span className={styles.rollChip} data-tone="green">合格 {roll.qualified}</span>
                                      <span className={styles.rollChip} data-tone="orange">待处理 {roll.pending}</span>
                                      <span className={styles.rollChip} data-tone="gray">已交付 {roll.delivered}</span>
                                      <span className={styles.rollChip} data-tone="gray">共 {roll.total}</span>
                                    </button>
                                  </td>
                                  <td>
                                    <div className={styles.orderCell}>
                                      <span className={styles.muted}>平台观察 {countText(o.observed_attempt_count)}</span>
                                      <span className={styles.muted}>
                                        执行方报告尝试 {countText(o.reported_attempt_count)}
                                        {" · "}保存 {countText(o.reported_saved_count)}
                                      </span>
                                      <span className={styles.muted}>报告覆盖 {coverageText(o.coverage)}</span>
                                      <span className={styles.muted}>
                                        报告时间 {text(o.reported_at) !== "" ? formatTime(o.reported_at) : "未知"}
                                        {" · "}报告记录 {text(o.report_record_id) || "未知"}
                                      </span>
                                      <span className={styles.muted}>剩余分配 {countText(o.remaining_allocated_count)}</span>
                                    </div>
                                  </td>
                                  <td>
                                    <Badge tone={strOrderStatusTone}>{strOrderStatusLabel}</Badge>
                                    {strDisposition !== "" && (
                                      <span className={o.disposition === "cancel_unconfirmed" ? styles.dispUnconfirmed : styles.dispDone}
                                        title={text(o.disposition_reason) || undefined}>
                                        {strDisposition}
                                      </span>
                                    )}
                                  </td>
                                </tr>
                              );
                            })}
                          </tbody>
                        </table>
                      </div>
                    )}

                    <p className={styles.footnote}>
                      尝试/覆盖分列平台观察与执行方报告；缺失为未知，不推算现场工作，也不据此建议补派或改派。
                    </p>

                    {bOrderLifecycleEnabled && (
                      <Suspense fallback={<p className={styles.muted}>正在加载执行单生命周期…</p>}>
                        <OrderLifecycleSection
                          key={optDetail.collection_task_id}
                          api={api}
                          strTaskId={optDetail.collection_task_id}
                          activeDetail={optDetail}
                          nStateVersion={nStateVersion}
                          arrOrders={arrOrders}
                          bCanWrite={bOrderLifecycleCanWrite}
                          bEnabled={bOrderLifecycleEnabled}
                          fnReloadTask={() => afterAction(optDetail.collection_task_id)}
                        />
                      </Suspense>
                    )}

                    {gates.assign && (
                      <form className={styles.formGrid} onSubmit={(e) => { e.preventDefault(); void assignOrder(); }}>
                        <div className={styles.field}>
                          <label htmlFor={`${idPrefix}-op`}>操作员<span className={styles.req} aria-hidden="true"> *</span></label>
                          <input id={`${idPrefix}-op`} value={drafts.assign.operator_id} onChange={(e) => setAssign({ operator_id: e.target.value })}
                            aria-invalid={jsFieldErrors.operator_id !== undefined || undefined} aria-describedby={`${idPrefix}-op-err`}
                            autoComplete="off" spellCheck={false} />
                          <FieldError id={`${idPrefix}-op-err`} strError={jsFieldErrors.operator_id} />
                        </div>
                        <div className={styles.field}>
                          <label htmlFor={`${idPrefix}-robot`}>机器人<span className={styles.req} aria-hidden="true"> *</span></label>
                          <input id={`${idPrefix}-robot`} value={drafts.assign.robot_id} onChange={(e) => setAssign({ robot_id: e.target.value })}
                            aria-invalid={jsFieldErrors.robot_id !== undefined || undefined} aria-describedby={`${idPrefix}-robot-err`}
                            autoComplete="off" spellCheck={false} />
                          <FieldError id={`${idPrefix}-robot-err`} strError={jsFieldErrors.robot_id} />
                        </div>
                        <div className={styles.field}>
                          <label htmlFor={`${idPrefix}-quota`}>分配数量<span className={styles.req} aria-hidden="true"> *</span></label>
                          <input id={`${idPrefix}-quota`} type="number" min={1} step={1} inputMode="numeric"
                            value={drafts.assign.allocated_count}
                            onChange={(e) => setAssign({ allocated_count: e.target.value === "" ? "" : Number(e.target.value) })}
                            aria-invalid={jsFieldErrors.allocated_count !== undefined || undefined}
                            aria-describedby={`${idPrefix}-quota-hint ${idPrefix}-quota-err`} />
                          <div className={styles.fieldMeta} id={`${idPrefix}-quota-hint`}>安排的工作量，不等于合格数。</div>
                          <FieldError id={`${idPrefix}-quota-err`} strError={jsFieldErrors.allocated_count} />
                        </div>
                        <div className={styles.field}>
                          <label htmlFor={`${idPrefix}-start`}>计划开始</label>
                          <input id={`${idPrefix}-start`} placeholder="2026-10-16T13:00+08:00" value={drafts.assign.planned_start_at}
                            onChange={(e) => setAssign({ planned_start_at: e.target.value })}
                            aria-invalid={jsFieldErrors.planned_start_at !== undefined || undefined}
                            aria-describedby={`${idPrefix}-start-err`} autoComplete="off" spellCheck={false} />
                          <FieldError id={`${idPrefix}-start-err`} strError={jsFieldErrors.planned_start_at} />
                        </div>
                        <div className={styles.field}>
                          <label htmlFor={`${idPrefix}-end`}>计划结束</label>
                          <input id={`${idPrefix}-end`} placeholder="可留空，表示未定" value={drafts.assign.planned_end_at}
                            onChange={(e) => setAssign({ planned_end_at: e.target.value })}
                            aria-invalid={jsFieldErrors.planned_end_at !== undefined || undefined}
                            aria-describedby={`${idPrefix}-end-err`} autoComplete="off" spellCheck={false} />
                          <FieldError id={`${idPrefix}-end-err`} strError={jsFieldErrors.planned_end_at} />
                        </div>
                        <div className={`${styles.field} ${styles.fieldWide}`}>
                          <div className={styles.formActions}>
                            <button type="submit" className="primary" disabled={bBusy}>分配执行单</button>
                            <span className={styles.muted}>计划时间不锁定设备；交接仍需线下进行。</span>
                          </div>
                        </div>
                      </form>
                    )}
                  </div>
                )}

                {/* ---- 离线交接与回流（能力独立于采集任务主开关） ---- */}
                {bHandoverEnabled && optDetail !== null && (
                  <Suspense fallback={<p className={styles.muted}>正在加载交接工具…</p>}>
                    <HandoverSection
                      key={optDetail.collection_task_id}
                      api={api}
                      strTaskId={optDetail.collection_task_id}
                      nStateVersion={nStateVersion}
                      strStatus={strStatus}
                      arrOrders={arrOrders}
                      bCanWrite={bWriteAllowed}
                      bEnabled={bHandoverEnabled}
                      bPendingReturnsEnabled={bPendingReturnsEnabled}
                      fnReloadTask={() => { void reloadDetail(optDetail.collection_task_id); }}
                      fnOnReturnImported={() => { void afterAction(optDetail.collection_task_id); }}
                    />
                  </Suspense>
                )}

                {/* ---- 逐 episode 验收（按执行单分组） ---- */}
                {bFrozen && (
                  <div className={styles.subBlock}>
                    <div className={styles.sectionHead}>
                      <h3 className={styles.subHead}>交付与验收 · {(optDetail.episodes ?? []).length}</h3>
                      <p className={styles.muted}>按执行单查看，便于核对每张单的合格与待处理。</p>
                    </div>
                    {renderEpisodeSection()}

                    {gates.register && (
                      <form className={styles.formGrid} onSubmit={(e) => { e.preventDefault(); void registerEpisode(); }}>
                        <div className={styles.field}>
                          <label htmlFor={`${idPrefix}-ep-order`}>归属执行单<span className={styles.req} aria-hidden="true"> *</span></label>
                          <select id={`${idPrefix}-ep-order`} value={drafts.episode.execution_order_id}
                            onChange={(e) => setEpisode({ execution_order_id: e.target.value })}
                            aria-invalid={jsFieldErrors.execution_order_id !== undefined || undefined}
                            aria-describedby={`${idPrefix}-ep-order-err`}
                            disabled={arrOrders.length === 0}>
                            <option value="">{arrOrders.length === 0 ? "还没有执行单" : "请选择执行单"}</option>
                            {arrOrders.map((o) => (
                              <option key={text(o.execution_order_id)} value={text(o.execution_order_id)}>
                                {formatOrderRef(text(o.execution_order_id), num(o.ref?.revision))} · {text(o.operator_id)}
                              </option>
                            ))}
                          </select>
                          <FieldError id={`${idPrefix}-ep-order-err`} strError={jsFieldErrors.execution_order_id} />
                        </div>
                        <div className={`${styles.field} ${styles.fieldWide}`}>
                          <label htmlFor={`${idPrefix}-ep-art`}>固定文件引用（JSON）<span className={styles.req} aria-hidden="true"> *</span></label>
                          <textarea id={`${idPrefix}-ep-art`} rows={3} spellCheck={false}
                            placeholder='{"package_id":"…","version":1,"manifest_digest":"…","path":"…","sha256":"…"}'
                            value={drafts.episode.artifact_raw}
                            onChange={(e) => setEpisode({ artifact_raw: e.target.value })}
                            aria-invalid={jsFieldErrors.artifact_raw !== undefined || undefined}
                            aria-describedby={`${idPrefix}-ep-art-hint ${idPrefix}-ep-art-err`} />
                          <div className={styles.fieldMeta} id={`${idPrefix}-ep-art-hint`}>包含包、版本、清单摘要、路径、文件摘要五项；内容由服务端按字节核对。</div>
                          <FieldError id={`${idPrefix}-ep-art-err`} strError={jsFieldErrors.artifact_raw} />
                        </div>
                        <div className={`${styles.field} ${styles.fieldWide}`}>
                          <div className={styles.formActions}>
                            <button type="submit" className="primary" disabled={bBusy || arrOrders.length === 0}>登记 episode</button>
                            <span className={styles.muted}>登记不等于合格，合格由质检与审核核定。</span>
                          </div>
                        </div>
                      </form>
                    )}
                  </div>
                )}

                {/* ---- 归属差异审计（能力独立于采集任务主开关） ---- */}
                {bAttributionEnabled && (
                  <Suspense fallback={<p className={styles.muted}>正在加载归属差异审计…</p>}>
                    <AttributionDifferencesSection
                      key={optDetail.collection_task_id}
                      api={api}
                      strTaskId={optDetail.collection_task_id}
                      activeDetail={optDetail}
                      nStateVersion={nStateVersion}
                      bCanWrite={bAttributionCanWrite}
                      bEnabled={bAttributionEnabled}
                      bResolveEnabled={bAttributionResolveEnabled}
                      bReceiptResolveEnabled={bAttributionReceiptResolveEnabled}
                      fnReloadTask={() => afterAction(optDetail.collection_task_id)}
                    />
                  </Suspense>
                )}

                {/* ---- 处置执行单 ---- */}
                {gates.dispose && (
                  <div className={styles.subBlock}>
                    <div className={styles.sectionHead}>
                      <h3 className={styles.subHead}>处置执行单</h3>
                      <p className={styles.muted}>只记录人工判断，不代表远端机器人当前状态。</p>
                    </div>
                    <form className={styles.formGrid} onSubmit={(e) => { e.preventDefault(); void disposeOrder(); }}>
                      <div className={styles.field}>
                        <label htmlFor={`${idPrefix}-disp-order`}>执行单<span className={styles.req} aria-hidden="true"> *</span></label>
                        <select id={`${idPrefix}-disp-order`} value={drafts.strDispositionOrder}
                          onChange={(e) => setDrafts((p) => ({ ...p, strDispositionOrder: e.target.value }))}
                          disabled={arrOrders.length === 0}>
                          <option value="">{arrOrders.length === 0 ? "还没有执行单" : "请选择执行单"}</option>
                          {arrOrders.filter((o) => text(o.status) === "open").map((o) => (
                            <option key={text(o.execution_order_id)} value={text(o.execution_order_id)}>
                              {formatOrderRef(text(o.execution_order_id), num(o.ref?.revision))} · {orderStatusLabel(text(o.status))}
                            </option>
                          ))}
                        </select>
                      </div>
                      <div className={styles.field}>
                        <label htmlFor={`${idPrefix}-disp-kind`}>处置<span className={styles.req} aria-hidden="true"> *</span></label>
                        <select id={`${idPrefix}-disp-kind`} value={drafts.strDisposition}
                          onChange={(e) => setDrafts((p) => ({ ...p, strDisposition: e.target.value as DraftState["strDisposition"] }))}>
                          {kDispositions.map((d) => <option key={d.value} value={d.value}>{d.label}</option>)}
                        </select>
                        <div className={styles.fieldMeta}>
                          {kDispositions.find((d) => d.value === drafts.strDisposition)?.hint}
                        </div>
                      </div>
                      <div className={`${styles.field} ${styles.fieldWide}`}>
                        <label htmlFor={`${idPrefix}-disp-reason`}>处置说明<span className={styles.req} aria-hidden="true"> *</span></label>
                        <textarea id={`${idPrefix}-disp-reason`} rows={2} value={drafts.strDispositionReason}
                          onChange={(e) => setDrafts((p) => ({ ...p, strDispositionReason: e.target.value }))} />
                        <div className={styles.fieldMeta}><span>写明依据与现场交接情况。</span><span>{byteHint(drafts.strDispositionReason)}</span></div>
                      </div>
                      <div className={`${styles.field} ${styles.fieldWide}`}>
                        <div className={styles.formActions}>
                          <button type="submit" disabled={bBusy || arrOrders.length === 0}>记录处置</button>
                        </div>
                      </div>
                    </form>
                  </div>
                )}

                {/* ---- 结项 / 重新开启 ---- */}
                {(gates.close || gates.reopen || gates.cancel || optDetail.status === "completed") && (
                  <div className={styles.subBlock}>
                    <div className={styles.sectionHead}>
                      <h3 className={styles.subHead}>{optDetail.status === "completed" ? "重新开启" : "结项 / 提前结束"}</h3>
                    </div>
                    {gates.close && (
                      <form className={styles.stackForm} onSubmit={(e) => { e.preventDefault(); void closeTask(); }}>
                        <div className={styles.field}>
                          <label htmlFor={`${idPrefix}-close-reason`}>结项说明<span className={styles.req} aria-hidden="true"> *</span></label>
                          <textarea id={`${idPrefix}-close-reason`} rows={2} value={drafts.strCloseReason}
                            onChange={(e) => setDrafts((p) => ({ ...p, strCloseReason: e.target.value }))}
                            aria-describedby={`${idPrefix}-close-hint`} />
                          <div className={styles.fieldMeta} id={`${idPrefix}-close-hint`}>
                            记录剩余执行单处置与依据；达标只是提示，结项由你确认。<span>{byteHint(drafts.strCloseReason)}</span>
                          </div>
                        </div>
                        <div className={styles.formActions}>
                          <button type="submit" className="primary" disabled={bBusy}>确认结项</button>
                        </div>
                      </form>
                    )}
                    {gates.cancel && (
                      <div className={styles.subBlock}>
                        <div className={styles.sectionHead}>
                          <h4 className={styles.subHead}>提前结束</h4>
                          <p className={styles.muted}>未达标也能结束；记录实际数量与已做工作，不抹去已交付数据。</p>
                        </div>
                        <form className={styles.stackForm} onSubmit={(e) => { e.preventDefault(); void cancelTask(); }}>
                          <div className={styles.field}>
                            <label htmlFor={`${idPrefix}-cancel-reason`}>取消原因<span className={styles.req} aria-hidden="true"> *</span></label>
                            <textarea id={`${idPrefix}-cancel-reason`} rows={2} value={drafts.strCancelReason}
                              onChange={(e) => setDrafts((p) => ({ ...p, strCancelReason: e.target.value }))}
                              aria-describedby={`${idPrefix}-cancel-hint`} />
                            <div className={styles.fieldMeta} id={`${idPrefix}-cancel-hint`}>
                              写明已做工作、未确认事项与剩余执行单；未达标也如实记录实际数量。<span>{byteHint(drafts.strCancelReason)}</span>
                            </div>
                          </div>
                          <div className={styles.formActions}>
                            <button type="submit" disabled={bBusy}>取消任务</button>
                            <span className={styles.muted}>历史交付与计数保留；平台不声称设备已停止。</span>
                          </div>
                        </form>
                      </div>
                    )}
                    {gates.reopen && (
                      <form className={styles.stackForm} onSubmit={(e) => { e.preventDefault(); void reopenTask(); }}>
                        <div className={styles.field}>
                          <label htmlFor={`${idPrefix}-reopen-reason`}>重新开启原因<span className={styles.req} aria-hidden="true"> *</span></label>
                          <textarea id={`${idPrefix}-reopen-reason`} rows={2} value={drafts.strReopenReason}
                            onChange={(e) => setDrafts((p) => ({ ...p, strReopenReason: e.target.value }))} />
                          <div className={styles.fieldMeta}><span>原结项记录保留，新差异另记。</span><span>{byteHint(drafts.strReopenReason)}</span></div>
                        </div>
                        <div className={styles.formActions}>
                          <button type="submit" className="primary" disabled={bBusy}>重新开启</button>
                        </div>
                      </form>
                    )}
                  </div>
                )}

                {/* ---- 结项 / 事件历史 ---- */}
                {(optDetail.closures ?? []).length > 0 && (
                  <div className={styles.subBlock}>
                    <div className={styles.sectionHead}>
                      <h3 className={styles.subHead}>结项记录 · {(optDetail.closures ?? []).length}</h3>
                      <p className={styles.muted}>只追加、不改写；重新开启不新增结项记录，只留审计原因。</p>
                    </div>
                    <ul className={styles.historyList}>
                      {(optDetail.closures ?? []).map((c: CollectionClosure, i: number) => {
                        const jsCounts = c.counts ?? {};
                        const arrRemaining = c.remaining_order_dispositions ?? [];
                        return (
                          <li key={`${text(c.closure_id) || i}`} className={styles.historyItem}>
                            <div className={styles.historyRow}>
                              <Badge tone="green">结项</Badge>
                              {c.closure_seq !== undefined && <span className={styles.muted}>第 {c.closure_seq} 次</span>}
                              <span className={styles.muted}>{text(c.at) || text(c.observed_at) || "—"} · {text(c.by) || "—"}</span>
                            </div>
                            <p className={styles.historyReason}>{text(c.reason) || "（未注明）"}</p>
                            <p className={styles.historyCounts}>
                              结项时：合格 {countText(jsCounts.qualified_count)} / 目标 {countText(jsCounts.target_count)}
                              {" · "}缺口 {countText(jsCounts.shortfall)} · 待处理 {countText(jsCounts.pending_count)}
                              {" · "}交付 {countText(jsCounts.delivered_count)}
                            </p>
                            {bRevisionsEnabled && text(c.closure_id) !== "" && (
                              <Suspense fallback={null}>
                                <ClosureExportButton
                                  api={api}
                                  strTaskId={optDetail.collection_task_id}
                                  strClosureId={text(c.closure_id)}
                                />
                              </Suspense>
                            )}
                            {bPlanFeedbackEnabled && text(c.closure_id) !== "" && (
                              <Suspense fallback={<p className={styles.muted}>正在加载计划反馈…</p>}>
                                <PlanFeedbackSection
                                  key={`${optDetail.collection_task_id}|${text(c.closure_id)}`}
                                  api={api}
                                  strTaskId={optDetail.collection_task_id}
                                  strClosureId={text(c.closure_id)}
                                  closure={c}
                                  bCanWrite={bPlanFeedbackCanWrite}
                                  bEnabled={bPlanFeedbackEnabled}
                                />
                              </Suspense>
                            )}
                            {arrRemaining.length > 0 && (
                              <ul className={styles.historyOrders}>
                                {arrRemaining.map((o, j) => (
                                  <li key={`${text(o.execution_order_id)}-${j}`}>
                                    <code className={styles.mono}>{text(o.execution_order_id) || "（缺失）"}</code>
                                    {" · "}{orderStatusLabel(text(o.status))}
                                    {text(o.disposition) !== "" && ` · ${dispositionLabel(o.disposition)}`}
                                    {text(o.reason) !== "" && <span className={styles.muted}>：{text(o.reason)}</span>}
                                  </li>
                                ))}
                              </ul>
                            )}
                          </li>
                        );
                      })}
                    </ul>
                  </div>
                )}
              </section>
            )}
          </div>
        </div>
      )}
      {elConfirm}
    </div>
  );
}

export default CollectionTaskPage;
